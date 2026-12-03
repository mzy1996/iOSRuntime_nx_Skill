/**
 * @file platform_nx.c
 * @brief Nintendo Switch backend for iosrt/platform.h (libnx).
 *
 * Layout on the SD card:
 *
 *      sdmc:/switch/zombieinfection_nx/            data root (saves, logs)
 *          app/                               extracted .app bundle
 *          saves/
 *          logs/log.txt                       boot log, flushed at shutdown
 *
 * Presentation uses one 1280x720 linear framebuffer (libnx's default window;
 * the compositor scales it to 1080p in docked mode and the handheld panel in
 * handheld mode).  The guest image is blitted on the CPU, preserving aspect
 * ratio, centred, with integer upscaling when it is worth it.  The guest
 * buffer is top-left origin, so no flip is performed.
 *
 * Audio uses audout at 48000 Hz stereo PCM16 and resamples the guest rate with
 * linear interpolation.  The render thread owns the audio stream: every
 * plat_audio_write() pushes samples into one of three 1024-frame buffers and
 * submits a buffer when it is full (about 21 ms of latency), so the game loop
 * never blocks on the audio device.  If the queue is full the samples are
 * dropped (counted, logged at most once per second) instead of stalling.
 *
 * Input comes from padInitializeDefault() + the touch screen.  Touch
 * coordinates are reported in *screen* pixels (0..1279 / 0..719), not guest
 * framebuffer pixels: the UIKit HLE layer owns the guest mapping.  A helper
 * for that mapping is provided at the bottom of this file:
 *
 *      bool plat_screen_to_guest(int sx, int sy, int *gx, int *gy);
 *
 * Holding L + R + Minus for one second asks the runtime to exit
 * (iosrt_request_exit(0)).  That symbol is declared weak so the smoke test can
 * link this file without the runtime.
 *
 * Notes on this libnx version (devkitA64 15.1.0 / libnx 4.x-next):
 *  - The audio headers moved: audout lives in <switch/services/audout.h>
 *    (included by <switch.h>), not <switch/audio/audout.h>.
 *  - There is no __nx_heap_size symbol any more; the heap is sized by the
 *    loader (libnx's __nx_dynamic handles it), so this file does not define
 *    it.  Large allocations must still handle failure: hbmenu gives an
 *    applet only a fraction of the 4 GB address space.
 *  - framebufferBegin()/End() need framebufferMakeLinear() for a plain
 *    row-major image; otherwise the buffer is Tegra block-linear.
 */
#include <switch.h>

#include <malloc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "iosrt/iosrt.h"
#include "iosrt/log.h"
#include "iosrt/platform.h"

#define TAG "switch"

#define PATH_MAX_LEN 512
#define OUT_PATH_LEN 600
#define LOG_BUFFER_INIT (64u * 1024u)
#define LOG_BUFFER_MAX (2u * 1024u * 1024u)

/* Default on for debug builds, off for release; CMake can override it. */
#ifndef IOSRT_NX_CONSOLE
#if defined(NDEBUG)
#define IOSRT_NX_CONSOLE 0
#else
#define IOSRT_NX_CONSOLE 1
#endif
#endif

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

static char g_app_root[PATH_MAX_LEN];  /* "sdmc:/switch/zombieinfection_nx/app/" */
static char g_data_root[PATH_MAX_LEN]; /* "sdmc:/switch/zombieinfection_nx/"     */

static uint64_t g_start_ns;
static uint64_t g_frames;
static int g_max_frames;
static bool g_shutdown_done;

/* Console + log buffer. */
#if IOSRT_NX_CONSOLE
static bool g_console_active;
#endif
static char *g_log_buf;
static size_t g_log_len;
static size_t g_log_cap;
static bool g_log_truncated;

/* Streaming log file: opened during plat_init and flushed as lines arrive, so
 * the log survives crashes, hangs and power-offs (the old implementation only
 * wrote the buffer in plat_shutdown(), which a game loop never reaches). */
static FILE *g_log_file;
static uint64_t g_log_last_flush_us;
static unsigned g_log_lines;
static char g_log_path[OUT_PATH_LEN];

static void nx_log_open(void);
static void nx_log_flush(void);
static void nx_log_stream(const char *text, size_t len);
static atomic_flag g_io_lock = ATOMIC_FLAG_INIT;

/* Presentation. */
static Framebuffer g_fb;
static bool g_fb_ready;
static int g_fb_w = 1280, g_fb_h = 720;
static int g_guest_w, g_guest_h;
static bool g_filter_sharp;
static bool g_filter_bilinear;

/* Rect of the last presented image, for plat_screen_to_guest(). */
static int g_rect_x, g_rect_y, g_rect_w, g_rect_h;

/* Input. */
static PadState g_pad;
static bool g_pad_ready;
static HidTouchScreenState g_touch_state;
static uint8_t g_prev_buttons[PLAT_BTN_COUNT];
static uint64_t g_exit_hold_us;
static bool g_exit_requested;

/* Audio. */
#define AUDIO_RATE 48000
#define AUDIO_CHANNELS 2
#define AUDIO_BUF_FRAMES 1024 /* 4096 bytes, exactly one page */
#define AUDIO_BUF_COUNT 3

