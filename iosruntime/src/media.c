/**
 * @file media.c
 * @brief MediaPlayer, AudioToolbox AudioSession, SystemConfiguration and the
 *        UIGraphics image helpers.
 *
 * This game uses MediaPlayer only for pre-rendered .m4v cutscenes. The Switch
 * homebrew environment has no H.264 decoder available to applications, so the
 * movie player is implemented as an automatically-finishing stub: cutscenes are
 * skipped, and the notification callbacks the game expects are delivered.
 * AudioSession calls are accepted (audio itself goes through OpenAL, see
 * openal.c). SystemConfiguration reports "no network" so the online layer stays
 * dormant.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "iosrt/host.h"
#include <stdlib.h>
#include "iosrt/log.h"
#include "iosrt/swgl_internal.h"

#define TAG "media"

/* ------------------------------------------------------- cutscene playback ----
 * The clips are pre-decoded on the PC (tools/extract_cutscenes.ps1) into raw
 * RGB565 frames, because neither the Switch nor this runtime carries an H.264
 * decoder.  Playback then is just "read frame N and blit it", which is what
 * makes the game's cutscene callback happy.
 */
#define CUT_W 240
#define CUT_H 160
#define CUT_FPS 15

static FILE *g_cut_file;
static int g_cut_frames;
static unsigned short *g_cut_frame;
static int g_cut_index = -1;
static char g_cut_path[512];

static int cut_open_for_inner(const char *movie_path);
int media_cutscene_open(const char *movie_path) { return cut_open_for_inner(movie_path); }

static int cut_open_for_inner(const char *movie_path) {
  char candidate[600];
  if (!movie_path || !*movie_path) return 0;
  snprintf(candidate, sizeof candidate, "%s", movie_path);
  char *dot = strrchr(candidate, '.');
  if (dot && !strchr(dot, '/') && !strchr(dot, '\\')) snprintf(dot, sizeof candidate - (size_t)(dot - candidate), ".rgb565");
  FILE *f = fopen(candidate, "rb");
  if (!f) {
    /* fall back to a dedicated directory holding the extracted clips */
    const char *dir = getenv("ZI_CUTSCENE_DIR");
    const char *base = strrchr(movie_path, '/');
    if (!base) base = strrchr(movie_path, '\\');
    base = base ? base + 1 : movie_path;
    if (!dir) return 0;
    snprintf(candidate, sizeof candidate, "%s/%s", dir, base);
    char *d2 = strrchr(candidate, '.');
    if (d2) snprintf(d2, sizeof candidate - (size_t)(d2 - candidate), ".rgb565");
    f = fopen(candidate, "rb");
  }
  if (!f) return 0;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  const long frame_bytes = CUT_W * CUT_H * 2;
  if (sz < frame_bytes) {
    fclose(f);
    return 0;
  }
  g_cut_frames = (int)(sz / frame_bytes);
  if (!g_cut_frame) g_cut_frame = (unsigned short *)malloc((size_t)frame_bytes);
  if (!g_cut_frame) {
    fclose(f);
    return 0;
  }
  g_cut_file = f;
  g_cut_index = -1;
  snprintf(g_cut_path, sizeof g_cut_path, "%s", candidate);
  LOGI(TAG, "cutscene ready: %s (%d frames)", candidate, g_cut_frames);
  return 1;
}

/* The guest passes an NSString we cannot always decode, so fall back to the
 * clips in the order the game plays them. */
void media_cutscene_open_default(void) {
  static const char *names[] = {"cinematic_02_lab", "cinematic_03_fin"};
  static int next;
  for (int tries = 0; tries < 2; tries++) {
    int i = next % 2;
    next++;
    char path[512];
    snprintf(path, sizeof path, "cinematic_%s_%s.m4v", "", "");
    (void)path;
    char clip[256];
    snprintf(clip, sizeof clip, "%s.m4v", names[i]);
    if (cut_open_for_inner(clip)) return;
  }
}

static void cut_close(void) {
  if (g_cut_file) fclose(g_cut_file);
  g_cut_file = NULL;
  g_cut_frames = 0;
  g_cut_index = -1;
}

/* Blit frame `g_cut_index` into the current software-GL target, scaled to fit
 * the width and centred vertically (the game's cutscene view is full screen). */
