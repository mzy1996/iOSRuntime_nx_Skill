/**
 * @file openal.c
 * @brief OpenAL 1.1 implementation backed by a software mixer.
 *
 * The game (Irrlicht's OpenAL driver) decodes its own ADPCM streams and hands
 * PCM buffers to OpenAL. This implementation keeps buffers/sources in guest
 * memory, mixes streaming and static sources into a stereo 16-bit stream and
 * pushes it to the platform audio output. Since audio output is asynchronous and
 * the runtime is single-threaded, the mixer is pumped from the run loop.
 *
 * The API surface is the one the binary imports (25 entry points).
 */
#include "iosrt/host.h"
#include "iosrt/log.h"
#include "iosrt/platform.h"

#include <math.h>
#include <string.h>

#define TAG "al"
#define MAX_BUFFERS 512
#define MAX_SOURCES 64
#define MIX_RATE 48000
#define MIX_CHUNK 512 /* frames per pump */

typedef struct AlBuffer {
  bool used;
  uint32_t id;
  gaddr data;
  uint32_t size;
  uint32_t freq;
  uint8_t format; /* 0 mono16, 1 stereo16 */
} AlBuffer;

typedef struct AlSource {
  bool used;
  uint32_t id;
  uint32_t buffer;      /* static buffer id (0 = none) */
  uint32_t queue[32];   /* streaming queue */
  int queue_head, queue_tail;
  bool playing, looping, paused;
  float gain;
  float pos[3];
  float pitch;
  uint32_t cursor;      /* bytes into the current buffer */
  float *accum;         /* not used: we mix directly */
} AlSource;

static AlBuffer g_buffers[MAX_BUFFERS];
static AlSource g_sources[MAX_SOURCES];
static int g_next_buffer_id = 1, g_next_source_id = 1;
static int16_t g_mixbuf[MIX_CHUNK * 2];
static bool g_audio_open;

extern GuestMem *g_guest_mem;

static uint32_t ok(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  return 0;
}
static AlBuffer *find_buffer(uint32_t id) {
  for (int i = 0; i < MAX_BUFFERS; i++)
    if (g_buffers[i].used && g_buffers[i].id == id) return &g_buffers[i];
  return NULL;
}
static AlSource *find_source(uint32_t id) {
  for (int i = 0; i < MAX_SOURCES; i++)
    if (g_sources[i].used && g_sources[i].id == id) return &g_sources[i];
  return NULL;
}

