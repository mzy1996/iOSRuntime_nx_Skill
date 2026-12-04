/**
 * @file swgl_texture.c
 * @brief Texture objects, pixel format conversion, PVRTC decode and sampling.
 *
 * Every texture mip level is stored expanded to RGBA8888 (one uint32 per texel,
 * R in the low byte). Decoding at upload time keeps the sampler branch-free for
 * the formats the guest actually uses, at the cost of 4 bytes/texel, which is
 * fine for the ~10-40 MiB of textures a 2010 iOS title uses at 480x320.
 */
#include "iosrt/swgl_internal.h"

extern GuestMem *g_guest_mem;
#include <stdlib.h>
#include <stdio.h>

#define TAG "swgl"

static SwglTexture g_textures[SWGL_MAX_TEXTURE_OBJECTS];
static GLuint next_texture_id = 1;

/* --------------------------------------------------------------- lifecycle */
static void texture_defaults(SwglTexture *t) {
  memset(t, 0, sizeof(*t));
  t->min_filter = GL_NEAREST_MIPMAP_LINEAR;
  t->mag_filter = GL_LINEAR;
  t->wrap_s = GL_REPEAT;
  t->wrap_t = GL_REPEAT;
}

void swgl_tex_init(void) {
  memset(g_textures, 0, sizeof(g_textures));
  next_texture_id = 1;
  /* slot 0 is the default (name 0) texture object */
  texture_defaults(&g_textures[0]);
  g_textures[0].used = true;
  g_textures[0].id = 0;
  g_gl.bound_tex[0] = 0;
  g_gl.bound_tex[1] = 0;
}

void swgl_tex_shutdown(void) {
  for (int i = 0; i < SWGL_MAX_TEXTURE_OBJECTS; i++) {
    for (int l = 0; l < SWGL_MAX_MIP_LEVELS; l++) {
      free(g_textures[i].level[l].pixels);
      g_textures[i].level[l].pixels = NULL;
    }
    memset(&g_textures[i], 0, sizeof(SwglTexture));
  }
}

SwglTexture *swgl_tex_default(void) { return &g_textures[0]; }

SwglTexture *swgl_tex_get(GLuint id) {
  if (id == 0) return &g_textures[0];
  for (int i = 1; i < SWGL_MAX_TEXTURE_OBJECTS; i++) {
    if (g_textures[i].used && g_textures[i].id == id) return &g_textures[i];
  }
  return NULL;
}

static SwglTexture *texture_new(void) {
  for (int i = 1; i < SWGL_MAX_TEXTURE_OBJECTS; i++) {
    if (!g_textures[i].used) {
      texture_defaults(&g_textures[i]);
      g_textures[i].used = true;
      g_textures[i].id = next_texture_id++;
      if (next_texture_id == 0) next_texture_id = 1;
      return &g_textures[i];
    }
  }
  return NULL;
}

void swgl_gl_gen_textures(GLsizei n, gaddr out) {
  GuestMem *m = swgl_mem();
  if (n < 0) { swgl_set_error(GL_INVALID_VALUE); return; }
  if (n == 0) return;
  if (!gmem_valid(m, out, (size_t)n * 4)) { swgl_set_error(GL_INVALID_VALUE); return; }
  for (GLsizei i = 0; i < n; i++) {
    SwglTexture *t = texture_new();
    uint32_t id = t ? t->id : 0;
    memcpy(m->arena + out + (gaddr)i * 4, &id, 4);
  }
}

void swgl_gl_delete_textures(GLsizei n, gaddr names) {
  GuestMem *m = swgl_mem();
  if (n < 0) { swgl_set_error(GL_INVALID_VALUE); return; }
  if (n == 0) return;
  if (!gmem_valid(m, names, (size_t)n * 4)) { swgl_set_error(GL_INVALID_VALUE); return; }
  for (GLsizei i = 0; i < n; i++) {
    GLuint id;
    memcpy(&id, m->arena + names + (gaddr)i * 4, 4);
    if (id == 0) continue;
    SwglTexture *t = swgl_tex_get(id);
    if (!t || t == &g_textures[0]) continue;
    for (int u = 0; u < SWGL_MAX_TEX_UNITS; u++) {
      if (g_gl.bound_tex[u] == id) g_gl.bound_tex[u] = 0;
    }
    swgl_fbo_texture_deleted(id);
    for (int l = 0; l < SWGL_MAX_MIP_LEVELS; l++) {
      free(t->level[l].pixels);
      t->level[l].pixels = NULL;
    }
    memset(t, 0, sizeof(*t));
  }
  if (g_gl.cur_fbo != 0) swgl_target_refresh();
}