static AudioOutBuffer g_abuf[AUDIO_BUF_COUNT];
static bool g_abuf_busy[AUDIO_BUF_COUNT];
static int16_t *g_amem;
static bool g_audio_open;
static int g_src_rate;
static double g_step;
static double g_phase;
static int16_t g_prev[2];
static int g_cur_buf = -1;
static int g_cur_frames;
static unsigned g_audio_drops;
static uint64_t g_audio_drop_log_us;

/* iosrt_request_exit() lives in the runtime; weak so tests can link alone. */
extern void iosrt_request_exit(int code) __attribute__((weak));

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static void io_lock(void) {
  while (atomic_flag_test_and_set_explicit(&g_io_lock, memory_order_acquire)) {
  }
}

static void io_unlock(void) {
  atomic_flag_clear_explicit(&g_io_lock, memory_order_release);
}

static void copy_str(char *dst, size_t cap, const char *src) {
  size_t n;
  if (cap == 0) return;
  if (!src) src = "";
  n = strlen(src);
  if (n >= cap) n = cap - 1;
  memcpy(dst, src, n);
  dst[n] = '\0';
}

static void make_dirs(const char *path) {
  char tmp[PATH_MAX_LEN];
  size_t i;
  if (!path || !path[0]) return;
  copy_str(tmp, sizeof tmp, path);
  for (i = 1; tmp[i]; ++i) {
    if (tmp[i] == '/' && tmp[i - 1] != ':') {
      char saved = tmp[i];
      tmp[i] = '\0';
      mkdir(tmp, 0777);
      tmp[i] = saved;
    }
  }
  mkdir(tmp, 0777);
}

static bool is_sep(char c) { return c == '/' || c == '\\'; }

static char *str_istr(const char *hay, const char *needle) {
  size_t nl;
  if (!hay || !needle || !*needle) return NULL;
  nl = strlen(needle);
  for (; *hay; ++hay) {
    size_t i = 0;
    while (i < nl && hay[i] &&
           (char)((hay[i] >= 'A' && hay[i] <= 'Z') ? hay[i] + 32 : hay[i]) ==
               (char)((needle[i] >= 'A' && needle[i] <= 'Z') ? needle[i] + 32
                                                             : needle[i]))
      ++i;
    if (i == nl) return (char *)hay;
  }
  return NULL;
}

static void normalize_rel(const char *rel, char *out, size_t out_size) {
  char tmp[PATH_MAX_LEN];
  size_t len = 0;
  const char *p = rel;

  out[0] = '\0';
  if (!rel) return;
  while (*p) {
    const char *start;
    size_t comp;
    while (*p && is_sep(*p)) ++p;
    if (!*p) break;
    start = p;
    while (*p && !is_sep(*p)) ++p;
    comp = (size_t)(p - start);
    if (comp == 1 && start[0] == '.') continue;
    if (comp == 2 && start[0] == '.' && start[1] == '.') {
      while (len > 0 && tmp[len - 1] != '/') --len;
      if (len > 0) --len;
      continue;
    }
    if (len + comp + 2 >= sizeof tmp) break;
    if (len > 0) tmp[len++] = '/';
    memcpy(tmp + len, start, comp);
    len += comp;
  }
  tmp[len] = '\0';
  copy_str(out, out_size, tmp);
}

static void join_into(char *out, size_t out_size, const char *root, const char *rel) {
  char norm[PATH_MAX_LEN];
  normalize_rel(rel, norm, sizeof norm);
  if (norm[0])
    snprintf(out, out_size, "%s%s", root, norm);
  else
    copy_str(out, out_size, root);
}

/* ------------------------------------------------------------------ */
/* Time                                                                */
/* ------------------------------------------------------------------ */

uint64_t plat_time_us(void) {
  uint64_t ns = armTicksToNs(armGetSystemTick());
  if (ns < g_start_ns) return 0;
  return (ns - g_start_ns) / 1000ull;
}

void plat_sleep_ms(int ms) {
  if (ms <= 0) return;
  svcSleepThread((s64)ms * 1000000ll);
}

/* ------------------------------------------------------------------ */
/* Path translation                                                    */
/* ------------------------------------------------------------------ */

static void strip_file_url(char *path) {
  char *p = path;
  if (!str_istr(p, "file://") || str_istr(p, "file://") != p) return;
  p += 7;
  if (!strncmp(p, "localhost/", 10)) p += 9;
  memmove(path, p, strlen(p) + 1);
}

