/**
 * @file platform_posix.c
 * @brief POSIX/MSYS host platform backend (headless test harness).
 *
 * Used by the development build on Linux/MSYS where the Windows backend
 * (platform_host.c) does not apply. It presents frames as PPM snapshots and
 * audio as a WAV file, which is enough for automated bring-up of the guest.
 */
#include "iosrt/platform.h"
#include "iosrt/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TAG "plat"

static char g_app_root[512];
static char g_data_root[512];
static uint64_t g_frames;
static uint64_t g_start_us;
static FILE *g_audio;
static int g_audio_rate;
static int g_audio_frames;
static int g_frame_limit;

static uint64_t now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static void join_path(char *out, size_t n, const char *a, const char *b) {
  snprintf(out, n, "%s%s%s", a, (a[0] && a[strlen(a) - 1] != '/' && a[strlen(a) - 1] != '\\') ? "/" : "",
           b);
}

bool plat_init(const IosrtConfig *cfg) {
  g_start_us = now_us();
  snprintf(g_app_root, sizeof(g_app_root), "%s", cfg && cfg->app_dir ? cfg->app_dir : ".");
  snprintf(g_data_root, sizeof(g_data_root), "%s", cfg && cfg->data_dir ? cfg->data_dir : "hostdata");
  size_t n = strlen(g_app_root);
  if (n && g_app_root[n - 1] != '/' && g_app_root[n - 1] != '\\') {
    g_app_root[n] = '/';
    g_app_root[n + 1] = 0;
  }
  n = strlen(g_data_root);
  if (n && g_data_root[n - 1] != '/' && g_data_root[n - 1] != '\\') {
    g_data_root[n] = '/';
    g_data_root[n + 1] = 0;
  }
  /* Ensure the data directory exists (mkdir -p one level deep). */
  char cmd[600];
  snprintf(cmd, sizeof(cmd), "mkdir -p '%s' 2>/dev/null", g_data_root);
  if (system(cmd) != 0) { /* best effort */ }
  if (cfg && cfg->max_frames > 0) g_frame_limit = cfg->max_frames;
  return true;
}

void plat_shutdown(void) {
  if (g_audio) {
    /* Patch the WAV sizes now that the length is known. */
    uint32_t data = (uint32_t)(g_audio_frames * 4);
    fseek(g_audio, 4, SEEK_SET);
    uint32_t riff = 36 + data, fmtlen = 16, fmt = 1, channels = 2;
    uint32_t rate = (uint32_t)g_audio_rate, byterate = rate * 4;
    uint16_t align = 4, bits = 16;
    uint32_t chunk = data;
    fwrite(&riff, 4, 1, g_audio);
    fwrite("WAVEfmt ", 8, 1, g_audio);
    fwrite(&fmtlen, 4, 1, g_audio);
    uint16_t one = 1;
    fwrite(&fmt, 4, 1, g_audio);
    fwrite(&channels, 4, 1, g_audio);
    fwrite(&rate, 4, 1, g_audio);
    fwrite(&byterate, 4, 1, g_audio);
    fwrite(&align, 2, 1, g_audio);
    fwrite(&bits, 2, 1, g_audio);
    fwrite("data", 4, 1, g_audio);
    fwrite(&chunk, 4, 1, g_audio);
    fclose(g_audio);
  }
}

void plat_write_console(const char *text, size_t len) {
  fwrite(text, 1, len, stdout);
  fflush(stdout);
}

const char *plat_path(const char *guest_path, char *out, size_t out_size) {
  if (!guest_path) {
    snprintf(out, out_size, "%s", g_data_root);
    return out;
  }
  const char *p = guest_path;
  if (strncmp(p, "file://", 7) == 0) p += 7;
  const char *app = strstr(p, ".app/");
  if (app) {
    join_path(out, out_size, g_app_root, app + 5);
  } else if (strstr(p, "Documents") && (strstr(p, "Documents") == p || strstr(p, "Documents")[-1] == '/' ||
                                        strstr(p, "/Documents") != NULL)) {
    const char *d = strstr(p, "Documents");
    char sub[256];
    snprintf(sub, sizeof(sub), "%s", d + 9);
    while (*sub == '/') memmove(sub, sub + 1, strlen(sub));
    join_path(out, out_size, g_data_root, sub);
  } else if (p[0] == '/') {
    const char *base = strrchr(p, '/');
    join_path(out, out_size, g_app_root, base ? base + 1 : p);
  } else {
    join_path(out, out_size, g_app_root, p);
  }
  return out;
}

const char *plat_app_root(void) { return g_app_root; }
const char *plat_data_root(void) { return g_data_root; }
uint64_t plat_time_us(void) { return now_us(); }
void plat_sleep_ms(int ms) {
  if (ms > 0) usleep((useconds_t)ms * 1000);
}

void plat_present_rgba(const uint32_t *pixels, int w, int h) {
  g_frames++;
  if (g_frame_limit && (int)g_frames > g_frame_limit) return;
  char path[600];
  snprintf(path, sizeof(path), "%sframes/frame_%05u.ppm", g_data_root, (unsigned)g_frames);
  static bool dir_made;
  if (!dir_made) {
    char cmd[700];
    snprintf(cmd, sizeof(cmd), "mkdir -p '%sframes'", g_data_root);
    if (system(cmd) != 0) { /* best effort */ }
    dir_made = true;
  }
  FILE *f = fopen(path, "wb");
  if (!f) return;
  fprintf(f, "P6\n%d %d\n255\n", w, h);
  for (int y = h - 1; y >= 0; y--) {
    for (int x = 0; x < w; x++) {
      uint32_t p = pixels[y * w + x];
      unsigned char rgb[3] = {(unsigned char)(p & 0xFF), (unsigned char)((p >> 8) & 0xFF),
                              (unsigned char)((p >> 16) & 0xFF)};
      fwrite(rgb, 1, 3, f);
    }
  }
  fclose(f);
}
uint64_t plat_frame_count(void) { return g_frames; }

bool plat_audio_open(int rate) {
  char path[600];
  snprintf(path, sizeof(path), "%saudio.wav", g_data_root);
  g_audio = fopen(path, "wb");
  if (!g_audio) return false;
  g_audio_rate = rate > 0 ? rate : 48000;
  char hdr[44] = {0};
  fwrite(hdr, 1, 44, g_audio);
  return true;
}
void plat_audio_close(void) {}
int plat_audio_write(const int16_t *frames, int frame_count) {
  if (!g_audio) return 0;
  fwrite(frames, 4, (size_t)frame_count, g_audio);
  g_audio_frames += frame_count;
  return frame_count;
}
int plat_audio_free(void) { return 2048; }

void plat_poll_input(PlatInput *in) {
  if (!in) return;
  memset(in, 0, sizeof(*in));
  in->touch_active = 0;
  in->touch_x = in->touch_y = -1;
}

bool plat_is_switch(void) { return false; }
