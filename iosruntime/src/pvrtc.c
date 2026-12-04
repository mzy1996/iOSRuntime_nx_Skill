/**
 * @file pvrtc.c
 * @brief PVRTC 1.0 decompression (port of Imagination's reference decoder).
 *
 * A PVRTC image is a grid of 64-bit words stored in Morton ("twiddled") order:
 *
 *   word[0]  modulation bits, 32 bits
 *   word[1]  colour data, 32 bits:
 *              bit  0     usePunchthroughAlpha (modulation mode)
 *              bits 1..14  colour A (5:5:4 when opaque, 4:4:3 + 3a otherwise)
 *              bit  15     colour A opaque flag
 *              bits 16..30 colour B (5:5:5 / 4:4:4 + 3a)
 *              bit  31     colour B opaque flag
 *
 * Pixel colours are a bilinear blend of the four words whose centres surround
 * the pixel, and the modulation value selects between colours A and B.  The
 * twiddling, the half-block colour offset and the per-word modulation modes
 * are what the hardware implements; getting any of them wrong turns the image
 * into noise rather than a slightly wrong texture.
 */
#include "iosrt/pvrtc.h"

#include <string.h>

#define PVRTC_BLOCK_BYTES 8
#define PVRTC_BLOCK_H 4

/* Modulation weights indexed by the 2-bit code.  Mode 0 is the standard
 * four-level ramp, mode 1 the punch-through variant: 4/8 is the halfway
 * colour and code 2 marks the texel as fully transparent. */
static const int k_pvrtc_weights_mode0[4] = {0, 3, 5, 8};
static const int k_pvrtc_weights_mode1[4] = {0, 4, 4, 8};

typedef struct PvrtcBlock {
  uint32_t mod;  /**< modulation bits */
  int mode;      /**< word[1] bit 0: punch-through modulation mode */
  int a[4];      /**< colour A, r/g/b on the 0..31 scale (a on 0..15) */
  int b[4];      /**< colour B */
} PvrtcBlock;

static void pvrtc_unpack_colors(uint32_t w1, PvrtcBlock *blk) {
  uint32_t rb[2];
  rb[0] = w1 & 0xFFFEu; /* drop the punch-through bit */
  rb[1] = w1 >> 16;
  for (int i = 0; i < 2; i++) {
    int *c = (i == 0) ? blk->a : blk->b;
    if (rb[i] & 0x8000u) {
      /* Opaque colour: 5:5:5, except colour A whose blue is 4 bits. */
      c[0] = (int)((rb[i] >> 10) & 0x1Fu);
      c[1] = (int)((rb[i] >> 5) & 0x1Fu);
      c[2] = (int)(rb[i] & 0x1Fu);
      if (i == 0) c[2] |= c[2] >> 4;
      c[3] = 15;
    } else {
      /* Transparent colour: 3 bits of alpha plus 4:4:4 (A: 4:4:3), stored
       * already scaled to the component ranges used by the interpolator. */
      c[0] = (int)((rb[i] >> 7) & 0x1Eu);
      c[1] = (int)((rb[i] >> 3) & 0x1Eu);
      c[0] |= c[0] >> 4;
      c[1] |= c[1] >> 4;
      c[2] = (int)((rb[i] & 0xFu) << 1);
      c[2] |= c[2] >> (i == 0 ? 3 : 4);
      c[3] = (int)((rb[i] >> 11) & 0xEu);
    }
  }
  blk->mode = (int)(w1 & 1u);
}

/**
 * Bilinear blend of the four word colours around a pixel.
 *
 * `u`/`v` are the reference decoder's fixed-point offsets relative to the
 * word centre (0..7 for 2bpp, 0..3 for 4bpp), so the caller picks the word
 * pair the pixel falls between and passes the offsets already biased.
 */
static void pvrtc_interp(const int p[4], const int q[4], const int r[4],
                         const int s[4], bool two_bpp, int u, int v, int out[4]) {
  const int uscale = two_bpp ? 8 : 4;
  for (int k = 0; k < 4; k++) {
    int t1 = p[k] * uscale + u * (q[k] - p[k]);
    int t2 = r[k] * uscale + u * (s[k] - r[k]);
    int val = t1 * 4 + v * (t2 - t1);
    if (two_bpp) {
      val = (k == 3) ? (val >> 1) : (val >> 2);
    } else if (k != 3) {
      val >>= 1;
    }
    /* RGB ends up at component * 8 and alpha at component * 16 (the reference
     * decoder only shifts the colour channels); adding the top bits back
     * expands the 5-bit component to 0..255. */
    val += val >> (k == 3 ? 4 : 5);
    out[k] = val;
  }
}