const char *plat_path(const char *guest_path, char *out, size_t out_size) {
  char src[PATH_MAX_LEN];
  char *hit;

  if (!out || out_size == 0) return out;
  out[0] = '\0';
  if (!guest_path) guest_path = "";

  copy_str(src, sizeof src, guest_path);
  strip_file_url(src);
  {
    char *q;
    for (q = src; *q; ++q)
      if (*q == '\\') *q = '/';
  }

  /* Documents is the writable directory; check it before the .app rule since
   * iOS also hands out "<bundle>/Documents/...". */
  hit = str_istr(src, "documents/");
  if (hit) {
    char rel[PATH_MAX_LEN];
    snprintf(rel, sizeof rel, "Documents/%s", hit + 10);
    join_into(out, out_size, g_data_root, rel);
    return out;
  }
  {
    size_t n = strlen(src);
    if (n >= 9 && !strcmp(src + n - 9, "documents")) {
      join_into(out, out_size, g_data_root, "Documents");
      return out;
    }
  }

  hit = str_istr(src, ".app/");
  if (hit) {
    join_into(out, out_size, g_app_root, hit + 5);
    return out;
  }
  {
    size_t n = strlen(src);
    if (n >= 4 && !strcmp(src + n - 4, ".app")) {
      copy_str(out, out_size, g_app_root);
      return out;
    }
  }

  {
    char candidate[PATH_MAX_LEN];
    struct stat st;
    join_into(candidate, sizeof candidate, g_app_root, src);
    if (stat(candidate, &st) == 0) {
      copy_str(out, out_size, candidate);
      return out;
    }
    join_into(out, out_size, g_data_root, src);
    return out;
  }
}

const char *plat_app_root(void) { return g_app_root; }
const char *plat_data_root(void) { return g_data_root; }

/* ------------------------------------------------------------------ */
/* Console output + buffered boot log                                  */
/* ------------------------------------------------------------------ */

static void log_buffer_append(const char *text, size_t len) {
  if (!g_log_buf) {
    g_log_cap = LOG_BUFFER_INIT;
    g_log_buf = (char *)malloc(g_log_cap);
    if (!g_log_buf) {
      g_log_cap = 0;
      g_log_truncated = true;
      return;
    }
    g_log_len = 0;
  }
  while (g_log_len + len > g_log_cap) {
    size_t new_cap;
    char *grown;
    if (g_log_cap >= LOG_BUFFER_MAX) {
      g_log_truncated = true;
      return;
    }
    new_cap = g_log_cap * 2;
    if (new_cap > LOG_BUFFER_MAX) new_cap = LOG_BUFFER_MAX;
    grown = (char *)realloc(g_log_buf, new_cap);
    if (!grown) {
      g_log_truncated = true;
      return;
    }
    g_log_buf = grown;
    g_log_cap = new_cap;
  }
  memcpy(g_log_buf + g_log_len, text, len);
  g_log_len += len;
}

void plat_write_console(const char *text, size_t len) {
  if (!text || len == 0) return;
  io_lock();
#if IOSRT_NX_CONSOLE
  if (g_console_active) {
    fwrite(text, 1, len, stdout);
    consoleUpdate(NULL);
  }
#endif
  log_buffer_append(text, len);
  nx_log_stream(text, len);
  io_unlock();
}

/* Open (or create) the log file. Tries the standard location, then a few
 * fallbacks, and reports the chosen path on the console. */
static void nx_log_open(void) {
  static const char *const kSuffixes[] = {"/logs/log.txt", "/log.txt"};
  char path[OUT_PATH_LEN];
  g_log_file = NULL;
  for (size_t i = 0; i < sizeof(kSuffixes) / sizeof(kSuffixes[0]) && !g_log_file; i++) {
    snprintf(path, sizeof path, "%s%s", g_data_root, kSuffixes[i]);
    g_log_file = fopen(path, "wb");
    if (g_log_file) snprintf(g_log_path, sizeof g_log_path, "%s", path);
  }
  if (!g_log_file) {
    /* Last resort: the SD card root. */
    g_log_file = fopen("sdmc:/iosrt_boot.log", "wb");
    if (g_log_file) snprintf(g_log_path, sizeof g_log_path, "sdmc:/iosrt_boot.log");
  }
  printf("[nx] log file: %s\n", g_log_file ? g_log_path : "(unavailable)");
  if (g_log_file) {
    fflush(g_log_file);
    g_log_last_flush_us = armTicksToNs(armGetSystemTick()) / 1000ull;
  }
}

/* Flush the streamed log to the SD card (cheap; called on warnings, errors and
 * periodically from the presentation path). */
static void nx_log_flush(void) {
  if (!g_log_file) return;
  fflush(g_log_file);
  g_log_last_flush_us = armTicksToNs(armGetSystemTick()) / 1000ull;
}

static void log_buffer_flush(void) {
  if (g_log_file) {
    fflush(g_log_file);
    fclose(g_log_file);
    g_log_file = NULL;
  }
  if (!g_log_buf || g_log_len == 0) return;
  printf("iosrt: log kept at %s\n", g_log_path[0] ? g_log_path : "(nowhere)");
}

/* Write one console line to the streaming log. Boot lines and diagnostics are
 * flushed immediately; the rest at most every 250 ms. */
static void nx_log_stream(const char *text, size_t len) {
  if (!g_log_file) return;
  fwrite(text, 1, len, g_log_file);
  g_log_lines++;
  uint64_t now = armTicksToNs(armGetSystemTick()) / 1000ull;
  bool important = (g_log_lines < 200) || (now - g_log_last_flush_us > 250000ull);
  for (size_t i = 0; i + 3 < len; i++) {
    if (text[i] == ' ' && (text[i + 1] == 'E' || text[i + 1] == 'W') && text[i + 2] == ' ' &&
        text[i + 3] == '[') {
      important = true;
      break;
    }
  }
  if (important) nx_log_flush();
}

