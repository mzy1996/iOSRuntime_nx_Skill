/**
 * @file host_smoke.c
 * @brief Platform smoke test for the Windows host backend.
 *
 * Draws a moving gradient into a 320x480 RGBA buffer and presents three
 * frames.  With `--frames 3` (or IOSRT_DUMP_FRAMES=1) the backend also writes
 * data/frames/frame_0000N.ppm and stops by itself after the third frame; run
 * from build_host/ so the PPMs land in build_host/data/frames/.
 *
 * Build: tools/build_host.ps1 -Smoke   ->   build_host/smoke.exe
 */
#include <stdio.h>
#include <stdlib.h>

#include "iosrt/log.h"
#include "iosrt/platform.h"

#define SMOKE_W 320
#define SMOKE_H 480
#define SMOKE_FRAMES 3
#define SMOKE_AUDIO_RATE 44100

static void fill_gradient(uint32_t *px, int w, int h, int frame) {
  int x, y;
  for (y = 0; y < h; ++y) {
    int g = (y * 255) / (h - 1);
    for (x = 0; x < w; ++x) {
      int r = (x * 255) / (w - 1);
      int b = (frame * 85) & 0xff;
      px[(size_t)y * (size_t)w + (size_t)x] =
          (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | 0xff000000u;
    }
  }
}

/* 20 ms of a quiet 440 Hz tone, enough to prove the WAV sink works. */
static void write_audio_probe(void) {
  int16_t buf[SMOKE_AUDIO_RATE / 50 * 2];
  int frames = SMOKE_AUDIO_RATE / 50;
  int i;
  if (!plat_audio_open(SMOKE_AUDIO_RATE)) {
    printf("smoke: audio sink unavailable\n");
    return;
  }
  for (i = 0; i < frames; ++i) {
    /* Simple square wave keeps the test free of libm/phase accumulation. */
    int16_t s = ((i / 50) & 1) ? 4000 : -4000;
    buf[i * 2 + 0] = s;
    buf[i * 2 + 1] = s;
  }
  printf("smoke: audio open at %d Hz, wrote %d frames, free=%d\n", SMOKE_AUDIO_RATE,
         plat_audio_write(buf, frames), plat_audio_free());
}

int main(int argc, char **argv) {
  uint32_t *fb;
  int frame;
  int frame_count = SMOKE_FRAMES;
  const char *env_frames;
  (void)argc;
  (void)argv;

  if (!plat_init(NULL)) {
    fprintf(stderr, "smoke: plat_init failed\n");
    return 1;
  }

  env_frames = getenv("IOSRT_SMOKE_FRAMES");
  if (env_frames && *env_frames) frame_count = atoi(env_frames);
  if (frame_count <= 0) frame_count = SMOKE_FRAMES;

  fb = (uint32_t *)malloc((size_t)SMOKE_W * SMOKE_H * sizeof(uint32_t));
  if (!fb) {
    fprintf(stderr, "smoke: out of memory\n");
    plat_shutdown();
    return 1;
  }

  LOGI("smoke", "app root  = %s", plat_app_root());
  LOGI("smoke", "data root = %s", plat_data_root());
  LOGI("smoke", "switch=%d frames=%llu", (int)plat_is_switch(),
       (unsigned long long)plat_frame_count());

  write_audio_probe();

  for (frame = 0; frame < frame_count; ++frame) {
    fill_gradient(fb, SMOKE_W, SMOKE_H, frame);
    plat_present_rgba(fb, SMOKE_W, SMOKE_H);
    plat_sleep_ms(1);
  }

  LOGI("smoke", "presented %llu frames (%.3f s)",
       (unsigned long long)plat_frame_count(), (double)plat_time_us() / 1e6);
  printf("smoke: ok, %llu frames presented\n",
         (unsigned long long)plat_frame_count());

  plat_shutdown();
  free(fb);
  return 0;
}
