/**
 * @file platform.h
 * @brief Platform abstraction (Nintendo Switch / host PC).
 *
 * Only the pieces the runtime cannot get from the C library live here:
 * startup, path translation, presentation, audio output, input and time.
 * File I/O is done with plain stdio on paths returned by plat_path().
 */
#ifndef IOSRT_PLATFORM_H
#define IOSRT_PLATFORM_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "iosrt/iosrt.h"

/** Display refresh / presentation surface description. */
typedef struct PlatVideo {
  int width, height;      /**< Native presentation size. */
  int game_width, game_height; /**< Guest framebuffer (portrait/landscape). */
} PlatVideo;

typedef struct PlatInput {
  /* Buttons, 1 = pressed. Indices match the enum below. */
  enum {
    PLAT_BTN_A, PLAT_BTN_B, PLAT_BTN_X, PLAT_BTN_Y,
    PLAT_BTN_L, PLAT_BTN_R, PLAT_BTN_ZL, PLAT_BTN_ZR,
    PLAT_BTN_PLUS, PLAT_BTN_MINUS,
    PLAT_BTN_UP, PLAT_BTN_DOWN, PLAT_BTN_LEFT, PLAT_BTN_RIGHT,
    PLAT_BTN_LSTICK, PLAT_BTN_RSTICK,
    PLAT_BTN_HOME, PLAT_BTN_CAPTURE,
    PLAT_BTN_COUNT
  } buttons;
  uint8_t down[PLAT_BTN_COUNT];   /**< Currently held. */
  uint8_t pressed[PLAT_BTN_COUNT];/**< Pressed this poll (edge). */
  uint8_t released[PLAT_BTN_COUNT];/**< Released this poll (edge). */
  int16_t lx, ly, rx, ry;         /**< Sticks, -32768..32767. */
  /* Front touch (Switch touchscreen), -1 when not touching. */
  int touch_active;
  int touch_x, touch_y;
} PlatInput;

/** Initialise the platform. Returns false on fatal setup error. */
bool plat_init(const IosrtConfig *cfg);
void plat_shutdown(void);

/** Console/log output used by log.c. */
void plat_write_console(const char *text, size_t len);

/** Translate a guest-visible path to a host path. `out` must hold 1024 bytes.
 *  Handles bundle-relative paths ("ZombieInfection.app/..", "/var/mobile/..."),
 *  Documents/ (redirected to the writable data dir) and plain relative paths. */
const char *plat_path(const char *guest_path, char *out, size_t out_size);

/** Root directory containing the extracted .app (trailing slash). */
const char *plat_app_root(void);
/** Writable directory for saves/logs (trailing slash). */
const char *plat_data_root(void);

/** Monotonic time in microseconds. */
uint64_t plat_time_us(void);
void plat_sleep_ms(int ms);

/** Presentation: upload a w*h RGBA8888 image (guest framebuffer) and flip.
 *  The platform scales/rotates it to the display. Blocks until vblank. */
void plat_present_rgba(const uint32_t *pixels, int w, int h);
/** Number of frames presented so far. */
uint64_t plat_frame_count(void);

/** Audio: open a PCM16 stereo stream at `rate` Hz. Returns false if unavailable. */
bool plat_audio_open(int rate);
void plat_audio_close(void);
/** Queue `frame_count` stereo frames (PCM16 interleaved). Returns frames accepted. */
int plat_audio_write(const int16_t *frames, int frame_count);
/** Free space in the audio queue, in frames. */
int plat_audio_free(void);

/** Poll input devices (called once per frame from the run loop). */
void plat_poll_input(PlatInput *in);

/** True on the Nintendo Switch build. */
bool plat_is_switch(void);

#endif /* IOSRT_PLATFORM_H */