/* ------------------------------------------------------------------ */
/* Presentation                                                        */
/* ------------------------------------------------------------------ */

#define FB_MAX_W 1920
static int g_xmap[FB_MAX_W];
static uint32_t g_scale_row[FB_MAX_W];

static bool fb_init(void) {
  Result rc;
  if (g_fb_ready) return true;
  g_fb_w = 1280;
  g_fb_h = 720;
  rc = framebufferCreate(&g_fb, nwindowGetDefault(), (u32)g_fb_w, (u32)g_fb_h,
                         PIXEL_FORMAT_RGBA_8888, 2);
  if (R_FAILED(rc)) {
    LOGE(TAG, "framebufferCreate failed: 0x%08x", (unsigned)rc);
    return false;
  }
  rc = framebufferMakeLinear(&g_fb);
  if (R_FAILED(rc)) {
    LOGE(TAG, "framebufferMakeLinear failed: 0x%08x", (unsigned)rc);
    framebufferClose(&g_fb);
    return false;
  }
  g_fb_w = 1280;
  g_fb_h = 720;
  g_fb_ready = true;
  LOGI(TAG, "framebuffer %dx%d (aligned %ux%u, stride %u, %d buffers, linear)",
       g_fb_w, g_fb_h, g_fb.width_aligned, g_fb.height_aligned, g_fb.stride,
       (int)g_fb.num_fbs);
  return true;
}

static inline uint32_t lerp_rgba(uint32_t a, uint32_t b, int w) {
  /* w in 0..256 */
  int ar = (int)(a & 0xff), ag = (int)((a >> 8) & 0xff), ab = (int)((a >> 16) & 0xff);
  int br = (int)(b & 0xff), bg = (int)((b >> 8) & 0xff), bb = (int)((b >> 16) & 0xff);
  int r = ar + (((br - ar) * w) >> 8);
  int g = ag + (((bg - ag) * w) >> 8);
  int bl = ab + (((bb - ab) * w) >> 8);
  return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)bl << 16) | 0xff000000u;
}

/*
 * Scale `sw`x`sh` into `dw`x`dh`, preserving aspect ratio and centring.
 *
 * Fast path: an integer scale factor >= 2, one row is expanded once and then
 * memcpy'd k times (this is the 320x240 / 480x320 case and runs at memory
 * bandwidth).  Otherwise a fractional nearest-neighbour sampler with a
 * precomputed column map is used; `sharp` selects a bilinear+contrast variant
 * (opt-in, ~1.5x the cost).  Both paths are well under the 8 ms budget for a
 * 960x540 output on the A57.
 */
static void blit_scaled(uint8_t *dst, int dst_stride, int dw, int dh,
                        const uint32_t *src, int sw, int sh) {
  int k = dw / sw < dh / sh ? dw / sw : dh / sh;
  bool integer_scale = k >= 2;
  int out_w, out_h, ox, oy, y, x;

  if (integer_scale) {
    out_w = sw * k;
    out_h = sh * k;
  } else {
    /* Fit exactly, preserving aspect. */
    int sx = (dw * 1024) / sw;
    int sy = (dh * 1024) / sh;
    int s = sx < sy ? sx : sy;
    out_w = (sw * s) / 1024;
    out_h = (sh * s) / 1024;
    if (out_w < 1) out_w = 1;
    if (out_h < 1) out_h = 1;
    if (out_w > dw) out_w = dw;
    if (out_h > dh) out_h = dh;
  }
  ox = (dw - out_w) / 2;
  oy = (dh - out_h) / 2;
  if (out_w > FB_MAX_W) out_w = FB_MAX_W;

  g_rect_x = ox;
  g_rect_y = oy;
  g_rect_w = out_w;
  g_rect_h = out_h;

  /* Clear the letterbox: the shadow buffer is reused between frames. */
  for (y = 0; y < dh; ++y) {
    uint32_t *row = (uint32_t *)(dst + (size_t)y * (size_t)dst_stride);
    if (y < oy || y >= oy + out_h) {
      memset(row, 0, (size_t)dw * 4u);
    } else {
      if (ox > 0) memset(row, 0, (size_t)ox * 4u);
      if (ox + out_w < dw)
        memset(row + ox + out_w, 0, (size_t)(dw - ox - out_w) * 4u);
    }
  }

  if (integer_scale) {
    for (y = 0; y < out_h; ++y) {
      uint32_t *row = (uint32_t *)(dst + (size_t)(oy + y) * (size_t)dst_stride) + ox;
      if (y % k == 0) {
        const uint32_t *s = src + (size_t)(y / k) * (size_t)sw;
        for (x = 0; x < sw; ++x) {
          uint32_t px = s[x] | 0xff000000u;
          int r;
          uint32_t *d = g_scale_row + (size_t)x * (size_t)k;
          for (r = 0; r < k; ++r) d[r] = px;
        }
      }
      memcpy(row, g_scale_row, (size_t)out_w * 4u);
    }
    return;
  }

  /* Fractional nearest-neighbour (or optional bilinear) path. */
  for (x = 0; x < out_w; ++x) g_xmap[x] = (int)(((uint64_t)x * (uint64_t)sw) / (uint64_t)out_w);
  for (y = 0; y < out_h; ++y) {
    int sy_idx = (int)(((uint64_t)y * (uint64_t)sh) / (uint64_t)out_h);
    uint32_t *row = (uint32_t *)(dst + (size_t)(oy + y) * (size_t)dst_stride) + ox;
    const uint32_t *s = src + (size_t)sy_idx * (size_t)sw;
    if (g_filter_bilinear || g_filter_sharp) {
      int fy = (int)(((uint64_t)y * (uint64_t)sh * 256u) / (uint64_t)out_h) -
               sy_idx * 256;
      int sy2 = sy_idx + 1 < sh ? sy_idx + 1 : sy_idx;
      const uint32_t *s2 = src + (size_t)sy2 * (size_t)sw;
      if (g_filter_sharp) {
        /* Push the fractional weight away from 0.5 to keep texels sharp. */
        fy = fy * 3 / 2 - 64;
        if (fy < 0) fy = 0;
        if (fy > 256) fy = 256;
      }
      for (x = 0; x < out_w; ++x) {
        int sx_idx = g_xmap[x];
        int sx2 = sx_idx + 1 < sw ? sx_idx + 1 : sx_idx;
        int fx = (int)(((uint64_t)x * (uint64_t)sw * 256u) / (uint64_t)out_w) -
                 sx_idx * 256;
        uint32_t top, bot;
        if (g_filter_sharp) {
          fx = fx * 3 / 2 - 64;
          if (fx < 0) fx = 0;
          if (fx > 256) fx = 256;
        }
        top = lerp_rgba(s[sx_idx], s[sx2], fx);
        bot = lerp_rgba(s2[sx_idx], s2[sx2], fx);
        row[x] = lerp_rgba(top, bot, fy) | 0xff000000u;
      }
    } else {
      for (x = 0; x < out_w; ++x) row[x] = s[g_xmap[x]] | 0xff000000u;
    }
  }
}