void media_overlay_tick(void) {
  {
    static int on = -1;
    static unsigned n;
    if (on < 0) on = getenv("ZI_TRACE_MOVIE") ? 1 : 0;
    if (on && (n++ % 20) == 0)
      LOGI(TAG, "overlay_tick #%u idx=%d w=%d h=%d", n, g_cut_index, swgl_width(), swgl_height());
  }
  if (!g_cut_file || g_cut_index < 0) return;
  {
    static int nob = -1;
    if (nob < 0) nob = getenv("ZI_NO_CUT_BLIT") ? 1 : 0;
    if (nob) return;
  }
  /* Blit into the default colour buffer (what the presenter shows), not the
   * current render target: during a cutscene the game leaves a small target
   * bound, which is why the frame used to appear as a narrow band. */
  /* Draw into whatever is actually being presented: the game renders into its
   * own FBO, so writing to the default buffer alone is invisible. */
  int tw = 0, th = 0;
  uint32_t *dstbuf = NULL;
  {
    SwglTarget *t = swgl_target();
    if (t && t->color && t->w > 0 && t->h > 0) {
      dstbuf = t->color;
      tw = t->w;
      th = t->h;
    } else {
      const uint32_t *src = swgl_color_buffer();
      tw = swgl_width();
      th = swgl_height();
      dstbuf = (uint32_t *)(uintptr_t)src;
    }
  }
  if (!dstbuf || tw <= 0 || th <= 0) return;
  {
    static int on = -1;
    static unsigned n;
    if (on < 0) on = getenv("ZI_TRACE_BLIT") ? 1 : 0;
    if (on && (n++ % 20) == 0) {
      SwglTarget *t = swgl_target();
      LOGI(TAG, "blit #%u dst=%p %dx%d target=%p %dx%d default=%p fbo=%u", n, (void *)dstbuf, tw,
           th, t ? (void *)t->color : NULL, t ? t->w : 0, t ? t->h : 0,
           (void *)(uintptr_t)swgl_color_buffer(), (unsigned)g_gl.cur_fbo);
    }
  }

  if (g_cut_index >= g_cut_frames) g_cut_index = g_cut_frames - 1;
  const long frame_bytes = CUT_W * CUT_H * 2;
  if (fseek(g_cut_file, (long)g_cut_index * frame_bytes, SEEK_SET) != 0) return;
  if (fread(g_cut_frame, 1, (size_t)frame_bytes, g_cut_file) != (size_t)frame_bytes) return;

  /* The presenter rotates the portrait drawable by 270 degrees at present time,
   * so the landscape clip has to be pre-rotated here to come out upright.  Draw
   * it rotated 90 degrees and let it fill the height. */
  int dw = th * CUT_H / CUT_W; /* width after rotation */
  int dh = th;
  if (dw > tw) {
    dw = tw;
    dh = tw * CUT_W / CUT_H;
  }
  int ox = (tw - dw) / 2, oy = (th - dh) / 2;
  for (int y = 0; y < th; y++) {
    uint32_t *row = dstbuf + (size_t)y * (size_t)tw;
    for (int x = 0; x < tw; x++) row[x] = 0xFF000000u;
  }
  for (int y = 0; y < dh; y++) {
    for (int x = 0; x < dw; x++) {
      /* rotated sampling: destination column maps to source row */
      int sx = y * CUT_W / dh;
      int sy = (dw - 1 - x) * CUT_H / dw;
      if (sx < 0) sx = 0;
      if (sx >= CUT_W) sx = CUT_W - 1;
      if (sy < 0) sy = 0;
      if (sy >= CUT_H) sy = CUT_H - 1;
      unsigned short v = g_cut_frame[(size_t)sy * CUT_W + sx];
      unsigned int r = (unsigned int)((v >> 11) & 0x1F) << 3;
      unsigned int gg = (unsigned int)((v >> 5) & 0x3F) << 2;
      unsigned int b = (unsigned int)(v & 0x1F) << 3;
      dstbuf[(size_t)(oy + y) * (size_t)tw + (size_t)(ox + x)] = 0xFF000000u | (r << 16) | (gg << 8) | b;
    }
  }
}




#include <string.h>

#define TAG "media"

extern GuestMem *g_guest_mem;
extern Cpu *g_cpu;

static uint32_t ret0(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  return 0;
}
static uint32_t ret1(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  return 1;
}

/* ------------------------------------------------------------------------- */
/* AudioSession (AudioToolbox)                                                */
/* ------------------------------------------------------------------------- */

static uint32_t audio_session_init(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  LOGI(TAG, "AudioSessionInitialize (accepted)");
  return 0;
}