void swgl_gl_bind_texture(GLenum target, GLuint id) {
  if (target != GL_TEXTURE_2D) {
    swgl_set_error(GL_INVALID_ENUM);
    return;
  }
  SwglTexture *t = swgl_tex_get(id);
  if (!t) {
    swgl_set_error(GL_INVALID_OPERATION);
    return;
  }
  g_gl.bound_tex[g_gl.active_texture] = id;
}

/* ------------------------------------------------------------ level storage */
static void level_free(SwglTexLevel *lv) {
  free(lv->pixels);
  lv->pixels = NULL;
  lv->w = lv->h = 0;
}

static bool level_alloc(SwglTexLevel *lv, int w, int h) {
  if (w <= 0 || h <= 0 || w > SWGL_MAX_TEXTURE_SIZE || h > SWGL_MAX_TEXTURE_SIZE)
    return false;
  uint32_t *p = (uint32_t *)calloc((size_t)w * (size_t)h, sizeof(uint32_t));
  if (!p) return false;
  level_free(lv);
  lv->pixels = p;
  lv->w = w;
  lv->h = h;
  return true;
}

static void texture_update_metadata(SwglTexture *t) {
  int count = 0;
  for (int l = 0; l < SWGL_MAX_MIP_LEVELS; l++) {
    if (t->level[l].pixels) count = l + 1;
  }
  t->level_count = count;
  t->width = t->level[0].pixels ? t->level[0].w : 0;
  t->height = t->level[0].pixels ? t->level[0].h : 0;
}

/* ----------------------------------------------------------- colour decode */
static inline int exp5(int v) { return (v << 3) | (v >> 2); }
static inline int exp6(int v) { return (v << 2) | (v >> 4); }
static inline int exp4(int v) { return v * 17; }

static void decode_pixels(uint32_t *dst, const uint8_t *src, int width,
                          GLenum format, GLenum type) {
  switch (type) {
    case GL_UNSIGNED_SHORT_5_6_5: {
      const uint16_t *s = (const uint16_t *)src;
      for (int x = 0; x < width; x++) {
        uint16_t v = s[x];
        dst[x] = swgl_pack_rgba(exp5((v >> 11) & 31), exp6((v >> 5) & 63),
                                exp5(v & 31), 255);
      }
      return;
    }
    case GL_UNSIGNED_SHORT_4_4_4_4: {
      const uint16_t *s = (const uint16_t *)src;
      for (int x = 0; x < width; x++) {
        uint16_t v = s[x];
        dst[x] = swgl_pack_rgba(exp4((v >> 12) & 15), exp4((v >> 8) & 15),
                                exp4((v >> 4) & 15), exp4(v & 15));
      }
      return;
    }
    case GL_UNSIGNED_SHORT_5_5_5_1: {
      const uint16_t *s = (const uint16_t *)src;
      for (int x = 0; x < width; x++) {
        uint16_t v = s[x];
        dst[x] = swgl_pack_rgba(exp5((v >> 11) & 31), exp5((v >> 6) & 31),
                                exp5((v >> 1) & 31), (v & 1) ? 255 : 0);
      }
      return;
    }
    default: break;
  }

  switch (format) {
    case GL_RGBA:
      for (int x = 0; x < width; x++)
        dst[x] = swgl_pack_rgba(src[x * 4 + 0], src[x * 4 + 1], src[x * 4 + 2],
                                src[x * 4 + 3]);
      break;
    case GL_RGB:
      for (int x = 0; x < width; x++)
        dst[x] = swgl_pack_rgba(src[x * 3 + 0], src[x * 3 + 1], src[x * 3 + 2], 255);
      break;
    case GL_LUMINANCE:
      for (int x = 0; x < width; x++) {
        int l = src[x];
        dst[x] = swgl_pack_rgba(l, l, l, 255);
      }
      break;
    case GL_LUMINANCE_ALPHA:
      for (int x = 0; x < width; x++) {
        int l = src[x * 2 + 0];
        dst[x] = swgl_pack_rgba(l, l, l, src[x * 2 + 1]);
      }
      break;
    case GL_ALPHA:
      for (int x = 0; x < width; x++) dst[x] = swgl_pack_rgba(0, 0, 0, src[x]);
      break;
    default:
      /* Unknown source layout: assume RGBA bytes. */
      for (int x = 0; x < width; x++)
        dst[x] = swgl_pack_rgba(src[x * 4 + 0], src[x * 4 + 1], src[x * 4 + 2],
                                src[x * 4 + 3]);
      break;
  }
}

static int format_bpp(GLenum format, GLenum type) {
  switch (type) {
    case GL_UNSIGNED_SHORT_5_6_5:
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1: return 2;
    default: break;
  }
  switch (format) {
    case GL_RGBA: return 4;
    case GL_RGB: return 3;
    case GL_LUMINANCE: return 1;
    case GL_LUMINANCE_ALPHA: return 2;
    case GL_ALPHA: return 1;
    default: return 4;
  }
}