void plat_present_rgba(const uint32_t *pixels, int w, int h) {
  {
    uint64_t now = armTicksToNs(armGetSystemTick()) / 1000ull;
    if (now - g_log_last_flush_us > 1000000ull) nx_log_flush();
  }
  uint32_t stride = 0;
  uint8_t *fb;

  if (g_shutdown_done || !pixels || w <= 0 || h <= 0) return;

  g_guest_w = w;
  g_guest_h = h;

  if (!g_fb_ready) {
#if IOSRT_NX_CONSOLE
    if (g_console_active) {
      /* The console owns the default window until it is shut down, so drop it
       * now (boot diagnostics are already on screen / in the log buffer). */
      LOGI(TAG, "leaving text console, switching to framebuffer");
      consoleExit(NULL);
      g_console_active = false;
    }
#endif
    if (!fb_init()) return;
  }

  fb = (uint8_t *)framebufferBegin(&g_fb, &stride);
  if (!fb) {
    LOGE(TAG, "framebufferBegin returned NULL");
    return;
  }
  blit_scaled(fb, (int)stride, g_fb_w, g_fb_h, pixels, w, h);
  framebufferEnd(&g_fb);

  g_frames++;
  if (g_max_frames > 0 && g_frames >= (uint64_t)g_max_frames) {
    LOGI(TAG, "reached max_frames=%d, exiting", g_max_frames);
    plat_shutdown();
    exit(0);
  }
}

uint64_t plat_frame_count(void) { return g_frames; }

bool plat_screen_to_guest(int sx, int sy, int *gx, int *gy) {
  if (g_rect_w <= 0 || g_rect_h <= 0 || g_guest_w <= 0 || g_guest_h <= 0)
    return false;
  if (sx < g_rect_x || sy < g_rect_y || sx >= g_rect_x + g_rect_w ||
      sy >= g_rect_y + g_rect_h)
    return false;
  if (gx)
    *gx = ((sx - g_rect_x) * g_guest_w) / g_rect_w;
  if (gy)
    *gy = ((sy - g_rect_y) * g_guest_h) / g_rect_h;
  return true;
}

/* ------------------------------------------------------------------ */
/* Audio                                                               */
/* ------------------------------------------------------------------ */

#define AUDIO_BUF_BYTES (AUDIO_BUF_FRAMES * AUDIO_CHANNELS * (int)sizeof(int16_t))

static void audio_reclaim(void) {
  AudioOutBuffer *released = NULL;
  u32 count = 0;
  while (R_SUCCEEDED(audoutGetReleasedAudioOutBuffer(&released, &count)) && count > 0) {
    int i;
    for (i = 0; i < AUDIO_BUF_COUNT; ++i) {
      if (released == &g_abuf[i]) {
        g_abuf_busy[i] = false;
        break;
      }
    }
    released = NULL;
    count = 0;
  }
}

static int audio_alloc_buf(void) {
  int i;
  for (i = 0; i < AUDIO_BUF_COUNT; ++i)
    if (!g_abuf_busy[i]) return i;
  return -1;
}

static void audio_note_drop(void) {
  uint64_t now = plat_time_us();
  g_audio_drops++;
  if (now - g_audio_drop_log_us >= 1000000ull) {
    LOGW("audio", "output queue full, dropped %u frames so far", g_audio_drops);
    g_audio_drop_log_us = now;
  }
}

