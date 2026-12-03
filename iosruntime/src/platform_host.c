/**
 * @file platform_host.c
 * @brief Windows host backend for iosrt/platform.h.
 *
 * The host build is deliberately headless: it never opens a window, it dumps
 * frames to disk instead.  That makes automated testing possible on a build
 * machine (and on this machine, which has no Switch).
 *
 * Outputs (all under the data dir, which defaults to <exe dir>/data):
 *
 *      data/log.txt                 run log (stdout mirror, appended)
 *      data/frames/frame_00001.ppm  one P6 PPM per presented frame
 *      data/audio.wav               PCM16 stereo WAV of everything written
 *      data/Documents/              redirected guest Documents directory
 *
 * Command line / environment (also exported to main() through the helpers at
 * the bottom of this file, so a host main() can build an IosrtConfig):
 *
 *      --app <dir>        IOSRT_APP_DIR       extracted .app bundle
 *      --data <dir>       IOSRT_DATA_DIR      writable directory
 *      --frames N         IOSRT_MAX_FRAMES    stop (exit 0) after N frames
 *                         IOSRT_DUMP_FRAMES   dump PPM frames (1/0; default:
 *                                             on when a frame limit is set)
 *      --arena MB         IOSRT_ARENA_MB      guest arena size hint
 *      --width N/--height N                   guest framebuffer size hint
 *      --flip-frames      IOSRT_PPM_FLIP      flip PPM rows (bottom-up source)
 *      --trace            IOSRT_TRACE         verbose boot logging
 *                         IOSRT_LOG_LEVEL     trace|debug|info|warn|error
 *
 * Notes for the runtime author:
 *  - plat_path() prefers "Documents" over ".app": a path such as
 *    ".../ZombieInfectioniPadUS.app/Documents/save.dat" lands in
 *    <data>/Documents/save.dat, never in the read-only bundle.
 *  - There is no keyboard/mouse input on the host (plat_poll_input() returns
 *    an all-zero state with touch_x/y = -1).  Recording a scripted input file
 *    was left out on purpose: the guest run is driven by HLE tests instead.
 *  - PPM orientation: the guest framebuffer is top-left origin (platform.h and
 *    platform_nx.c both say so), therefore frames are written without a
 *    vertical flip, exactly like the Switch presents them.  The task brief
 *    asked for a flip "so the image is upright", which is only true for a
 *    bottom-up source; pass --flip-frames (or IOSRT_PPM_FLIP=1) for that case.
 *  - The audio sink is a WAV file, so plat_audio_free() reports a large queue
 *    and plat_audio_write() never fails for lack of space.  No resampling is
 *    done on the host: the WAV is written at the requested rate.
 */
#if !defined(_WIN32)
#error "platform_host.c is the Windows backend; use platform_nx.c on the Switch"
#endif

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <direct.h>
#include <io.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "iosrt/iosrt.h"
#include "iosrt/log.h"
#include "iosrt/platform.h"

#define TAG "host"
#define PATH_MAX_LEN 900
#define OUT_PATH_LEN 1024
#define PLAT_OUT_SIZE 1024

/* log.c exposes this so the backend can avoid opening the same file twice
 * (see the comment at the top of log.c).  Not part of log.h. */
extern bool iosrt_log_has_sink(void);

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

typedef struct HostOptions {
  char app_dir[PATH_MAX_LEN];
  char data_dir[PATH_MAX_LEN];
  int max_frames;
  int arena_mb;
  int width, height;
  bool dump_frames;
  bool dump_explicit;
  bool flip_frames;
  bool trace;
  IosrtLogLevel log_level;
} HostOptions;

static HostOptions g_opt;

static char g_app_root[PATH_MAX_LEN];  /* trailing slash */
static char g_data_root[PATH_MAX_LEN]; /* trailing slash */
static char g_exe_dir[PATH_MAX_LEN];   /* no trailing slash */
static char g_log_path[OUT_PATH_LEN];
static char g_wav_path[OUT_PATH_LEN];

static FILE *g_runlog;
static bool g_stdout_is_tty;
static bool g_shutdown_done;

static LARGE_INTEGER g_qpc_freq;
static LARGE_INTEGER g_qpc_start;
static bool g_timer_ready;

static uint64_t g_frames;
static int g_max_frames;
static bool g_dump_frames;
static bool g_flip_frames;
static bool g_dump_warned;
static uint64_t g_fps_window_start;
static uint64_t g_fps_window_frames;