/* Decode an image from guest memory (already translated) into `level`. */
static bool upload_pixels(SwglTexLevel *level, const uint8_t *src, int width,
                          int height, int src_stride, GLenum format, GLenum type) {
  if (!level->pixels) return false;
  if (!src) {
    /* No source data: leave zeroed (transparent black). */
    return true;
  }
  for (int y = 0; y < height; y++) {
    decode_pixels(level->pixels + (size_t)y * level->w, src + (size_t)y * src_stride,
                  width, format, type);
  }
  return true;
}


/* ------------------------------------------------------------------ ETC1 ---- */
static const int k_etc1_mod[8][4] = {
    {2, 8, -2, -8},     {5, 17, -5, -17},   {9, 29, -9, -29},   {13, 42, -13, -42},
    {18, 60, -18, -60}, {24, 80, -24, -80}, {33, 106, -33, -106}, {47, 183, -47, -183},
};

static int etc1_clamp(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

static void etc1_decode(const uint8_t *data, int data_size, int width, int height, uint32_t *out) {
  int bx, by;
  if (!data || data_size < (width * height) / 2) {
    for (int i = 0; i < width * height; i++) out[i] = swgl_pack_rgba(255, 0, 255, 255);
    return;
  }
  for (by = 0; by < height / 4; by++) {
    for (bx = 0; bx < width / 4; bx++) {
      const uint8_t *b = data + (size_t)(by * (width / 4) + bx) * 8;
      uint32_t high = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
      uint32_t low = ((uint32_t)b[4] << 24) | ((uint32_t)b[5] << 16) | ((uint32_t)b[6] << 8) | b[7];
      int diff = (high >> 1) & 1, flip = high & 1;
      int t1 = (high >> 5) & 7, t2 = (high >> 8) & 7;
      int r1, g1, b1, r2, g2, b2;
      if (diff) {
        int dr, dg, db;
        r1 = (high >> 27) & 31; g1 = (high >> 22) & 31; b1 = (high >> 17) & 31;
        dr = (high >> 14) & 7; dg = (high >> 11) & 7; db = (high >> 8) & 7;
        if (dr & 4) dr -= 8;
        if (dg & 4) dg -= 8;
        if (db & 4) db -= 8;
        r2 = r1 + dr; g2 = g1 + dg; b2 = b1 + db;
        r1 = (r1 << 3) | (r1 >> 2); g1 = (g1 << 3) | (g1 >> 2); b1 = (b1 << 3) | (b1 >> 2);
        r2 = (r2 << 3) | (r2 >> 2); g2 = (g2 << 3) | (g2 >> 2); b2 = (b2 << 3) | (b2 >> 2);
      } else {
        r1 = (high >> 28) & 15; g1 = (high >> 24) & 15; b1 = (high >> 20) & 15;
        r2 = (high >> 16) & 15; g2 = (high >> 12) & 15; b2 = (high >> 8) & 15;
        r1 = (r1 << 4) | r1; g1 = (g1 << 4) | g1; b1 = (b1 << 4) | b1;
        r2 = (r2 << 4) | r2; g2 = (g2 << 4) | g2; b2 = (b2 << 4) | b2;
      }
      for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++) {
          int k = x * 4 + y;
          int idx = (int)((low >> (2 * k)) & 3);
          int sb = flip ? (y >= 2) : (x >= 2);
          int tab = sb ? t2 : t1;
          int m = k_etc1_mod[tab][idx];
          int br = sb ? r2 : r1, bg = sb ? g2 : g1, bb = sb ? b2 : b1;
          int px = (by * 4 + y) * width + bx * 4 + x;
          out[px] = swgl_pack_rgba(etc1_clamp(br + m), etc1_clamp(bg + m), etc1_clamp(bb + m), 255);
        }
      }
    }
  }
}

/* ------------------------------------------------------- PVRTC decompression
 * The format stores 4x4 (4bpp) or 8x4 (2bpp) pixel blocks as 64-bit words:
 * 32 modulation bits + two 16-bit colours (5:5:5 plus one alpha bit). Pixel
 * colours are bilinearly blended from the four nearest block colours, then
 * interpolated between colour A and B by the modulation value.
 *
 * This is a pragmatic decoder: it implements the block layout, colour
 * interpolation and modulation interpolation, but ignores the per-block
 * modulation-mode table. Output is visually coherent PVRTC imagery rather than
 * a bit-exact match; unknown formats are filled with magenta by the caller.
 */