/* ------------------------------------------------------------------------- */
/* SystemConfiguration: offline                                               */
/* ------------------------------------------------------------------------- */

static uint32_t reachability_create(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  static uint32_t fake;
  return (uint32_t)(uintptr_t)&fake;
}
static uint32_t reachability_flags(Cpu *c, uint32_t ref, uint32_t flags_ptr, uint32_t a2, uint32_t a3) {
  (void)c; (void)ref; (void)a2; (void)a3;
  if (flags_ptr && gmem_valid(g_guest_mem, flags_ptr, 4)) *(uint32_t *)g2h(g_guest_mem, flags_ptr) = 0;
  return 0; /* kSCNetworkReachabilityFlagsConnectionRequired */
}

/* ------------------------------------------------------------------------- */
/* MediaPlayer (cutscenes are skipped)                                        */
/* ------------------------------------------------------------------------- */

static gaddr g_movie_player;

/* ------------------------------------------------------------------ movie clock
 * The cutscene callback (see ZI_DEFER_MOVIE) needs a plausible playback state to
 * run against, so the player reports a clock driven by the clip's real duration
 * parsed out of the .m4v container instead of finishing instantly.
 */
static double g_movie_duration;   /* seconds, 0 when unknown */
static double g_movie_started;    /* host_now_seconds() at -play */
static int g_movie_playing;
static int g_movie_finished_sent;

extern double host_now_seconds(void);

/* Minimal MP4 scan: find moov -> mvhd and read timescale + duration. */
static double m4v_duration_seconds(const char *path) {
  FILE *f = NULL;
  long size = 0;
  unsigned char *buf = NULL;
  double out = 0.0;
  if (!path || !*path) return 0.0;
  f = fopen(path, "rb");
  if (!f) return 0.0;
  fseek(f, 0, SEEK_END);
  size = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (size < 0x40 || size > (64 << 20)) {
    fclose(f);
    return 0.0;
  }
  buf = (unsigned char *)malloc((size_t)size);
  if (!buf) {
    fclose(f);
    return 0.0;
  }
  if (fread(buf, 1, (size_t)size, f) != (size_t)size) {
    free(buf);
    fclose(f);
    return 0.0;
  }
  fclose(f);
  for (long i = 0; i + 8 < size; i++) {
    if (memcmp(buf + i, "mvhd", 4) != 0) continue;
    long p = i + 4;
    if (p + 20 > size) break;
    unsigned int version = buf[p];
    if (version == 0) {
      unsigned int ts = (buf[p + 13] << 24) | (buf[p + 14] << 16) | (buf[p + 15] << 8) |
                        buf[p + 16];
      unsigned int du = (buf[p + 17] << 24) | (buf[p + 18] << 16) | (buf[p + 19] << 8) |
                        buf[p + 20];
      if (ts) out = (double)du / (double)ts;
    } else {
      if (p + 32 > size) break;
      unsigned int ts = (buf[p + 21] << 24) | (buf[p + 22] << 16) | (buf[p + 23] << 8) |
                        buf[p + 24];
      unsigned long long hi = ((unsigned long long)buf[p + 25] << 24) | (buf[p + 26] << 16) |
                              (buf[p + 27] << 8) | buf[p + 28];
      (void)hi;
      if (ts) out = 0.0; /* 64-bit durations are rare here; fall back to "unknown" */
    }
    break;
  }
  free(buf);
  return out;
}

/* Called from the run loop: finish the "playback" once the clock has run out. */
/* Frame playback: the .rgb565 clip, when loaded, drives the clock. */
static int g_cut_active;