static void audio_submit(void) {
  AudioOutBuffer *b;
  if (g_cur_buf < 0 || g_cur_frames <= 0) return;
  b = &g_abuf[g_cur_buf];
  b->data_size = (u64)g_cur_frames * AUDIO_CHANNELS * sizeof(int16_t);
  b->data_offset = 0;
  armDCacheFlush(b->buffer, (size_t)b->data_size);
  if (R_FAILED(audoutAppendAudioOutBuffer(b))) {
    LOGW("audio", "audoutAppendAudioOutBuffer failed");
    g_cur_frames = 0;
    return;
  }
  g_abuf_busy[g_cur_buf] = true;
  g_cur_frames = 0;
  audio_reclaim();
  g_cur_buf = audio_alloc_buf();
}

static void audio_put_frame(int16_t l, int16_t r) {
  int16_t *dst;
  if (g_cur_buf < 0) {
    audio_reclaim();
    g_cur_buf = audio_alloc_buf();
    if (g_cur_buf < 0) {
      audio_note_drop();
      return;
    }
  }
  dst = (int16_t *)g_abuf[g_cur_buf].buffer + (size_t)g_cur_frames * AUDIO_CHANNELS;
  dst[0] = l;
  dst[1] = r;
  if (++g_cur_frames >= AUDIO_BUF_FRAMES) audio_submit();
}

static void audio_close(void) {
  int i;
  if (!g_audio_open) return;
  audio_submit();
  audoutStopAudioOut();
  audoutExit();
  for (i = 0; i < AUDIO_BUF_COUNT; ++i) g_abuf_busy[i] = false;
  g_audio_open = false;
  g_cur_buf = -1;
  g_cur_frames = 0;
  if (g_amem) {
    free(g_amem);
    g_amem = NULL;
  }
  LOGI("audio", "audio output closed (%u frames dropped)", g_audio_drops);
}

bool plat_audio_open(int rate) {
  Result rc;
  u32 out_rate = 0, out_channels = 0;
  PcmFormat format = PcmFormat_Invalid;
  AudioOutState state = AudioOutState_Stopped;
  char device_names[0x100 * 4];
  u32 device_count = 0;
  int i;

  if (rate <= 0) rate = AUDIO_RATE;
  audio_close();

  g_amem = (int16_t *)memalign(0x1000, (size_t)AUDIO_BUF_BYTES * AUDIO_BUF_COUNT);
  if (!g_amem) {
    LOGE("audio", "out of memory for %d audio buffers", AUDIO_BUF_COUNT);
    return false;
  }
  memset(g_amem, 0, (size_t)AUDIO_BUF_BYTES * AUDIO_BUF_COUNT);

  rc = audoutInitialize();
  if (R_FAILED(rc)) {
    LOGE("audio", "audoutInitialize failed: 0x%08x", (unsigned)rc);
    free(g_amem);
    g_amem = NULL;
    return false;
  }
  audoutListAudioOuts(device_names, 4, &device_count);
  rc = audoutOpenAudioOut(device_count > 0 ? device_names : NULL, NULL, AUDIO_RATE,
                          AUDIO_CHANNELS, &out_rate, &out_channels, &format, &state);
  if (R_FAILED(rc)) {
    LOGE("audio", "audoutOpenAudioOut failed: 0x%08x", (unsigned)rc);
    audoutExit();
    free(g_amem);
    g_amem = NULL;
    return false;
  }
  LOGI("audio", "opened %u Hz %u ch (requested %d Hz), format %d", out_rate,
       out_channels, rate, (int)format);
  if (out_rate == 0) out_rate = AUDIO_RATE;
  if (format != PcmFormat_Int16) {
    LOGW("audio", "unexpected PCM format %d, continuing as PCM16", (int)format);
  }

  for (i = 0; i < AUDIO_BUF_COUNT; ++i) {
    g_abuf[i].next = NULL;
    g_abuf[i].buffer = (uint8_t *)g_amem + (size_t)i * AUDIO_BUF_BYTES;
    g_abuf[i].buffer_size = AUDIO_BUF_BYTES;
    g_abuf[i].data_size = 0;
    g_abuf[i].data_offset = 0;
    g_abuf_busy[i] = false;
  }

  rc = audoutStartAudioOut();
  if (R_FAILED(rc)) {
    LOGE("audio", "audoutStartAudioOut failed: 0x%08x", (unsigned)rc);
    audoutExit();
    free(g_amem);
    g_amem = NULL;
    return false;
  }

  g_src_rate = rate;
  g_step = (double)g_src_rate / (double)out_rate;
  if (g_step <= 0.0) g_step = 1.0;
  g_phase = 0.0;
  g_prev[0] = g_prev[1] = 0;
  g_cur_buf = 0;
  g_cur_frames = 0;
  g_audio_drops = 0;
  g_audio_drop_log_us = plat_time_us();
  g_audio_open = true;
  LOGI("audio", "resampling %d Hz -> %u Hz (step %.4f), %d x %d-frame buffers",
       g_src_rate, out_rate, g_step, AUDIO_BUF_COUNT, AUDIO_BUF_FRAMES);
  return true;
}