/* ---------------------------------------------------------------- 4bpp mode */
static int pvrtc_mod_4bpp(uint32_t bits, int mode, int lx, int ly, bool *punch) {
  int code = (int)((bits >> (2 * (ly * 4 + lx))) & 3u);
  if (!mode) return k_pvrtc_weights_mode0[code];
  *punch = (code == 2);
  return k_pvrtc_weights_mode1[code];
}

/* ---------------------------------------------------------------- 2bpp mode */
/*
 * 2bpp mode 1 stores only 16 2-bit codes, one for every texel with even
 * (x ^ y); the odd texels are reconstructed by interpolating their neighbours.
 * Two modulation bits select the direction (vertical, horizontal or 4-way),
 * and the two "corner" texels are rounded to a hard 0/8 so the block edges
 * stay sharp.  At a block edge the neighbours live in the adjacent word, so
 * values are resolved against the 3x3 word neighbourhood loaded above.
 */
static int pvrtc_texel_2bpp(const PvrtcBlock nb[3][3], int lx, int ly) {
  int rx = 1, ry = 1;
  if (lx < 0) {
    lx += 8;
    rx = 0;
  } else if (lx >= 8) {
    lx -= 8;
    rx = 2;
  }
  if (ly < 0) {
    ly += PVRTC_BLOCK_H;
    ry = 0;
  } else if (ly >= PVRTC_BLOCK_H) {
    ly -= PVRTC_BLOCK_H;
    ry = 2;
  }
  const PvrtcBlock *b = &nb[ry][rx];
  int v;
  if (!b->mode) {
    /* Mode 0: one bit per texel, values 0/8. */
    v = ((b->mod >> (ly * 8 + lx)) & 1u) ? 8 : 0;
  } else {
    v = k_pvrtc_weights_mode0[(b->mod >> (2 * (ly * 4 + (lx >> 1)))) & 3u];
    if ((lx == 0 && ly == 0) || (lx == 4 && ly == 2 && (b->mod & 1u)))
      v = (v + 3) & 8;
  }
  return v;
}

static int pvrtc_mod_2bpp(const PvrtcBlock nb[3][3], int lx, int ly) {
  const PvrtcBlock *own = &nb[1][1];
  if (!own->mode) return ((own->mod >> (ly * 8 + lx)) & 1u) ? 8 : 0;
  if (((lx ^ ly) & 1) == 0) return pvrtc_texel_2bpp(nb, lx, ly);
  int up = pvrtc_texel_2bpp(nb, lx, ly - 1);
  int down = pvrtc_texel_2bpp(nb, lx, ly + 1);
  int left = pvrtc_texel_2bpp(nb, lx - 1, ly);
  int right = pvrtc_texel_2bpp(nb, lx + 1, ly);
  if (own->mod & 1u) {
    /* Vertical when modulation bit 20 is set, horizontal otherwise. */
    if (own->mod & 0x100000u) return (up + down + 1) / 2;
    return (left + right + 1) / 2;
  }
  return (up + down + left + right + 2) / 4;
}

/* ------------------------------------------------------------------ helpers */
static uint32_t pvrtc_twiddle(int block_h, int block_w, int by, int bx) {
  /* Morton order over the smaller block dimension, then the remaining bits of
   * the larger one.  This is the order the words appear in the payload. */
  const int min_dim = block_h < block_w ? block_h : block_w;
  const int max_value = block_h < block_w ? bx : by;
  uint32_t twiddled = 0, src = 1, dst = 1;
  int shift = 0;
  while (src < (uint32_t)min_dim) {
    if ((uint32_t)by & src) twiddled |= dst;
    if ((uint32_t)bx & src) twiddled |= dst << 1;
    src <<= 1;
    dst <<= 2;
    shift++;
  }
  twiddled |= (uint32_t)(max_value >> shift) << (2 * shift);
  return twiddled;
}