void media_tick(void) {
  extern void host_post_notification(const char *name);
  {
    /* breadcrumb: the run dies without any handler firing, so log the tick path
     * to see how far it gets. */
    static int on = -1;
    static unsigned n;
    if (on < 0) on = getenv("ZI_TRACE_MOVIE") ? 1 : 0;
    if (on && (n++ % 20) == 0)
      LOGI(TAG, "media_tick #%u playing=%d idx=%d", n, g_movie_playing, g_cut_index);
  }
  if (!g_movie_playing || g_movie_finished_sent) return;
  double dur = g_movie_duration > 0.0 ? g_movie_duration : 0.5;
  if (g_cut_file && g_cut_frames > 0) {
    double t = host_now_seconds() - g_movie_started;
    int idx = (int)(t * (double)CUT_FPS);
    if (idx < 0) idx = 0;
    if (idx >= g_cut_frames) {
      g_movie_playing = 0;
      g_movie_finished_sent = 1;
      g_cut_active = 0;
      cut_close();
      LOGI(TAG, "cutscene finished (frames exhausted)");
      host_post_notification("MPMoviePlayerPlaybackDidFinishNotification");
      return;
    }
    if (idx != g_cut_index) {
      g_cut_index = idx;
      g_cut_active = 1;
      /* The game stops calling -presentRenderbuffer: while the movie plays (the
       * OS draws it on a real device), so the port presents the clip itself. */
      {
        /* Presenting from here re-enters the GL state while the guest is still
         * inside a timer callback, which crashes the run a few seconds in.  Make
         * it opt-in until the present is moved to a safe point. */
        /* Safe now that the use-after-free is fixed; ZI_MOVIE_PRESENT=0 disables. */
        const char *pv = getenv("ZI_MOVIE_PRESENT");
        int on = !(pv && pv[0] == '0' && pv[1] == 0);
        if (on) swgl_present();
      }
    }
    return;
  }
  if (host_now_seconds() - g_movie_started < dur) return;
  g_movie_playing = 0;
  g_movie_finished_sent = 1;
  LOGI(TAG, "cutscene finished after %.2f s", dur);
  host_post_notification("MPMoviePlayerPlaybackDidFinishNotification");
}

static uint32_t movie_playback_clock(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  double t = host_now_seconds() - g_movie_started;
  if (t < 0.0) t = 0.0;
  union { float f; uint32_t u; } v;
  v.f = (float)t;
  return v.u;
}

static uint32_t movie_duration_value(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  union { float f; uint32_t u; } v;
  v.f = (float)(g_movie_duration > 0.0 ? g_movie_duration : 0.0);
  return v.u;
}

static uint32_t movie_playback_state(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return g_movie_playing ? 1u : 0u;
}

static uint32_t movie_init(Cpu *c, uint32_t self, uint32_t s, uint32_t url, uint32_t a3) {
  (void)c; (void)s; (void)url; (void)a3;
  g_movie_player = self;
  g_movie_duration = 0.0;
  {
    /* The URL is an NSString of the form file:///...; decode it and measure the
     * clip so the playback clock has a real length. */
    char urlbuf[512];
    const char *path = url ? host_cstr(url, urlbuf, sizeof urlbuf) : NULL;
    if (path && *path) {
      if (!strncmp(path, "file://", 7)) path += 7;
      g_movie_duration = m4v_duration_seconds(path);
      LOGI(TAG, "MPMoviePlayerController init: '%s' duration=%.2fs", path, g_movie_duration);

    }
  }
  return self;
}
static uint32_t movie_alloc(Cpu *c, uint32_t cls, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return objc_new_object(cls, 0);
}

static uint32_t movie_play(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  /* Movies are cosmetic: report the end of playback immediately so the game's
   * cutscene code continues to the next screen. */
  g_movie_player = self;
  extern void host_post_notification(const char *name);
extern void host_defer_notification(const char *name);
  /* ZI_DEFER_MOVIE=1 queues the notification for the next run-loop turn instead
   * of delivering it from inside -play.  Deferring makes the game's observer run
   * in a context where the port still crashes, so immediate delivery stays the
   * default until that callback path is fixed. */
  {
    /* ZI_MOVIE_CLOCK=1 reports a real playback clock (duration from the file) and
     * posts the finish notification from the run loop when it elapses, which is
     * what the game's cutscene callback expects.  Off by default: the callback
     * path still needs work. */
    static int clockmode = -1;
    if (clockmode < 0) clockmode = getenv("ZI_MOVIE_CLOCK") ? 1 : 0;
    {
      /* initWithContentURL: is never called by this build, so the clip is
       * chosen here from the ordered list. */
      static int vid = -1;
      if (vid < 0) vid = getenv("ZI_MOVIE_VIDEO") ? 1 : 0;
      if (vid && !g_cut_file) {
        extern void media_cutscene_open_default(void);
        media_cutscene_open_default();
      }
    }
    if (g_cut_file && g_cut_frames > 0) {
      g_movie_started = host_now_seconds();
      g_movie_playing = 1;
      g_movie_finished_sent = 0;
      g_cut_index = 0;
      g_cut_active = 1;
      LOGI(TAG, "MPMoviePlayerController play: playing %d decoded frames", g_cut_frames);
      host_post_notification("MPMoviePlayerContentPreloadDidFinishNotification");
      return 0;
    }
    if (clockmode && g_movie_duration <= 0.0) g_movie_duration = 33.7; /* measured clip */
    if (clockmode && g_movie_duration > 0.0) {
      g_movie_started = host_now_seconds();
      g_movie_playing = 1;
      g_movie_finished_sent = 0;
      LOGI(TAG, "MPMoviePlayerController play: clock %.2f s", g_movie_duration);
      host_post_notification("MPMoviePlayerContentPreloadDidFinishNotification");
    } else {
      LOGI(TAG, "MPMoviePlayerController play: completing immediately (movie skipped)");
      host_post_notification("MPMoviePlayerPlaybackDidFinishNotification");
      host_post_notification("MPMoviePlayerContentPreloadDidFinishNotification");
    }
  }
  return 0;
}
static uint32_t movie_noop(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 0;
}
static uint32_t movie_view(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 0;
}