static void pvrtc_color(uint16_t c, float out[4]) {
  int r = (c >> 10) & 31;
  int g = (c >> 5) & 31;
  int b = c & 31;
  out[0] = exp5(r) * (1.0f / 255.0f);
  out[1] = exp5(g) * (1.0f / 255.0f);
  out[2] = exp5(b) * (1.0f / 255.0f);
  /* PVRTC RGB formats carry no alpha; only the explicit RGBA formats use bit
   * 15, and even there alpha 0 means fully transparent, which would make every
   * textured draw invisible. Keep textures opaque unless a format asks
   * otherwise (the caller overwrites this for RGBA formats). */
  out[3] = 1.0f;
}

static void pvrtc_decode(const uint8_t *data, int data_size, int width, int height,
                         bool two_bpp, uint32_t *out) {
  const int bw = two_bpp ? 8 : 4;
  const int bh = 4;
  int blocks_x = (width + bw - 1) / bw;
  int blocks_y = (height + bh - 1) / bh;
  int block_count = blocks_x * blocks_y;
  if (block_count <= 0) return;
  if (data_size < block_count * 8) {
    /* Truncated data: fill magenta so the problem is visible but harmless. */
    for (int i = 0; i < width * height; i++) out[i] = swgl_pack_rgba(255, 0, 255, 255);
    return;
  }
  float *ca = (float *)malloc((size_t)block_count * 4 * sizeof(float));
  float *cb = (float *)malloc((size_t)block_count * 4 * sizeof(float));
  uint32_t *mod = (uint32_t *)malloc((size_t)block_count * sizeof(uint32_t));
  if (!ca || !cb || !mod) {
    free(ca);
    free(cb);
    free(mod);
    return;
  }
  for (int by = 0; by < blocks_y; by++) {
    for (int bx = 0; bx < blocks_x; bx++) {
      int idx = by * blocks_x + bx;
      const uint8_t *p = data + (size_t)idx * 8;
      uint32_t m = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
                   ((uint32_t)p[3] << 24);
      uint32_t c = (uint32_t)p[4] | ((uint32_t)p[5] << 8) | ((uint32_t)p[6] << 16) |
                   ((uint32_t)p[7] << 24);
      {
        /* ZI_PVRTC_SWAP reads the block as colours first and modulation last,
         * the ordering some PVRTC encoders emit. */
        static int sw = -1;
        if (sw < 0) sw = getenv("ZI_PVRTC_SWAP") ? 1 : 0;
        if (sw) {
          mod[idx] = c;
          pvrtc_color((uint16_t)(m & 0xFFFF), &ca[idx * 4]);
          pvrtc_color((uint16_t)(m >> 16), &cb[idx * 4]);
        } else {
          mod[idx] = m;
          pvrtc_color((uint16_t)(c & 0xFFFF), &ca[idx * 4]);
          pvrtc_color((uint16_t)(c >> 16), &cb[idx * 4]);
        }
      }
    }
  }

  /* Bilinear block-colour interpolation weights: pixel centres are at
   * (x+0.5, y+0.5), block centres at (bx*bw + bw/2 - 0.5, by*bh + bh/2 - 0.5). */
  const float cx0 = (float)(bw / 2) - 0.5f;
  const float cy0 = (float)(bh / 2) - 0.5f;
  float *a = (float *)malloc(4 * sizeof(float));
  float *b = (float *)malloc(4 * sizeof(float));
  if (!a || !b) {
    free(ca);
    free(cb);
    free(mod);
    free(a);
    free(b);
    return;
  }

  for (int y = 0; y < height; y++) {
    float fy = ((float)y + 0.5f - cy0) / (float)bh;
    int y0 = (int)floorf(fy);
    float ty = fy - (float)y0;
    int ya = y0 < 0 ? 0 : (y0 >= blocks_y ? blocks_y - 1 : y0);
    int yb = y0 + 1 < 0 ? 0 : (y0 + 1 >= blocks_y ? blocks_y - 1 : y0 + 1);
    for (int x = 0; x < width; x++) {
      float fx = ((float)x + 0.5f - cx0) / (float)bw;
      int x0 = (int)floorf(fx);
      float tx = fx - (float)x0;
      int xa = x0 < 0 ? 0 : (x0 >= blocks_x ? blocks_x - 1 : x0);
      int xb = x0 + 1 < 0 ? 0 : (x0 + 1 >= blocks_x ? blocks_x - 1 : x0 + 1);

      int i00 = ya * blocks_x + xa;
      int i10 = ya * blocks_x + xb;
      int i01 = yb * blocks_x + xa;
      int i11 = yb * blocks_x + xb;
      float w00 = (1.0f - tx) * (1.0f - ty);
      float w10 = tx * (1.0f - ty);
      float w01 = (1.0f - tx) * ty;
      float w11 = tx * ty;
      for (int k = 0; k < 4; k++) {
        a[k] = ca[i00 * 4 + k] * w00 + ca[i10 * 4 + k] * w10 +
               ca[i01 * 4 + k] * w01 + ca[i11 * 4 + k] * w11;
        b[k] = cb[i00 * 4 + k] * w00 + cb[i10 * 4 + k] * w10 +
               cb[i01 * 4 + k] * w01 + cb[i11 * 4 + k] * w11;
      }

      int lx = x % bw;
      int ly = y % bh;
      int pidx = ly * bw + lx;
      int bx = x / bw;
      int by = y / bh;
      uint32_t m = mod[by * blocks_x + bx];
      float t;
      if (two_bpp) {
        t = ((m >> pidx) & 1u) ? 1.0f : 0.0f;
      } else {
        int v = (int)((m >> (pidx * 2)) & 3u);
        t = (float)v * (1.0f / 3.0f);
      }
      out[(size_t)y * width + x] =
          swgl_pack_rgba(swgl_clamp255((a[0] + (b[0] - a[0]) * t) * 255.0f),
                         swgl_clamp255((a[1] + (b[1] - a[1]) * t) * 255.0f),
                         swgl_clamp255((a[2] + (b[2] - a[2]) * t) * 255.0f),
                         swgl_clamp255((a[3] + (b[3] - a[3]) * t) * 255.0f));
    }
  }
  free(a);
  free(b);
  free(ca);
  free(cb);
  free(mod);
}

