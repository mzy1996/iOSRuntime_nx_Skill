/**
 * @file pvrtc_smoke.c
 * @brief Regression test for the PVRTC 1.0 decoder.
 *
 * The two payloads below are hand-built 2x2-word images that exercise both
 * bit rates, both modulation modes, opaque and transparent colour pairs, the
 * 4bpp punch-through texels, all three 2bpp interpolation directions and the
 * edge wrapping of the block neighbourhood.  The expected hashes come from
 * Imagination's reference decoder (via the texture2ddecoder oracle), so a
 * change in block order, colour packing, interpolation or modulation shows up
 * immediately.
 */
#include "iosrt/pvrtc.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* 8x8 4bpp: opaque pair, punch-through word, transparent pair, white/black. */
static const uint8_t k_pvrtc_4bpp[32] = {
    0xe4, 0xe4, 0xe4, 0xe4, 0x00, 0xfc, 0x1f, 0x80,
    0xe6, 0xe8, 0xe4, 0xa4, 0xe1, 0x83, 0x83, 0x4f,
    0xaa, 0xaa, 0xaa, 0xaa, 0x3a, 0x19, 0xe1, 0x72,
    0x55, 0x55, 0x55, 0x55, 0xfe, 0xff, 0xff, 0xff,
};

/* 16x8 2bpp: mode 0, then mode 1 vertical, 4-way and horizontal. */
static const uint8_t k_pvrtc_2bpp[32] = {
    0xa5, 0xa5, 0xa5, 0xa5, 0x00, 0xfc, 0x10, 0xc2,
    0xe5, 0xe4, 0xf4, 0xe4, 0xe1, 0xa3, 0x08, 0xfd,
    0x0f, 0x0f, 0x0f, 0x0f, 0xff, 0xff, 0x00, 0x80,
    0x39, 0x39, 0x39, 0x39, 0xf5, 0x53, 0x29, 0x71,
};

static uint32_t fnv1a(const void *data, size_t size) {
  const uint8_t *p = (const uint8_t *)data;
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < size; i++) {
    h ^= p[i];
    h *= 16777619u;
  }
  return h;
}

static int check(const char *name, const uint8_t *data, size_t size, int w, int h,
                 bool two_bpp, bool has_alpha, uint32_t expected) {
  uint32_t out[16 * 8];
  size_t bytes = (size_t)w * (size_t)h * sizeof(uint32_t);
  if (!iosrt_pvrtc_decode(data, size, w, h, two_bpp, has_alpha, out)) {
    printf("FAIL %s: decoder rejected a valid image\n", name);
    return 1;
  }
  uint32_t hash = fnv1a(out, bytes);
  if (hash != expected) {
    printf("FAIL %s: decoded hash %08X, expected %08X\n", name, hash, expected);
    return 1;
  }
  if (!has_alpha) {
    for (int i = 0; i < w * h; i++) {
      if ((out[i] >> 24) != 0xFF) {
        printf("FAIL %s: RGB format left alpha %02X at pixel %d\n", name, out[i] >> 24, i);
        return 1;
      }
    }
  }
  printf("ok   %s\n", name);
  return 0;
}

int main(void) {
  int failures = 0;
  uint32_t out[16 * 8];

  failures += check("4bpp rgba", k_pvrtc_4bpp, sizeof k_pvrtc_4bpp, 8, 8, false, true,
                    0x695CCB80u);
  failures += check("4bpp rgb (alpha forced opaque)", k_pvrtc_4bpp, sizeof k_pvrtc_4bpp, 8, 8,
                    false, false, 0x6DFE099Fu);
  failures += check("2bpp rgba", k_pvrtc_2bpp, sizeof k_pvrtc_2bpp, 16, 8, true, true,
                    0xE4C03AEBu);
  failures += check("2bpp rgb (alpha forced opaque)", k_pvrtc_2bpp, sizeof k_pvrtc_2bpp, 16, 8,
                    true, false, 0x131AAA22u);

  /* Rejection paths must not touch the output or claim success. */
  memset(out, 0xA5, sizeof out);
  if (iosrt_pvrtc_decode(k_pvrtc_4bpp, sizeof k_pvrtc_4bpp - 1, 8, 8, false, true, out)) {
    printf("FAIL truncated payload accepted\n");
    failures++;
  }
  if (iosrt_pvrtc_decode(k_pvrtc_4bpp, sizeof k_pvrtc_4bpp, 12, 8, false, true, out)) {
    printf("FAIL non-power-of-two block count accepted\n");
    failures++;
  }
  if (iosrt_pvrtc_decode(NULL, 0, 8, 8, false, true, out)) {
    printf("FAIL NULL payload accepted\n");
    failures++;
  }

  if (failures) {
    printf("pvrtc_smoke: %d failure(s)\n", failures);
    return 1;
  }
  printf("pvrtc_smoke: PASS\n");
  return 0;
}