static const ObjcMethod m_movie_player[] = {
    {"initWithContentURL:", movie_init},
    {"play", movie_play},
    {"stop", movie_noop},
    {"pause", movie_noop},
    {"setFullscreen:animated:", movie_noop},
    {"setControlStyle:", movie_noop},
    {"setScalingMode:", movie_noop},
    {"setUseApplicationAudioSession:", movie_noop},
    {"setMovieControlMode:", movie_noop},
    {"playbackState", movie_playback_state},
    {"duration", movie_duration_value},
    {"currentPlaybackTime", movie_playback_clock},
    {"setCurrentPlaybackTime:", movie_noop},
    {"view", movie_view},
    {"setContentURL:", movie_noop},
    {"isPreparedToPlay", ret1},
};
static const ObjcMethod m_movie_player_class[] = {{"alloc", movie_alloc}};

static const ObjcMethod m_movie_viewcontroller[] = {
    {"initWithContentURL:", movie_init},
    {"initWithMoviePlayerController:", movie_init},
    {"moviePlayer", movie_view},
    {"view", movie_view},
};
static const ObjcMethod m_movie_viewcontroller_class[] = {{"alloc", movie_alloc}};

static const ObjcMethod m_music_player[] = {
    {"play", movie_noop}, {"pause", movie_noop}, {"stop", movie_noop},
    {"setQueueWithQuery:", movie_noop}, {"setQueueWithItemCollection:", movie_noop},
    {"nowPlayingItem", ret0},
    {"playbackState", ret0},
    {"volume", ret0},
    {"shuffleMode", ret0},
    {"repeatMode", ret0},
    {"beginGeneratingPlaybackNotifications", movie_noop},
    {"endGeneratingPlaybackNotifications", movie_noop},
    {"setVolume:", movie_noop},
    {"setShuffleMode:", movie_noop},
    {"setRepeatMode:", movie_noop},
};
/* +[MPMusicPlayerController iPodMusicPlayer] is the iOS 3.x accessor the game
 * uses; returning nil used to stall the launch sequence. */
static uint32_t music_shared(Cpu *c, uint32_t cls, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)sel; (void)a2; (void)a3;
  /* The iPad build is happier with nil here (it never touches the object), and
   * handing it a real one makes it take a path that crashes the port, so the
   * accessor only produces an object when explicitly requested - the iPhone
   * build needs that. */
  static int mode = -1;
  if (mode < 0) mode = getenv("ZI_IPOD_MUSIC") ? 1 : 0;
  if (!mode) return 0;
  static gaddr obj;
  if (!obj) {
    gaddr k = objc_class_named("MPMusicPlayerController");
    obj = objc_new_object(k ? k : cls, 0x20);
  }
  return obj;
}

static const ObjcMethod m_music_player_class[] = {
    {"iPodMusicPlayer", music_shared},{"applicationMusicPlayer", ret0}};

static const ObjcMethod m_media_query[] = {{"items", ret0}, {"collections", ret0}};
static const ObjcMethod m_media_query_class[] = {
    {"albumsQuery", ret0}, {"artistsQuery", ret0}, {"songsQuery", ret0}, {"playlistsQuery", ret0},
};
static const ObjcMethod m_media_predicate_class[] = {{"predicateWithProperty:value:", ret0}};
static const ObjcMethod m_media_collection_class[] = {{"collectionWithItems:", ret0}};

/* ------------------------------------------------------------------------- */
/* UIGraphics image helpers                                                   */
/* ------------------------------------------------------------------------- */

static gaddr g_graphics_ctx;