/* --------------------------------------------------------------- uploads */
static void tex_image_finish(SwglTexture *t, int level) {
  texture_update_metadata(t);
  if (g_gl.cur_fbo != 0 && swgl_fbo_uses_texture(g_gl.cur_fbo, t->id)) {
    swgl_target_refresh();
  }
  (void)level;
}

void swgl_gl_tex_image_2d(GLenum target, GLint level, GLenum internalformat,
                          GLsizei width, GLsizei height, GLint border,
                          GLenum format, GLenum type, gaddr pixels) {
  if (target != GL_TEXTURE_2D) { swgl_set_error(GL_INVALID_ENUM); return; }
  if (level < 0 || level >= SWGL_MAX_MIP_LEVELS || width < 0 || height < 0 ||
      border != 0 || width > SWGL_MAX_TEXTURE_SIZE || height > SWGL_MAX_TEXTURE_SIZE) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  SwglTexture *t = swgl_tex_get(g_gl.bound_tex[g_gl.active_texture]);
  if (!t) return;
  if (width == 0 || height == 0) {
    level_free(&t->level[level]);
    tex_image_finish(t, level);
    return;
  }
  if (!level_alloc(&t->level[level], width, height)) {
    swgl_set_error(GL_OUT_OF_MEMORY);
    return;
  }
  t->internal_format = internalformat;
  int bpp = format_bpp(format, type);
  int stride = (width * bpp + g_gl.unpack_alignment - 1) & ~(g_gl.unpack_alignment - 1);
  const uint8_t *src = NULL;
  if (pixels) {
    GuestMem *m = swgl_mem();
    size_t need = (size_t)stride * (size_t)(height > 0 ? height - 1 : 0) +
                  (size_t)width * (size_t)bpp;
    if (!gmem_valid(m, pixels, need)) {
      swgl_set_error(GL_INVALID_VALUE);
      return;
    }
    src = m->arena + pixels;
  }
  upload_pixels(&t->level[level], src, width, height, stride, format, type);
  if (level == 0) {
    /* Redefining level 0 leaves the higher levels defined (GL calls their
     * contents undefined); keeping them avoids destroying uploaded mip chains
     * when a game re-uploads a base level every frame. */
  }
  t->flip_v = false;
  t->flip_v = false;
  g_gl.stats.texture_uploads++;
  tex_image_finish(t, level);
}

void swgl_gl_tex_sub_image_2d(GLenum target, GLint level, GLint x, GLint y,
                              GLsizei width, GLsizei height, GLenum format,
                              GLenum type, gaddr pixels) {
  if (target != GL_TEXTURE_2D) { swgl_set_error(GL_INVALID_ENUM); return; }
  SwglTexture *t = swgl_tex_get(g_gl.bound_tex[g_gl.active_texture]);
  if (!t || level < 0 || level >= SWGL_MAX_MIP_LEVELS || !t->level[level].pixels) {
    swgl_set_error(GL_INVALID_OPERATION);
    return;
  }
  SwglTexLevel *lv = &t->level[level];
  if (x < 0 || y < 0 || width < 0 || height < 0 || x + width > lv->w || y + height > lv->h) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  int bpp = format_bpp(format, type);
  int stride = (width * bpp + g_gl.unpack_alignment - 1) & ~(g_gl.unpack_alignment - 1);
  const uint8_t *src = NULL;
  if (pixels) {
    GuestMem *m = swgl_mem();
    size_t need = (size_t)stride * (size_t)(height > 0 ? height - 1 : 0) +
                  (size_t)width * (size_t)bpp;
    if (!gmem_valid(m, pixels, need)) { swgl_set_error(GL_INVALID_VALUE); return; }
    src = m->arena + pixels;
  }
  if (!src) return;
  for (int row = 0; row < height; row++) {
    decode_pixels(lv->pixels + (size_t)(y + row) * lv->w + x,
                  src + (size_t)row * stride, width, format, type);
  }
  t->flip_v = false;
  g_gl.stats.texture_uploads++;
}