/* Audio sink. */
static FILE *g_wav;
static uint32_t g_wav_rate;
static uint32_t g_wav_frames;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static bool is_sep(char c) { return c == '/' || c == '\\'; }

static bool file_exists(const char *path) {
  struct stat st;
  return path && path[0] && stat(path, &st) == 0;
}

static bool dir_exists(const char *path) {
  struct stat st;
  return path && path[0] && stat(path, &st) == 0 && (st.st_mode & _S_IFDIR) != 0;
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

static void to_forward_slashes(char *s) {
  for (; s && *s; ++s)
    if (*s == '\\') *s = '/';
}

static void make_dirs(const char *path) {
  char tmp[PATH_MAX_LEN];
  size_t i;
  if (!path || !path[0]) return;
  copy_str(tmp, sizeof tmp, path);
  for (i = 1; tmp[i]; ++i) {
    if (is_sep(tmp[i]) && tmp[i - 1] != ':') {
      char saved = tmp[i];
      tmp[i] = '\0';
      if (tmp[0]) _mkdir(tmp);
      tmp[i] = saved;
    }
  }
  _mkdir(tmp);
}

static void full_path(const char *path, char *out, size_t out_size) {
  char buf[PATH_MAX_LEN];
  DWORD n;
  if (!path || !path[0]) {
    copy_str(out, out_size, ".");
    return;
  }
  n = GetFullPathNameA(path, (DWORD)sizeof buf, buf, NULL);
  if (n == 0 || n >= (DWORD)sizeof buf) copy_str(buf, sizeof buf, path);
  to_forward_slashes(buf);
  copy_str(out, out_size, buf);
}

static void strip_trailing_seps(char *s) {
  size_t n = strlen(s);
  while (n > 1 && s[n - 1] == '/') s[--n] = '\0';
}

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

/* Copy `rel` into `out`, dropping "." components and resolving ".." so that a
 * guest path can never escape the roots we hand out. */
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
      /* pop the last component, never above the root */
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

static void host_timer_init(void) {
  QueryPerformanceFrequency(&g_qpc_freq);
  QueryPerformanceCounter(&g_qpc_start);
  g_timer_ready = true;
}

uint64_t plat_time_us(void) {
  LARGE_INTEGER now;
  uint64_t delta;
  if (!g_timer_ready || g_qpc_freq.QuadPart == 0) return 0;
  QueryPerformanceCounter(&now);
  delta = (uint64_t)(now.QuadPart - g_qpc_start.QuadPart);
  return (delta * 1000000ull) / (uint64_t)g_qpc_freq.QuadPart;
}

void plat_sleep_ms(int ms) {
  if (ms <= 0) return;
  Sleep((DWORD)ms);
}

/* ------------------------------------------------------------------ */
/* Options: environment then command line (CLI wins)                   */
/* ------------------------------------------------------------------ */

static const char *env_str(const char *name) {
  const char *v = getenv(name);
  return (v && v[0]) ? v : NULL;
}

static int env_int(const char *name, int fallback) {
  const char *v = env_str(name);
  if (!v) return fallback;
  return (int)strtol(v, NULL, 0);
}

static bool env_bool(const char *name, bool fallback) {
  const char *v = env_str(name);
  if (!v) return fallback;
  if (!strcmp(v, "0") || !strcmp(v, "no") || !strcmp(v, "false") || !strcmp(v, "off"))
    return false;
  return true;
}

static IosrtLogLevel parse_level(const char *s, IosrtLogLevel fallback) {
  if (!s) return fallback;
  if (!strcmp(s, "trace")) return LOG_TRACE;
  if (!strcmp(s, "debug")) return LOG_DEBUG;
  if (!strcmp(s, "info")) return LOG_INFO;
  if (!strcmp(s, "warn") || !strcmp(s, "warning")) return LOG_WARN;
  if (!strcmp(s, "error")) return LOG_ERROR;
  if (!strcmp(s, "none")) return LOG_NONE;
  return fallback;
}

static void read_environment(void) {
  const char *v;
  memset(&g_opt, 0, sizeof g_opt);
  g_opt.log_level = LOG_INFO;

  if ((v = env_str("IOSRT_APP_DIR")) != NULL) copy_str(g_opt.app_dir, sizeof g_opt.app_dir, v);
  if ((v = env_str("IOSRT_DATA_DIR")) != NULL) copy_str(g_opt.data_dir, sizeof g_opt.data_dir, v);
  g_opt.max_frames = env_int("IOSRT_MAX_FRAMES", 0);
  g_opt.arena_mb = env_int("IOSRT_ARENA_MB", 0);
  g_opt.width = env_int("IOSRT_WIDTH", 0);
  g_opt.height = env_int("IOSRT_HEIGHT", 0);
  g_opt.dump_frames = env_bool("IOSRT_DUMP_FRAMES", false);
  g_opt.dump_explicit = env_str("IOSRT_DUMP_FRAMES") != NULL;
  g_opt.flip_frames = env_bool("IOSRT_PPM_FLIP", false);
  g_opt.trace = env_bool("IOSRT_TRACE", false);
  if (g_opt.trace) g_opt.log_level = LOG_DEBUG;
  if ((v = env_str("IOSRT_LOG_LEVEL")) != NULL)
    g_opt.log_level = parse_level(v, g_opt.log_level);
}

/* Split a Windows command line into arguments (the subset of
 * CommandLineToArgvW we need: whitespace separated, double quotes group,
 * backslash-escaped quotes are literal).  argv must hold max_args entries. */
static int split_command_line(char *cmd, char **argv, int max_args) {
  int argc = 0;
  char *p = cmd;
  while (p && *p) {
    bool in_quotes = false;
    while (*p == ' ' || *p == '\t') ++p;
    if (!*p || argc >= max_args) break;
    argv[argc++] = p;
    while (*p) {
      if (*p == '\\' && p[1] == '"') {
        memmove(p, p + 1, strlen(p + 1) + 1);
        ++p;
        continue;
      }
      if (*p == '"') {
        memmove(p, p + 1, strlen(p + 1) + 1);
        in_quotes = !in_quotes;
        continue;
      }
      if (!in_quotes && (*p == ' ' || *p == '\t')) break;
      ++p;
    }
    if (*p) {
      *p = '\0';
      ++p;
    }
  }
  return argc;
}

static const char *match_value(int argc, char **argv, int *i, const char *arg, const char *name) {
  /* supports "--name value" and "--name=value" */
  size_t nl = strlen(name);
  if (strncmp(arg, name, nl) != 0) return NULL;
  if (arg[nl] == '=')
    return arg + nl + 1;
  if (arg[nl] != '\0') return NULL;
  if (*i + 1 >= argc) return NULL;
  ++*i;
  return argv[*i];
}

static void parse_command_line(int argc, char **argv) {
  int i;
  for (i = 1; i < argc; ++i) {
    const char *a = argv[i];
    const char *v;
    if (!a) continue;
    if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
      printf("usage: %s [--app DIR] [--data DIR] [--frames N] [--arena MB]\n"
             "          [--width N] [--height N] [--trace]\n",
             argv[0]);
      fflush(stdout);
      exit(0);
    }
    if ((v = match_value(argc, argv, &i, a, "--app")) != NULL) {
      copy_str(g_opt.app_dir, sizeof g_opt.app_dir, v);
      continue;
    }
    if ((v = match_value(argc, argv, &i, a, "--data")) != NULL) {
      copy_str(g_opt.data_dir, sizeof g_opt.data_dir, v);
      continue;
    }
    if ((v = match_value(argc, argv, &i, a, "--frames")) != NULL) {
      g_opt.max_frames = (int)strtol(v, NULL, 0);
      g_opt.dump_frames = true; /* --frames implies PPM dumping */
      g_opt.dump_explicit = true;
      continue;
    }
    if ((v = match_value(argc, argv, &i, a, "--arena")) != NULL) {
      g_opt.arena_mb = (int)strtol(v, NULL, 0);
      continue;
    }
    if ((v = match_value(argc, argv, &i, a, "--width")) != NULL) {
      g_opt.width = (int)strtol(v, NULL, 0);
      continue;
    }
    if ((v = match_value(argc, argv, &i, a, "--height")) != NULL) {
      g_opt.height = (int)strtol(v, NULL, 0);
      continue;
    }
    if (!strcmp(a, "--trace")) {
      g_opt.trace = true;
      if (g_opt.log_level > LOG_DEBUG) g_opt.log_level = LOG_DEBUG;
      continue;
    }
    if (!strcmp(a, "--dump-frames")) {
      g_opt.dump_frames = true;
      g_opt.dump_explicit = true;
      continue;
    }
    if (!strcmp(a, "--flip-frames")) {
      g_opt.flip_frames = true;
      continue;
    }
    if (!strcmp(a, "--no-flip-frames")) {
      g_opt.flip_frames = false;
      continue;
    }
    LOGW(TAG, "ignoring unknown argument '%s'", a);
  }
}