static uint32_t ui_graphics_begin(Cpu *c, uint32_t w, uint32_t h, uint32_t a2, uint32_t a3) {
  (void)c; (void)w; (void)h; (void)a2; (void)a3;
  g_graphics_ctx = 0;
  return 0;
}
static uint32_t ui_graphics_current(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  return g_graphics_ctx;
}
static uint32_t ui_graphics_end(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  g_graphics_ctx = 0;
  return 0;
}
static uint32_t ui_graphics_image(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  return 0;
}
static uint32_t ui_image_repr(Cpu *c, uint32_t img, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)img; (void)a1; (void)a2; (void)a3;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Registration                                                               */
/* ------------------------------------------------------------------------- */

void iosrt_register_media(void) {
  hle_register("AudioSessionInitialize", audio_session_init);
  hle_register("AudioSessionSetActive", ret0);
  hle_register("AudioSessionSetProperty", ret0);
  hle_register("AudioSessionAddPropertyListener", ret0);

  hle_register("SCNetworkReachabilityCreateWithAddress", reachability_create);
  hle_register("SCNetworkReachabilityCreateWithName", reachability_create);
  hle_register("SCNetworkReachabilityGetFlags", reachability_flags);
  hle_register("SCNetworkReachabilityScheduleWithRunLoop", ret0);
  hle_register("SCNetworkReachabilitySetCallback", ret0);
  hle_register("SCNetworkReachabilityUnscheduleFromRunLoop", ret0);

  hle_register("UIGraphicsBeginImageContext", ui_graphics_begin);
  hle_register("UIGraphicsEndImageContext", ui_graphics_end);
  hle_register("UIGraphicsGetCurrentContext", ui_graphics_current);
  hle_register("UIGraphicsGetImageFromCurrentImageContext", ui_graphics_image);
  hle_register("UIImagePNGRepresentation", ui_image_repr);
  hle_register("UIImageJPEGRepresentation", ui_image_repr);

  /* Notification / property names are plain string constants. */
  static const char *names[] = {
      "MPMediaItemPropertyAlbumTitle", "MPMediaItemPropertyArtist", "MPMediaItemPropertyTitle",
      "MPMediaPlaybackIsPreparedToPlayDidChangeNotification",
      "MPMediaPlaylistPropertyName",
      "MPMoviePlayerContentPreloadDidFinishNotification",
      "MPMoviePlayerPlaybackDidFinishNotification",
      "MPMusicPlayerControllerNowPlayingItemDidChangeNotification",
      "MPMusicPlayerControllerPlaybackStateDidChangeNotification",
      "UITextFieldTextDidChangeNotification",
  };
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    gaddr v = host_nsstring(names[i]);
    hle_register_data(names[i], v);
    if (getenv("ZI_TRACE_NOTIFY")) LOGI(TAG, "data %s -> %08x", names[i], v);
  }

  objc_register_class("MPMoviePlayerController", "NSObject", 0x20, m_movie_player,
                      (int)(sizeof(m_movie_player) / sizeof(m_movie_player[0])));
  objc_register_class_methods("MPMoviePlayerController", m_movie_player_class, 1);
  objc_register_class("MPMoviePlayerViewController", "NSObject", 0x20, m_movie_viewcontroller,
                      (int)(sizeof(m_movie_viewcontroller) / sizeof(m_movie_viewcontroller[0])));
  objc_register_class_methods("MPMoviePlayerViewController", m_movie_viewcontroller_class, 1);
  objc_register_class("MPMusicPlayerController", "NSObject", 0x20, m_music_player,
                      (int)(sizeof(m_music_player) / sizeof(m_music_player[0])));
  objc_register_class_methods("MPMusicPlayerController", m_music_player_class, 1);
  objc_register_class("MPMediaQuery", "NSObject", 0x10, m_media_query,
                      (int)(sizeof(m_media_query) / sizeof(m_media_query[0])));
  objc_register_class_methods("MPMediaQuery", m_media_query_class, 4);
  objc_register_class("MPMediaPropertyPredicate", "NSObject", 0x10, NULL, 0);
  objc_register_class_methods("MPMediaPropertyPredicate", m_media_predicate_class, 1);
  objc_register_class("MPMediaItemCollection", "NSObject", 0x10, NULL, 0);
  objc_register_class_methods("MPMediaItemCollection", m_media_collection_class, 1);
  LOGI(TAG, "MediaPlayer/AudioSession/SystemConfiguration registered");
}