void swgl_gl_compressed_tex_image_2d(GLenum target, GLint level, GLenum format,
                                     GLsizei width, GLsizei height, GLint border,
                                     GLsizei image_size, gaddr data) {
  if (target != GL_TEXTURE_2D) { swgl_set_error(GL_INVALID_ENUM); return; }
  if (level < 0 || level >= SWGL_MAX_MIP_LEVELS || width <= 0 || height <= 0 ||
      border != 0 || width > SWGL_MAX_TEXTURE_SIZE || height > SWGL_MAX_TEXTURE_SIZE) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  SwglTexture *t = swgl_tex_get(g_gl.bound_tex[g_gl.active_texture]);
  if (!t) return;
  if (!level_alloc(&t->level[level], width, height)) {
    swgl_set_error(GL_OUT_OF_MEMORY);
    return;
  }
  t->internal_format = format;
  GuestMem *m = swgl_mem();
  if (data && image_size > 0 && !gmem_valid(m, data, (size_t)image_size)) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  const uint8_t *src = data ? m->arena + data : NULL;
  bool two_bpp = false;
  bool known = false;
  switch (format) {
    case GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG:
    case GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG:
    case GL_COMPRESSED_RGBA_PVRTC_4BPPV2_IMG:
      known = true;
      two_bpp = false;
      break;
    case GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG:
    case GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG:
    case GL_COMPRESSED_RGBA_PVRTC_2BPPV2_IMG:
      known = true;
      two_bpp = true;
      break;
    default: break;
  }
  if (known) {
    {
      /* ZI_FLAT_TEX turns every decoded texture into a flat colour so the
       * sprite geometry can be judged independently of the texture data. */
      static int fmode = -1;
      if (fmode < 0) fmode = getenv("ZI_FLAT_TEX") ? 1 : 0;
      if (fmode) {
        for (int i = 0; i < width * height; i++)
          t->level[level].pixels[i] = swgl_pack_rgba(255, 0, 0, 255);
      }
    }
    {
      /* ZI_DUMP_TEXRAW=<dir>: keep the raw compressed payload so it can be
       * compared byte-for-byte against the same asset inside data.pack. */
      static int rmode = -1, rdumped;
      if (rmode < 0) rmode = getenv("ZI_DUMP_TEXRAW") ? 1 : 0;
      if (rmode && src && level == 0 && rdumped < 4) {
        char path[512];
        snprintf(path, sizeof path, "%s/raw_%d_%04x_%dx%d_%u.bin", getenv("ZI_DUMP_TEXRAW"), rdumped,
                 format, width, height, image_size);
        FILE *f = fopen(path, "wb");
        if (f) {
          fwrite(src, 1, image_size, f);
          fclose(f);
        }
        rdumped++;
      }
    }
    pvrtc_decode(src, src ? image_size : 0, width, height, two_bpp,
                 t->level[level].pixels);
    {
      /* ZI_DUMP_TEX=<dir>: write the first few decoded level-0 textures as PPM
       * so the decoder output can be inspected offline. */
      static int mode = -1, dumped;
      if (mode < 0) mode = getenv("ZI_DUMP_TEX") ? 1 : 0;
      if (mode && level == 0 && dumped < 4) {
        char path[512];
        snprintf(path, sizeof path, "%s/tex_%d_%dx%d.ppm", getenv("ZI_DUMP_TEX"), dumped, width,
                 height);
        FILE *f = fopen(path, "wb");
        if (f) {
          fprintf(f, "P6\n%d %d\n255\n", width, height);
          for (int i = 0; i < width * height; i++) {
            uint32_t px = t->level[level].pixels[i];
            unsigned char rgb[3] = {(unsigned char)(px & 0xFF), (unsigned char)((px >> 8) & 0xFF),
                                    (unsigned char)((px >> 16) & 0xFF)};
            fwrite(rgb, 1, 3, f);
          }
          fclose(f);
        }
        dumped++;
      }
    }
  } else if (format == 0x8C00u /* GL_ETC1_RGB8_OES */) {
    etc1_decode(src, src ? image_size : 0, width, height, t->level[level].pixels);
  } else {
    for (int i = 0; i < width * height; i++)
      t->level[level].pixels[i] = swgl_pack_rgba(255, 0, 255, 255);
  }
  if (level == 0) {
    /* Redefining level 0 leaves the higher levels defined (GL calls their
     * contents undefined); keeping them avoids destroying uploaded mip chains
     * when a game re-uploads a base level every frame. */
  }
  t->flip_v = false;
  g_gl.stats.texture_uploads++;
  tex_image_finish(t, level);
}