static uint32_t pvrtc_pack(int r, int g, int b, int a) {
  if (r < 0) r = 0; else if (r > 255) r = 255;
  if (g < 0) g = 0; else if (g > 255) g = 255;
  if (b < 0) b = 0; else if (b > 255) b = 255;
  if (a < 0) a = 0; else if (a > 255) a = 255;
  return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

/* ------------------------------------------------------------------- decode */
bool iosrt_pvrtc_decode(const uint8_t *data, size_t size, int width, int height,
                        bool two_bpp, bool has_alpha, uint32_t *out) {
  if (!data || !out || width <= 0 || height <= 0) return false;
  const int bw = two_bpp ? 8 : 4;
  if (width % bw || height % PVRTC_BLOCK_H) return false;
  const int blocks_x = width / bw;
  const int blocks_y = height / PVRTC_BLOCK_H;
  /* PVRTC block counts are powers of two, which is what the twiddling and the
   * edge wrapping below rely on. */
  if (blocks_x < 2 || blocks_y < 2) return false;
  if ((blocks_x & (blocks_x - 1)) || (blocks_y & (blocks_y - 1))) return false;
  if (size / PVRTC_BLOCK_BYTES < (size_t)blocks_x * (size_t)blocks_y) return false;

  PvrtcBlock nb[3][3];
  for (int by = 0; by < blocks_y; by++) {
    for (int bx = 0; bx < blocks_x; bx++) {
      /* Load the 3x3 word neighbourhood: bilinear colour interpolation uses
       * the 2x2 grid around the nearest word corner, which moves with the
       * pixel's quadrant inside the block. */
      for (int ry = 0; ry < 3; ry++) {
        for (int rx = 0; rx < 3; rx++) {
          int wx = (bx - 1 + rx + blocks_x) % blocks_x;
          int wy = (by - 1 + ry + blocks_y) % blocks_y;
          uint32_t idx = pvrtc_twiddle(blocks_y, blocks_x, wy, wx);
          const uint8_t *p = data + (size_t)idx * PVRTC_BLOCK_BYTES;
          uint32_t w1;
          memcpy(&nb[ry][rx].mod, p, 4);
          memcpy(&w1, p + 4, 4);
          pvrtc_unpack_colors(w1, &nb[ry][rx]);
        }
      }

      uint32_t *dst = out + (size_t)(by * PVRTC_BLOCK_H) * (size_t)width +
                      (size_t)bx * (size_t)bw;
      for (int ly = 0; ly < PVRTC_BLOCK_H; ly++) {
        /* The word pair the pixel sits between depends on the half of the
         * block: the top half blends with the word above, the bottom half with
         * the word below. */
        const int qy = ly >= PVRTC_BLOCK_H / 2;
        const int v = ((ly & 3) | (((~ly) & 2) << 1)) - 2;
        for (int lx = 0; lx < bw; lx++) {
          const int qx = lx >= bw / 2;
          const int u = two_bpp ? (((lx & 7) | (((~lx) & 4) << 1)) - 4)
                                : (((lx & 3) | (((~lx) & 2) << 1)) - 2);
          const PvrtcBlock *p = &nb[qy][qx];
          const PvrtcBlock *q = &nb[qy][qx + 1];
          const PvrtcBlock *r = &nb[qy + 1][qx];
          const PvrtcBlock *s = &nb[qy + 1][qx + 1];

          int ca[4], cb[4];
          pvrtc_interp(p->a, q->a, r->a, s->a, two_bpp, u, v, ca);
          pvrtc_interp(p->b, q->b, r->b, s->b, two_bpp, u, v, cb);

          bool punch = false;
          int mod = two_bpp ? pvrtc_mod_2bpp(nb, lx, ly)
                            : pvrtc_mod_4bpp(nb[1][1].mod, nb[1][1].mode, lx, ly,
                                             &punch);

          int rgba[4];
          for (int k = 0; k < 4; k++) rgba[k] = (ca[k] * 8 + mod * (cb[k] - ca[k])) >> 3;
          if (punch) rgba[3] = 0;
          if (!has_alpha) rgba[3] = 255;
          dst[(size_t)ly * (size_t)width + (size_t)lx] =
              pvrtc_pack(rgba[0], rgba[1], rgba[2], rgba[3]);
        }
      }
    }
  }
  return true;
}
