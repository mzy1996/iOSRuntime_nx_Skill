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
#include "iosrt/host.h"
#include <stdlib.h>
#include "iosrt/log.h"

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

static uint32_t movie_init(Cpu *c, uint32_t self, uint32_t s, uint32_t url, uint32_t a3) {
  (void)c; (void)s; (void)url; (void)a3;
  g_movie_player = self;
  LOGI(TAG, "MPMoviePlayerController init: cutscene playback is stubbed (skipped)");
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
    static int defer = -1;
    if (defer < 0) defer = getenv("ZI_DEFER_MOVIE") ? 1 : 0;
    LOGI(TAG, "MPMoviePlayerController play: completing (%s)",
         defer ? "deferred" : "immediately");
    if (defer) {
      host_defer_notification("MPMoviePlayerPlaybackDidFinishNotification");
      host_defer_notification("MPMoviePlayerContentPreloadDidFinishNotification");
    } else {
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
    {"playbackState", ret0},
    {"duration", ret0},
    {"currentPlaybackTime", ret0},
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