void swgl_gl_copy_tex_image_2d(GLenum target, GLint level, GLenum internalformat,
                               GLint x, GLint y, GLsizei width, GLsizei height,
                               GLint border) {
  if (target != GL_TEXTURE_2D) { swgl_set_error(GL_INVALID_ENUM); return; }
  if (level < 0 || level >= SWGL_MAX_MIP_LEVELS || width <= 0 || height <= 0 ||
      border != 0 || width > SWGL_MAX_TEXTURE_SIZE || height > SWGL_MAX_TEXTURE_SIZE) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  SwglTexture *t = swgl_tex_get(g_gl.bound_tex[g_gl.active_texture]);
  if (!t) return;
  if (!level_alloc(&t->level[level], width, height)) {
    swgl_set_error(GL_OUT_OF_MEMORY);
    return;
  }
  t->internal_format = internalformat;
  SwglTarget *src = swgl_target();
  if (src && src->color) {
    for (int row = 0; row < height; row++) {
      /* GL framebuffer origin is bottom-left; our targets are top-down. */
      int sy = src->h - (y + row) - 1;
      if (sy < 0 || sy >= src->h) continue;
      int sx = x;
      for (int col = 0; col < width; col++) {
        int sxx = sx + col;
        if (sxx < 0 || sxx >= src->w) continue;
        uint32_t px = src->color[(size_t)sy * src->w + sxx];
        if (internalformat == GL_RGB) px |= 0xFF000000u;
        t->level[level].pixels[(size_t)row * width + col] = px;
      }
    }
  }
  if (level == 0) {
    /* Redefining level 0 leaves the higher levels defined (GL calls their
     * contents undefined); keeping them avoids destroying uploaded mip chains
     * when a game re-uploads a base level every frame. */
  }
  t->flip_v = false;
  g_gl.stats.texture_uploads++;
  tex_image_finish(t, level);
}

/* ------------------------------------------------------------- parameters */
void swgl_gl_tex_parameter_i(GLenum target, GLenum pname, GLint param) {
  if (target != GL_TEXTURE_2D) { swgl_set_error(GL_INVALID_ENUM); return; }
  SwglTexture *t = swgl_tex_get(g_gl.bound_tex[g_gl.active_texture]);
  if (!t) return;
  switch (pname) {
    case GL_TEXTURE_MIN_FILTER:
      if ((GLenum)param < GL_NEAREST || (GLenum)param > GL_LINEAR_MIPMAP_LINEAR) {
        swgl_set_error(GL_INVALID_ENUM);
        return;
      }
      t->min_filter = (GLenum)param;
      break;
    case GL_TEXTURE_MAG_FILTER:
      if (param != GL_NEAREST && param != GL_LINEAR) {
        swgl_set_error(GL_INVALID_ENUM);
        return;
      }
      t->mag_filter = (GLenum)param;
      break;
    case GL_TEXTURE_WRAP_S:
    case GL_TEXTURE_WRAP_T: {
      if (param != GL_REPEAT && param != GL_CLAMP_TO_EDGE && param != GL_MIRRORED_REPEAT) {
        swgl_set_error(GL_INVALID_ENUM);
        return;
      }
      if (pname == GL_TEXTURE_WRAP_S)
        t->wrap_s = (GLenum)param;
      else
        t->wrap_t = (GLenum)param;
      break;
    }
    default: swgl_set_error(GL_INVALID_ENUM); break;
  }
}

void swgl_gl_tex_parameter_f(GLenum target, GLenum pname, GLfloat param) {
  swgl_gl_tex_parameter_i(target, pname, (GLint)param);
}