/* ------------------------------------------------------------------ */
/* Roots                                                               */
/* ------------------------------------------------------------------ */

static void init_exe_dir(void) {
  char buf[PATH_MAX_LEN];
  DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)sizeof buf);
  if (n == 0 || n >= (DWORD)sizeof buf) {
    copy_str(buf, sizeof buf, ".");
  }
  to_forward_slashes(buf);
  {
    char *slash = strrchr(buf, '/');
    if (slash) *slash = '\0';
    else copy_str(buf, sizeof buf, ".");
  }
  full_path(buf, g_exe_dir, sizeof g_exe_dir);
  strip_trailing_seps(g_exe_dir);
}

static void set_root(char *root, const char *dir) {
  char abs[PATH_MAX_LEN];
  size_t n;
  full_path(dir, abs, sizeof abs);
  strip_trailing_seps(abs);
  copy_str(root, PATH_MAX_LEN, abs);
  n = strlen(root);
  if (n + 1 < PATH_MAX_LEN) {
    root[n] = '/';
    root[n + 1] = '\0';
  }
}

static const char *default_app_dir(char *out, size_t out_size) {
  static const char *kCandidates[] = {
      "app",
      "work/app/Payload/ZombieInfectioniPadUS.app",
      "ZombieInfectioniPadUS.app",
  };
  char cwd[PATH_MAX_LEN];
  char try_path[OUT_PATH_LEN];
  size_t i;

  snprintf(try_path, sizeof try_path, "%s/app", g_exe_dir);
  if (dir_exists(try_path)) {
    copy_str(out, out_size, try_path);
    return out;
  }
  if (_getcwd(cwd, (int)sizeof cwd) != NULL) {
    to_forward_slashes(cwd);
    for (i = 0; i < sizeof kCandidates / sizeof kCandidates[0]; ++i) {
      snprintf(try_path, sizeof try_path, "%s/%s", cwd, kCandidates[i]);
      if (dir_exists(try_path)) {
        copy_str(out, out_size, try_path);
        return out;
      }
    }
  }
  snprintf(out, out_size, "%s/app", g_exe_dir);
  return out;
}