void plat_audio_close(void) { audio_close(); }

int plat_audio_write(const int16_t *frames, int frames_count) {
  int i;
  if (!g_audio_open || !frames || frames_count <= 0) return 0;

  for (i = 0; i < frames_count; ++i) {
    int16_t l = frames[(size_t)i * 2];
    int16_t r = frames[(size_t)i * 2 + 1];
    while (g_phase < 1.0) {
      int16_t ol = (int16_t)(g_prev[0] + (int)((double)(l - g_prev[0]) * g_phase));
      int16_t orr = (int16_t)(g_prev[1] + (int)((double)(r - g_prev[1]) * g_phase));
      audio_put_frame(ol, orr);
      g_phase += g_step;
    }
    g_phase -= 1.0;
    g_prev[0] = l;
    g_prev[1] = r;
  }

  /* Keep latency bounded: submit partially filled chunks once they are 3/4
   * full (about 16 ms) instead of waiting for the next full buffer. */
  if (g_cur_buf >= 0 && g_cur_frames >= (AUDIO_BUF_FRAMES * 3) / 4) audio_submit();

  return frames_count;
}

int plat_audio_free(void) {
  int free_buffers = 0;
  int i;
  if (!g_audio_open) return 0;
  audio_reclaim();
  for (i = 0; i < AUDIO_BUF_COUNT; ++i)
    if (!g_abuf_busy[i] && i != g_cur_buf) free_buffers++;
  return free_buffers * AUDIO_BUF_FRAMES +
         (g_cur_buf >= 0 ? AUDIO_BUF_FRAMES - g_cur_frames : 0);
}

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

static void request_exit(int code) {
  LOGI(TAG, "exit combo (L+R+Minus) held, requesting shutdown");
  if (iosrt_request_exit) {
    iosrt_request_exit(code);
    return;
  }
  plat_shutdown();
  exit(code);
}

static void set_button(PlatInput *in, int idx, bool down) {
  in->down[idx] = down ? 1u : 0u;
  in->pressed[idx] = (down && !g_prev_buttons[idx]) ? 1u : 0u;
  in->released[idx] = (!down && g_prev_buttons[idx]) ? 1u : 0u;
  g_prev_buttons[idx] = down ? 1u : 0u;
}

void plat_poll_input(PlatInput *in) {
  u64 buttons = 0;
  HidAnalogStickState ls, rs;
  size_t touch_count;

  if (!in) return;
  memset(in, 0, sizeof *in);
  in->touch_active = 0;
  in->touch_x = in->touch_y = -1;

  if (!g_pad_ready) {
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);
    g_pad_ready = true;
  }
  padUpdate(&g_pad);
  buttons = padGetButtons(&g_pad);

#define MAP_BTN(plat, nxbtn) set_button(in, (plat), (buttons & (nxbtn)) != 0)
  MAP_BTN(PLAT_BTN_A, HidNpadButton_A);
  MAP_BTN(PLAT_BTN_B, HidNpadButton_B);
  MAP_BTN(PLAT_BTN_X, HidNpadButton_X);
  MAP_BTN(PLAT_BTN_Y, HidNpadButton_Y);
  MAP_BTN(PLAT_BTN_L, HidNpadButton_L);
  MAP_BTN(PLAT_BTN_R, HidNpadButton_R);
  MAP_BTN(PLAT_BTN_ZL, HidNpadButton_ZL);
  MAP_BTN(PLAT_BTN_ZR, HidNpadButton_ZR);
  MAP_BTN(PLAT_BTN_PLUS, HidNpadButton_Plus);
  MAP_BTN(PLAT_BTN_MINUS, HidNpadButton_Minus);
  MAP_BTN(PLAT_BTN_UP, HidNpadButton_Up);
  MAP_BTN(PLAT_BTN_DOWN, HidNpadButton_Down);
  MAP_BTN(PLAT_BTN_LEFT, HidNpadButton_Left);
  MAP_BTN(PLAT_BTN_RIGHT, HidNpadButton_Right);
  MAP_BTN(PLAT_BTN_LSTICK, HidNpadButton_StickL);
  MAP_BTN(PLAT_BTN_RSTICK, HidNpadButton_StickR);
  /* Home and Capture are HidSystemButton on this libnx version (not part of
   * HidNpadButton), so they stay unpressed; games rarely need them anyway. */
#undef MAP_BTN

  ls = padGetStickPos(&g_pad, 0);
  rs = padGetStickPos(&g_pad, 1);
  in->lx = (int16_t)ls.x;
  in->ly = (int16_t)ls.y;
  in->rx = (int16_t)rs.x;
  in->ry = (int16_t)rs.y;

  memset(&g_touch_state, 0, sizeof g_touch_state);
  touch_count = hidGetTouchScreenStates(&g_touch_state, 1);
  if (touch_count > 0 && g_touch_state.count > 0) {
    /* Screen (1280x720) coordinates; the UIKit HLE maps them to the guest. */
    in->touch_active = 1;
    in->touch_x = (int)g_touch_state.touches[0].x;
    in->touch_y = (int)g_touch_state.touches[0].y;
  }

  /* L + R + Minus held for one second exits to hbmenu. */
  if (in->down[PLAT_BTN_L] && in->down[PLAT_BTN_R] && in->down[PLAT_BTN_MINUS]) {
    uint64_t now = plat_time_us();
    if (g_exit_hold_us == 0) {
      g_exit_hold_us = now;
    } else if (!g_exit_requested && now - g_exit_hold_us >= 1000000ull) {
      g_exit_requested = true;
      request_exit(0);
    }
  } else {
    g_exit_hold_us = 0;
  }
}