static uint32_t al_gen_buffers(Cpu *c, uint32_t n, uint32_t out, uint32_t a2, uint32_t a3) {
  (void)c; (void)a2; (void)a3;
  for (uint32_t i = 0; i < n; i++) {
    int slot = -1;
    for (int j = 0; j < MAX_BUFFERS; j++)
      if (!g_buffers[j].used) { slot = j; break; }
    if (slot < 0) break;
    memset(&g_buffers[slot], 0, sizeof(AlBuffer));
    g_buffers[slot].used = true;
    g_buffers[slot].id = (uint32_t)g_next_buffer_id++;
    if (out && gmem_valid(g_guest_mem, out + i * 4, 4))
      *(uint32_t *)g2h(g_guest_mem, out + i * 4) = g_buffers[slot].id;
  }
  return 0;
}
static uint32_t al_delete_buffers(Cpu *c, uint32_t n, uint32_t ids, uint32_t a2, uint32_t a3) {
  (void)c; (void)a2; (void)a3;
  for (uint32_t i = 0; i < n; i++) {
    if (!ids || !gmem_valid(g_guest_mem, ids + i * 4, 4)) break;
    uint32_t id = *(uint32_t *)g2h(g_guest_mem, ids + i * 4);
    AlBuffer *b = find_buffer(id);
    if (b) b->used = false;
  }
  return 0;
}
static uint32_t al_buffer_data(Cpu *c, uint32_t id, uint32_t format, uint32_t data, uint32_t size) {
  AlBuffer *b = find_buffer(id);
  if (!b) return 0;
  b->data = data;
  b->size = size;
  b->format = (format == 0x1101 || format == 0x1103) ? 1 : 0; /* stereo16 / stereo8 */
  b->freq = (uint32_t)cpu_arg(c, 4);
  return 0;
}
static uint32_t al_gen_sources(Cpu *c, uint32_t n, uint32_t out, uint32_t a2, uint32_t a3) {
  (void)c; (void)a2; (void)a3;
  for (uint32_t i = 0; i < n; i++) {
    int slot = -1;
    for (int j = 0; j < MAX_SOURCES; j++)
      if (!g_sources[j].used) { slot = j; break; }
    if (slot < 0) break;
    memset(&g_sources[slot], 0, sizeof(AlSource));
    g_sources[slot].used = true;
    g_sources[slot].id = (uint32_t)g_next_source_id++;
    g_sources[slot].gain = 1.0f;
    g_sources[slot].pitch = 1.0f;
    if (out && gmem_valid(g_guest_mem, out + i * 4, 4))
      *(uint32_t *)g2h(g_guest_mem, out + i * 4) = g_sources[slot].id;
  }
  return 0;
}
static uint32_t al_delete_sources(Cpu *c, uint32_t n, uint32_t ids, uint32_t a2, uint32_t a3) {
  (void)c; (void)a2; (void)a3;
  for (uint32_t i = 0; i < n; i++) {
    if (!ids || !gmem_valid(g_guest_mem, ids + i * 4, 4)) break;
    AlSource *s = find_source(*(uint32_t *)g2h(g_guest_mem, ids + i * 4));
    if (s) s->used = false;
  }
  return 0;
}
static uint32_t al_source_play(Cpu *c, uint32_t id, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a1; (void)a2; (void)a3;
  AlSource *s = find_source(id);
  if (s) {
    s->playing = true;
    s->paused = false;
    s->cursor = 0;
  }
  return 0;
}
static uint32_t al_source_stop(Cpu *c, uint32_t id, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a1; (void)a2; (void)a3;
  AlSource *s = find_source(id);
  if (s) {
    s->playing = false;
    s->cursor = 0;
  }
  return 0;
}
static uint32_t al_source_pause(Cpu *c, uint32_t id, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a1; (void)a2; (void)a3;
  AlSource *s = find_source(id);
  if (s) s->paused = true;
  return 0;
}
static uint32_t al_source_i(Cpu *c, uint32_t id, uint32_t param, uint32_t value, uint32_t a3) {
  (void)c; (void)param; (void)a3;
  AlSource *s = find_source(id);
  if (!s) return 0;
  if (param == 0x1009) s->buffer = value;       /* AL_BUFFER */
  else if (param == 0x1007) s->looping = value; /* AL_LOOPING */
  return 0;
}
static uint32_t al_source_f(Cpu *c, uint32_t id, uint32_t param, uint32_t bits, uint32_t a3) {
  (void)c; (void)param; (void)a3;
  AlSource *s = find_source(id);
  if (!s) return 0;
  float f;
  memcpy(&f, &bits, 4);
  if (param == 0x100A) s->gain = f;      /* AL_GAIN */
  else if (param == 0x1002) s->pitch = f; /* AL_PITCH */
  return 0;
}
static uint32_t al_source_vec(Cpu *c, uint32_t id, uint32_t param, uint32_t vec, uint32_t a3) {
  (void)c; (void)param; (void)a3;
  AlSource *s = find_source(id);
  if (!s || !vec || !gmem_valid(g_guest_mem, vec, 12)) return 0;
  memcpy(s->pos, g2h(g_guest_mem, vec), 12);
  return 0;
}
static uint32_t al_source_3f(Cpu *c, uint32_t id, uint32_t param, uint32_t x, uint32_t y) {
  (void)c; (void)param;
  AlSource *s = find_source(id);
  if (!s) return 0;
  memcpy(&s->pos[0], &x, 4);
  memcpy(&s->pos[1], &y, 4);
  uint32_t z = cpu_arg(c, 4);
  memcpy(&s->pos[2], &z, 4);
  return 0;
}
static uint32_t al_queue(Cpu *c, uint32_t id, uint32_t n, uint32_t ids, uint32_t a3) {
  (void)c; (void)a3;
  AlSource *s = find_source(id);
  if (!s) return 0;
  for (uint32_t i = 0; i < n; i++) {
    if (!ids || !gmem_valid(g_guest_mem, ids + i * 4, 4)) break;
    uint32_t b = *(uint32_t *)g2h(g_guest_mem, ids + i * 4);
    int next = (s->queue_tail + 1) % 32;
    if (next == s->queue_head) break;
    s->queue[s->queue_tail] = b;
    s->queue_tail = next;
  }
  return 0;
}
static uint32_t al_unqueue(Cpu *c, uint32_t id, uint32_t n, uint32_t out, uint32_t a3) {
  (void)c; (void)a3;
  AlSource *s = find_source(id);
  if (!s) return 0;
  for (uint32_t i = 0; i < n; i++) {
    if (s->queue_head == s->queue_tail) break;
    uint32_t b = s->queue[s->queue_head];
    s->queue_head = (s->queue_head + 1) % 32;
    if (out && gmem_valid(g_guest_mem, out + i * 4, 4)) *(uint32_t *)g2h(g_guest_mem, out + i * 4) = b;
  }
  return 0;
}
static uint32_t al_get_source_i(Cpu *c, uint32_t id, uint32_t param, uint32_t out, uint32_t a3) {
  (void)c; (void)param; (void)a3;
  AlSource *s = find_source(id);
  if (!s || !out || !gmem_valid(g_guest_mem, out, 4)) return 0;
  uint32_t v = 0;
  switch (param) {
    case 0x1010: v = s->paused ? 0x1013 : (s->playing ? 0x1012 : 0x1014); break; /* AL_SOURCE_STATE */
    case 0x1024: v = (uint32_t)(s->queue_tail - s->queue_head + 32) % 32; break; /* AL_BUFFERS_QUEUED */
    case 0x1025: v = (uint32_t)(s->queue_tail - s->queue_head + 32) % 32; break; /* AL_BUFFERS_PROCESSED */
    default: v = 0; break;
  }
  *(uint32_t *)g2h(g_guest_mem, out) = v;
  return 0;
}
static uint32_t al_get_error(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  return 0; /* AL_NO_ERROR */
}
static uint32_t al_listener(Cpu *c, uint32_t param, uint32_t vec, uint32_t a2, uint32_t a3) {
  (void)c; (void)param; (void)vec; (void)a2; (void)a3;
  return 0;
}
static uint32_t alc_open_device(Cpu *c, uint32_t name, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)name; (void)a1; (void)a2; (void)a3;
  static uint32_t device;
  if (!g_audio_open) {
    g_audio_open = plat_audio_open(MIX_RATE);
    LOGI(TAG, "audio device open (mixer %d Hz): %s", MIX_RATE, g_audio_open ? "yes" : "unavailable");
  }
  return (uint32_t)(uintptr_t)&device;
}
static uint32_t alc_create_context(Cpu *c, uint32_t device, uint32_t attrs, uint32_t a2, uint32_t a3) {
  (void)c; (void)device; (void)attrs; (void)a2; (void)a3;
  static uint32_t context;
  return (uint32_t)(uintptr_t)&context;
}
static uint32_t alc_make_current(Cpu *c, uint32_t ctx, uint32_t device, uint32_t a2, uint32_t a3) {
  (void)c; (void)ctx; (void)device; (void)a2; (void)a3;
  return 1;
}
static uint32_t alc_get_proc(Cpu *c, uint32_t device, uint32_t name, uint32_t a2, uint32_t a3) {
  (void)c; (void)device; (void)name; (void)a2; (void)a3;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Mixer pump                                                                 */
/* ------------------------------------------------------------------------- */

void al_pump(void) {
  if (!g_audio_open) return;
  int free_frames = plat_audio_free();
  while (free_frames > 0) {
    int frames = free_frames < MIX_CHUNK ? free_frames : MIX_CHUNK;
    memset(g_mixbuf, 0, (size_t)frames * 4);
    for (int i = 0; i < MAX_SOURCES; i++) {
      AlSource *s = &g_sources[i];
      if (!s->used || !s->playing || s->paused) continue;
      AlBuffer *b = find_buffer(s->buffer);
      if (!b && s->queue_head != s->queue_tail) b = find_buffer(s->queue[s->queue_head]);
      if (!b || !b->data || !b->size) {
        s->playing = false;
        continue;
      }
      int fmt = b->format;
      const int16_t *src = (const int16_t *)g2h(g_guest_mem, b->data);
      if (!src) {
        s->playing = false;
        continue;
      }
      uint32_t total = b->size / 2; /* samples */
      uint32_t frames_in = fmt ? total / 2 : total;
      for (int f = 0; f < frames; f++) {
        uint32_t idx = s->cursor / (fmt ? 4 : 2);
        if (idx >= frames_in) {
          if (s->looping) s->cursor = 0;
          else {
            s->playing = false;
            break;
          }
          idx = 0;
        }
        float l, r;
        if (fmt) {
          l = src[idx * 2] / 32768.0f;
          r = src[idx * 2 + 1] / 32768.0f;
        } else {
          l = r = src[idx] / 32768.0f;
        }
        float g = s->gain;
        int il = g_mixbuf[f * 2] + (int)(l * g * 32767.0f);
        int ir = g_mixbuf[f * 2 + 1] + (int)(r * g * 32767.0f);
        if (il > 32767) il = 32767; else if (il < -32768) il = -32768;
        if (ir > 32767) ir = 32767; else if (ir < -32768) ir = -32768;
        g_mixbuf[f * 2] = (int16_t)il;
        g_mixbuf[f * 2 + 1] = (int16_t)ir;
        s->cursor += fmt ? 4 : 2;
      }
    }
    int written = plat_audio_write(g_mixbuf, frames);
    if (written <= 0) break;
    free_frames -= written;
  }
}

void iosrt_register_openal(void) {
  hle_register("alGenBuffers", al_gen_buffers);
  hle_register("alDeleteBuffers", al_delete_buffers);
  hle_register("alBufferData", al_buffer_data);
  hle_register("alGenSources", al_gen_sources);
  hle_register("alDeleteSources", al_delete_sources);
  hle_register("alSourcePlay", al_source_play);
  hle_register("alSourceStop", al_source_stop);
  hle_register("alSourcePause", al_source_pause);
  hle_register("alSourcei", al_source_i);
  hle_register("alSourcef", al_source_f);
  hle_register("alSourcefv", al_source_vec);
  hle_register("alSource3f", al_source_3f);
  hle_register("alSourceQueueBuffers", al_queue);
  hle_register("alSourceUnqueueBuffers", al_unqueue);
  hle_register("alGetSourcei", al_get_source_i);
  hle_register("alGetError", al_get_error);
  hle_register("alListenerfv", al_listener);
  hle_register("alDistanceModel", ok);
  hle_register("alcOpenDevice", alc_open_device);
  hle_register("alcCloseDevice", ok);
  hle_register("alcCreateContext", alc_create_context);
  hle_register("alcDestroyContext", ok);
  hle_register("alcMakeContextCurrent", alc_make_current);
  hle_register("alcProcessContext", ok);
  hle_register("alcSuspendContext", ok);
  hle_register("alcGetProcAddress", alc_get_proc);
  LOGI(TAG, "OpenAL registered (software mixer)");
}