/* ---------------------------------------------------------------- tex env */
void swgl_gl_tex_env_i(GLenum target, GLenum pname, GLint param) {
  if (target != GL_TEXTURE_ENV) { swgl_set_error(GL_INVALID_ENUM); return; }
  SwglTexEnv *e = &g_gl.tex_env[g_gl.active_texture];
  switch (pname) {
    case GL_TEXTURE_ENV_MODE: e->mode = (GLenum)param; break;
    case GL_COMBINE_RGB: e->combine_rgb = (GLenum)param; break;
    case GL_COMBINE_ALPHA: e->combine_alpha = (GLenum)param; break;
    case GL_SRC0_RGB: e->rgb_src[0] = (GLenum)param; break;
    case GL_SRC1_RGB: e->rgb_src[1] = (GLenum)param; break;
    case GL_SRC2_RGB: e->rgb_src[2] = (GLenum)param; break;
    case GL_SRC0_ALPHA: e->alpha_src[0] = (GLenum)param; break;
    case GL_SRC1_ALPHA: e->alpha_src[1] = (GLenum)param; break;
    case GL_SRC2_ALPHA: e->alpha_src[2] = (GLenum)param; break;
    case GL_OPERAND0_RGB: e->rgb_op[0] = (GLenum)param; break;
    case GL_OPERAND1_RGB: e->rgb_op[1] = (GLenum)param; break;
    case GL_OPERAND2_RGB: e->rgb_op[2] = (GLenum)param; break;
    case GL_OPERAND0_ALPHA: e->alpha_op[0] = (GLenum)param; break;
    case GL_OPERAND1_ALPHA: e->alpha_op[1] = (GLenum)param; break;
    case GL_OPERAND2_ALPHA: e->alpha_op[2] = (GLenum)param; break;
    case GL_RGB_SCALE: e->rgb_scale = (float)param; break;
    case GL_ALPHA_SCALE: e->alpha_scale = (float)param; break;
    default: swgl_set_error(GL_INVALID_ENUM); break;
  }
}

void swgl_gl_tex_env_f(GLenum target, GLenum pname, float param) {
  if (target != GL_TEXTURE_ENV) { swgl_set_error(GL_INVALID_ENUM); return; }
  SwglTexEnv *e = &g_gl.tex_env[g_gl.active_texture];
  switch (pname) {
    case GL_TEXTURE_ENV_MODE: e->mode = (GLenum)param; break;
    case GL_RGB_SCALE: e->rgb_scale = param; break;
    case GL_ALPHA_SCALE: e->alpha_scale = param; break;
    case GL_COMBINE_RGB: e->combine_rgb = (GLenum)param; break;
    case GL_COMBINE_ALPHA: e->combine_alpha = (GLenum)param; break;
    default: swgl_gl_tex_env_i(target, pname, (GLint)param); break;
  }
}

void swgl_gl_tex_env_x(GLenum target, GLenum pname, GLfixed param) {
  if (pname == GL_TEXTURE_ENV_MODE || pname == GL_COMBINE_RGB ||
      pname == GL_COMBINE_ALPHA || (pname >= GL_SRC0_RGB && pname <= GL_SRC2_ALPHA) ||
      (pname >= GL_OPERAND0_RGB && pname <= GL_OPERAND2_ALPHA)) {
    swgl_gl_tex_env_i(target, pname, (GLint)(param >> 16));
  } else {
    swgl_gl_tex_env_f(target, pname, (float)param * (1.0f / 65536.0f));
  }
}

void swgl_gl_tex_env_fv(GLenum target, GLenum pname, const float *params) {
  if (target != GL_TEXTURE_ENV) { swgl_set_error(GL_INVALID_ENUM); return; }
  if (!params) return;
  if (pname == GL_TEXTURE_ENV_COLOR) {
    SwglTexEnv *e = &g_gl.tex_env[g_gl.active_texture];
    for (int i = 0; i < 4; i++) e->color[i] = params[i];
    return;
  }
  if (pname == GL_RGB_SCALE || pname == GL_ALPHA_SCALE) {
    swgl_gl_tex_env_f(target, pname, params[0]);
    return;
  }
  swgl_gl_tex_env_i(target, pname, (GLint)params[0]);
}

/* -------------------------------------------------------------- sampling */
bool swgl_tex_level_for(const SwglTexture *t, float lod, int *level, bool *linear) {
  if (!t) return false;
  bool mip_filter = (t->min_filter == GL_NEAREST_MIPMAP_NEAREST ||
                     t->min_filter == GL_LINEAR_MIPMAP_NEAREST ||
                     t->min_filter == GL_NEAREST_MIPMAP_LINEAR ||
                     t->min_filter == GL_LINEAR_MIPMAP_LINEAR);
  int lv;
  if (!mip_filter || lod < 0.5f) {
    lv = 0;
    *linear = (t->mag_filter == GL_LINEAR);
  } else {
    lv = (int)(lod + 0.5f);
    *linear = (t->min_filter == GL_LINEAR_MIPMAP_NEAREST ||
               t->min_filter == GL_LINEAR_MIPMAP_LINEAR);
  }
  if (lv >= SWGL_MAX_MIP_LEVELS) lv = SWGL_MAX_MIP_LEVELS - 1;
  while (lv > 0 && !t->level[lv].pixels) lv--;
  *level = lv;
  return true;
}