bool plat_is_switch(void) { return true; }

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

static void set_root(char *root, const char *dir) {
  size_t n;
  copy_str(root, PATH_MAX_LEN, dir);
  n = strlen(root);
  while (n > 1 && root[n - 1] == '/') root[--n] = '\0';
  if (n + 1 < PATH_MAX_LEN) {
    root[n] = '/';
    root[n + 1] = '\0';
  }
}

bool plat_init(const IosrtConfig *cfg) {
  const char *app_dir;
  const char *data_dir;
  IosrtLogLevel level = LOG_INFO;

  g_start_ns = armTicksToNs(armGetSystemTick());

  app_dir = (cfg && cfg->app_dir && cfg->app_dir[0])
                ? cfg->app_dir
                : "sdmc:/switch/zombieinfection_nx/app";
  data_dir = (cfg && cfg->data_dir && cfg->data_dir[0])
                 ? cfg->data_dir
                 : "sdmc:/switch/zombieinfection_nx";
  set_root(g_app_root, app_dir);
  set_root(g_data_root, data_dir);

  /* fsdevMountSdmc() is a no-op when libnx already mounted the SD card. */
  fsdevMountSdmc();
  make_dirs("sdmc:/switch");
  make_dirs(g_data_root);
  {
    char sub[OUT_PATH_LEN];
    snprintf(sub, sizeof sub, "%sapp", g_data_root);
    make_dirs(sub);
    snprintf(sub, sizeof sub, "%ssaves", g_data_root);
    make_dirs(sub);
    snprintf(sub, sizeof sub, "%slogs", g_data_root);
    make_dirs(sub);
  }

  nx_log_open();
  if (cfg && cfg->trace_boot) level = LOG_DEBUG;
  log_init(level, NULL); /* lines are streamed to logs/log.txt as they arrive */

  /* IOSRT_NX_FILTER=bilinear|sharp selects the optional filtering path; the
   * default is nearest-neighbour. */
  {
    const char *filter = getenv("IOSRT_NX_FILTER");
    if (filter && !strcmp(filter, "sharp")) g_filter_sharp = true;
    else if (filter && !strcmp(filter, "bilinear")) g_filter_bilinear = true;
  }

  g_max_frames = cfg ? cfg->max_frames : 0;

  if (cfg) {
    g_guest_w = cfg->width;
    g_guest_h = cfg->height;
  }

#if IOSRT_NX_CONSOLE
  consoleInit(NULL);
  g_console_active = true;
#endif

  LOGI(TAG, "iOSRuntime_nx Switch backend %s (build %s %s)", IOSRT_VERSION, __DATE__, __TIME__);
  LOGI(TAG, "app root  : %s", g_app_root);
  LOGI(TAG, "data root : %s", g_data_root);
  LOGI(TAG, "mode      : %s", appletGetOperationMode() == AppletOperationMode_Console
                                 ? "docked (1080p output)"
                                 : "handheld (720p output)");
  LOGI(TAG, "screen    : %dx%d", g_fb_w, g_fb_h);
  if (cfg)
    LOGI(TAG, "guest     : %dx%d, arena %u MB, max_frames %d", cfg->width,
         cfg->height, (unsigned)(cfg->arena_size >> 20), cfg->max_frames);
  else
    LOGI(TAG, "guest     : no IosrtConfig supplied");

  /* This libnx sizes the heap itself (__nx_dynamic); probe a large allocation
   * once so the log says up front whether hbmenu gave us enough memory. */
  {
    void *probe = malloc(256u * 1024u * 1024u);
    if (probe) {
      LOGI(TAG, "heap      : 256 MB probe allocation succeeded");
      free(probe);
    } else {
      LOGW(TAG, "heap      : 256 MB probe allocation FAILED (tight applet heap)");
    }
  }

  padConfigureInput(1, HidNpadStyleSet_NpadStandard);
  padInitializeDefault(&g_pad);
  g_pad_ready = true;
  hidInitializeTouchScreen();

  return true;
}

void plat_shutdown(void) {
  if (g_shutdown_done) return;
  g_shutdown_done = true;

  audio_close();
  LOGI(TAG, "shutdown: %llu frames presented, %.3f s elapsed",
       (unsigned long long)g_frames, (double)plat_time_us() / 1e6);
  log_buffer_flush();

#if IOSRT_NX_CONSOLE
  if (g_console_active) {
    consoleExit(NULL);
    g_console_active = false;
  }
#endif
  if (g_fb_ready) {
    framebufferClose(&g_fb);
    g_fb_ready = false;
  }
  log_shutdown();
  if (g_log_buf) {
    free(g_log_buf);
    g_log_buf = NULL;
    g_log_len = g_log_cap = 0;
  }
}
