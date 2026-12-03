/**
 * @file nx_smoke.c
 * @brief Platform smoke test for the Nintendo Switch backend.
 *
 * Presents a moving gradient until Plus is pressed.  It links only
 * platform_nx.c + log.c, so the graphics/audio/input plumbing can be verified
 * on hardware (or in an emulator) before the runtime core exists.
 *
 * Deploy: copy build_nx/smoke.nro to sdmc:/switch/zombieinfection_nx/ and launch it from hbmenu.
 *         The log is written to sdmc:/switch/zombieinfection_nx/logs/log.txt at
 *         shutdown; L+R+Minus also exits.
 */
#include <stdio.h>
#include <stdlib.h>
#include <switch.h>

#include "iosrt/log.h"
#include "iosrt/platform.h"

#define SMOKE_W 320
#define SMOKE_H 480

static void fill_gradient(uint32_t *px, int w, int h, int frame) {
  int x, y;
  for (y = 0; y < h; ++y) {
    int g = (y * 255) / (h - 1);
    for (x = 0; x < w; ++x) {
      int r = (x * 255) / (w - 1);
      int b = (frame * 3) & 0xff;
      px[(size_t)y * (size_t)w + (size_t)x] =
          (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | 0xff000000u;
    }
  }
}

int main(int argc, char **argv) {
  uint32_t *fb;
  PlatInput input;
  int frame = 0;
  (void)argc;
  (void)argv;

  if (!plat_init(NULL)) {
    printf("smoke: plat_init failed\n");
    return 1;
  }

  fb = (uint32_t *)malloc((size_t)SMOKE_W * SMOKE_H * sizeof(uint32_t));
  if (!fb) {
    printf("smoke: out of memory for the framebuffer\n");
    plat_shutdown();
    return 1;
  }

  LOGI("smoke", "app root  = %s", plat_app_root());
  LOGI("smoke", "data root = %s", plat_data_root());

  for (;;) {
    fill_gradient(fb, SMOKE_W, SMOKE_H, frame);
    plat_present_rgba(fb, SMOKE_W, SMOKE_H);
    plat_poll_input(&input);
    if (input.pressed[PLAT_BTN_PLUS]) {
      LOGI("smoke", "Plus pressed, leaving smoke test after %d frames", frame);
      break;
    }
    ++frame;
  }

  printf("smoke: ok, %llu frames presented\n",
         (unsigned long long)plat_frame_count());
  plat_shutdown();
  free(fb);
  return 0;
}