static const char *default_data_dir(char *out, size_t out_size) {
  snprintf(out, out_size, "%s/data", g_exe_dir);
  return out;
}

/* ------------------------------------------------------------------ */
/* Path translation                                                    */
/* ------------------------------------------------------------------ */

static void strip_file_url(char *path) {
  char *p;
  if (!str_istr(path, "file://") || str_istr(path, "file://") != path) return;
  p = path + 7;
  if (!strncmp(p, "localhost/", 10)) p += 9; /* keep the leading '/' */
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

  /* Guest paths may be bundle-relative or absolute iOS paths.  Normalise the
   * separators up front so the component searches below see one form. */
  to_forward_slashes(src);

  /* 1) Documents: the writable directory on iOS.  Checked before the .app
   *    rule because iOS hands out "<bundle>/Documents/..." in some APIs. */
  hit = str_istr(src, "documents/");
  if (hit) {
    char rel[PATH_MAX_LEN];
    snprintf(rel, sizeof rel, "Documents/%s", hit + 10);
    join_into(out, out_size, g_data_root, rel);
    return out;
  }
  {
    size_t n = strlen(src);
    if (n >= 9 && !strcmp((char *)(src + n - 9), "documents")) {
      join_into(out, out_size, g_data_root, "Documents");
      return out;
    }
  }

  /* 2) Anything below an .app bundle maps into the extracted bundle root. */
  hit = str_istr(src, ".app/");
  if (hit) {
    join_into(out, out_size, g_app_root, hit + 5);
    return out;
  }
  {
    size_t n = strlen(src);
    if (n >= 4 && !strcmp((char *)(src + n - 4), ".app")) {
      copy_str(out, out_size, g_app_root);
      return out;
    }
  }

  /* 3) Plain relative path: bundle first (it holds the assets), then data. */
  {
    char candidate[PATH_MAX_LEN];
    join_into(candidate, sizeof candidate, g_app_root, src);
    if (file_exists(candidate)) {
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
/* Console                                                             */
/* ------------------------------------------------------------------ */

void plat_write_console(const char *text, size_t len) {
  if (!text || len == 0) return;
  fwrite(text, 1, len, stdout);
  if (g_runlog) {
    fwrite(text, 1, len, g_runlog);
    fflush(g_runlog); /* the log file is always complete, even after a crash */
  }
  /* Keep the console responsive when a human watches it, but do not pay a
   * flush per line when stdout is redirected (trace_imports can be loud). */
  if (g_stdout_is_tty) fflush(stdout);
}

/* ------------------------------------------------------------------ */
/* Frame dumping                                                       */
/* ------------------------------------------------------------------ */

static void write_ppm(const uint32_t *pixels, int w, int h, unsigned index) {
  char path[OUT_PATH_LEN];
  char *row;
  int y;

  if (!g_dump_frames || w <= 0 || h <= 0) return;

  snprintf(path, sizeof path, "%sframes/frame_%05u.ppm", g_data_root, index);
  {
    FILE *f = fopen(path, "wb");
    if (!f) {
      if (!g_dump_warned) {
        LOGE(TAG, "cannot open frame dump '%s'", path);
        g_dump_warned = true;
      }
      return;
    }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    row = (char *)malloc((size_t)w * 3u);
    if (!row) {
      fclose(f);
      return;
    }
    /* PPM rows are top-to-bottom.  The guest framebuffer is top-left origin
     * (see platform.h and platform_nx.c), so no flip is needed for an upright
     * image; --flip-frames / IOSRT_PPM_FLIP=1 flips for bottom-up sources
     * (e.g. raw glReadPixels output). */
    if (g_flip_frames) {
      for (y = h - 1; y >= 0; --y) {
        const uint32_t *src = pixels + (size_t)y * (size_t)w;
        int x;
        for (x = 0; x < w; ++x) {
          uint32_t px = src[x];
          row[x * 3 + 0] = (char)(px & 0xffu);
          row[x * 3 + 1] = (char)((px >> 8) & 0xffu);
          row[x * 3 + 2] = (char)((px >> 16) & 0xffu);
        }
        fwrite(row, 3, (size_t)w, f);
      }
    } else {
      for (y = 0; y < h; ++y) {
        const uint32_t *src = pixels + (size_t)y * (size_t)w;
        int x;
        for (x = 0; x < w; ++x) {
          uint32_t px = src[x];
          row[x * 3 + 0] = (char)(px & 0xffu);
          row[x * 3 + 1] = (char)((px >> 8) & 0xffu);
          row[x * 3 + 2] = (char)((px >> 16) & 0xffu);
        }
        fwrite(row, 3, (size_t)w, f);
      }
    }
    free(row);
    fclose(f);
  }
}

static void present_stats(int w, int h) {
  uint64_t now = plat_time_us();
  g_fps_window_frames++;
  if (now - g_fps_window_start >= 1000000ull) {
    double secs = (double)(now - g_fps_window_start) / 1e6;
    double fps = secs > 0.0 ? (double)g_fps_window_frames / secs : 0.0;
    LOGI("present", "frame %llu  %.1f fps  %.2f ms/frame  (%dx%d)", 
         (unsigned long long)g_frames, fps,
         g_fps_window_frames ? (secs * 1000.0) / (double)g_fps_window_frames : 0.0,
         w, h);
    g_fps_window_start = now;
    g_fps_window_frames = 0;
  }
}

void plat_present_rgba(const uint32_t *pixels, int w, int h) {
  if (g_shutdown_done || !pixels || w <= 0 || h <= 0) return;

  g_frames++;
  if (g_dump_frames) write_ppm(pixels, w, h, (unsigned)g_frames);
  present_stats(w, h);

  if (g_max_frames > 0 && g_frames >= (uint64_t)g_max_frames) {
    LOGI("present", "reached max_frames=%d, exiting", g_max_frames);
    plat_shutdown();
    exit(0);
  }
}

uint64_t plat_frame_count(void) { return g_frames; }

/* ------------------------------------------------------------------ */
/* Audio: RIFF/WAVE file sink                                          */
/* ------------------------------------------------------------------ */

static void put_u16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put_u32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wav_write_header(FILE *f, uint32_t rate, uint32_t frames) {
  uint8_t h[44];
  uint32_t data_bytes = frames * 4u;
  memset(h, 0, sizeof h);
  memcpy(h + 0, "RIFF", 4);
  put_u32(h + 4, 36u + data_bytes);
  memcpy(h + 8, "WAVE", 4);
  memcpy(h + 12, "fmt ", 4);
  put_u32(h + 16, 16u);
  put_u16(h + 20, 1u);              /* PCM */
  put_u16(h + 22, 2u);              /* stereo */
  put_u32(h + 24, rate);
  put_u32(h + 28, rate * 4u);       /* byte rate */
  put_u16(h + 32, 4u);              /* block align */
  put_u16(h + 34, 16u);             /* bits per sample */
  memcpy(h + 36, "data", 4);
  put_u32(h + 40, data_bytes);
  fwrite(h, 1, sizeof h, f);
}

bool plat_audio_open(int rate) {
  if (rate <= 0) rate = 48000;
  plat_audio_close();
  snprintf(g_wav_path, sizeof g_wav_path, "%saudio.wav", g_data_root);
  g_wav = fopen(g_wav_path, "wb");
  if (!g_wav) {
    LOGE(TAG, "cannot open audio sink '%s'", g_wav_path);
    return false;
  }
  g_wav_rate = (uint32_t)rate;
  g_wav_frames = 0;
  wav_write_header(g_wav, g_wav_rate, 0);
  LOGI("audio", "host audio sink: %s (%d Hz, PCM16 stereo)", g_wav_path, rate);
  return true;
}

void plat_audio_close(void) {
  if (!g_wav) return;
  fflush(g_wav);
  if (fseek(g_wav, 0, SEEK_SET) == 0) wav_write_header(g_wav, g_wav_rate, g_wav_frames);
  fclose(g_wav);
  g_wav = NULL;
  LOGI("audio", "closed audio sink: %u frames (%.2f s)", g_wav_frames,
       g_wav_rate ? (double)g_wav_frames / (double)g_wav_rate : 0.0);
}

int plat_audio_write(const int16_t *frames, int frames_count) {
  size_t written;
  if (!g_wav || !frames || frames_count <= 0) return 0;
  written = fwrite(frames, 4, (size_t)frames_count, g_wav);
  g_wav_frames += (uint32_t)written;
  return (int)written;
}

int plat_audio_free(void) {
  /* A file sink never blocks; report a queue large enough for any frame's
   * worth of audio (60 Hz frame at 48 kHz is 800 frames). */
  return 1 << 20;
}

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

void plat_poll_input(PlatInput *in) {
  if (!in) return;
  memset(in, 0, sizeof *in);
  in->lx = in->ly = in->rx = in->ry = 0;
  in->touch_active = 0;
  in->touch_x = in->touch_y = -1;
  /* No keyboard/mouse: the host is driven by the test harness, not a player. */
}

bool plat_is_switch(void) { return false; }

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

bool plat_init(const IosrtConfig *cfg) {
  char resolved[OUT_PATH_LEN];
  const char *app_dir;
  const char *data_dir;
  IosrtLogLevel level;

  host_timer_init();
  init_exe_dir();
  read_environment();
  g_stdout_is_tty = _isatty(_fileno(stdout)) != 0;
  {
    char cmdline[4096];
    char *argv[32];
    int argc;
    copy_str(cmdline, sizeof cmdline, GetCommandLineA());
    argc = split_command_line(cmdline, argv, 32);
    parse_command_line(argc, argv);
  }

  /* --- app bundle --------------------------------------------------- */
  if (cfg && cfg->app_dir && cfg->app_dir[0])
    app_dir = cfg->app_dir;
  else if (g_opt.app_dir[0])
    app_dir = g_opt.app_dir;
  else
    app_dir = default_app_dir(resolved, sizeof resolved);
  set_root(g_app_root, app_dir);

  /* --- writable data dir -------------------------------------------- */
  if (cfg && cfg->data_dir && cfg->data_dir[0])
    data_dir = cfg->data_dir;
  else if (g_opt.data_dir[0])
    data_dir = g_opt.data_dir;
  else
    data_dir = default_data_dir(resolved, sizeof resolved);
  set_root(g_data_root, data_dir);

  make_dirs(g_data_root);
  {
    char sub[OUT_PATH_LEN];
    snprintf(sub, sizeof sub, "%sDocuments", g_data_root);
    make_dirs(sub);
    snprintf(sub, sizeof sub, "%ssaves", g_data_root);
    make_dirs(sub);
    if (!dir_exists(g_data_root)) {
      fprintf(stderr, "iosrt: cannot create data directory '%s'\n", g_data_root);
      return false;
    }
  }

  /* --- frame dumping ------------------------------------------------ */
  g_max_frames = (cfg && cfg->max_frames > 0) ? cfg->max_frames : g_opt.max_frames;
  /* A bounded run (max_frames set by the caller or by --frames) dumps frames
   * unless the caller explicitly said otherwise: the host runtime is the
   * headless bring-up path, so snapshots are the expected output. */
  g_dump_frames = g_opt.dump_explicit ? g_opt.dump_frames : (g_max_frames > 0);
  g_flip_frames = g_opt.flip_frames;
  if (g_dump_frames) {
    char frames_dir[OUT_PATH_LEN];
    snprintf(frames_dir, sizeof frames_dir, "%sframes", g_data_root);
    make_dirs(frames_dir);
  }

  /* --- logging ------------------------------------------------------ */
  level = g_opt.log_level;
  if (cfg && cfg->trace_boot && level > LOG_DEBUG) level = LOG_DEBUG;
  snprintf(g_log_path, sizeof g_log_path, "%slog.txt", g_data_root);
  g_runlog = fopen(g_log_path, "ab");
  log_init(level, (cfg && cfg->trace_boot) ? g_log_path : NULL);
  if (iosrt_log_has_sink()) {
    /* log.c owns data_dir/log.txt in trace mode; do not keep a second handle. */
    if (g_runlog) {
      fclose(g_runlog);
      g_runlog = NULL;
    }
  }

  g_fps_window_start = plat_time_us();
  g_fps_window_frames = 0;

  LOGI(TAG, "iOSRuntime_nx host backend %s", IOSRT_VERSION);
  LOGI(TAG, "app root  : %s", g_app_root);
  LOGI(TAG, "data root : %s", g_data_root);
  LOGI(TAG, "run log   : %s", g_log_path);
  LOGI(TAG, "frames    : %s (max %d, flip %s)", g_dump_frames ? "dumping PPM" : "off",
       g_max_frames, g_flip_frames ? "on" : "off");
  if (cfg) {
    LOGI(TAG, "guest     : %dx%d, arena %u MB, trace_boot=%d trace_imports=%d",
         cfg->width, cfg->height, (unsigned)(cfg->arena_size >> 20),
         (int)cfg->trace_boot, (int)cfg->trace_imports);
  } else {
    LOGI(TAG, "guest     : no IosrtConfig supplied (CLI/env defaults)");
  }

  return true;
}

void plat_shutdown(void) {
  if (g_shutdown_done) return;
  g_shutdown_done = true;

  plat_audio_close();
  LOGI(TAG, "shutdown: %llu frames presented, %.3f s elapsed",
       (unsigned long long)g_frames, (double)plat_time_us() / 1e6);
  log_shutdown();
  if (g_runlog) {
    fflush(g_runlog);
    fclose(g_runlog);
    g_runlog = NULL;
  }
  fflush(stdout);
}

/* ------------------------------------------------------------------ */
/* Extra helpers for a host main() (platform.h is unchanged)           */
/*                                                                     */
/* Declare these in your main_*.c, e.g.                                */
/*   extern int plat_host_max_frames(void);                            */
/*   extern uint32_t plat_host_arena_mb(void);                         */
/* ------------------------------------------------------------------ */

const char *plat_host_app_dir(void) { return g_app_root; }
const char *plat_host_data_dir(void) { return g_data_root; }
int plat_host_max_frames(void) { return g_max_frames; }
int plat_host_dump_frames(void) { return g_dump_frames ? 1 : 0; }
uint32_t plat_host_arena_mb(void) {
  return g_opt.arena_mb > 0 ? (uint32_t)g_opt.arena_mb
                            : (GUEST_ARENA_DEFAULT / (1024u * 1024u));
}
int plat_host_guest_width(void) { return g_opt.width; }
int plat_host_guest_height(void) { return g_opt.height; }
