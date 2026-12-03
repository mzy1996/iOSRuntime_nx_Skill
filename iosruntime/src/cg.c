/**
 * @file cg.c
 * @brief CoreGraphics C API (bitmap contexts, images, affine transforms).
 *
 * The application uses CoreGraphics for UIKit rasterisation (UIGraphics*) and a
 * few affine transforms. A full implementation is unnecessary: bitmap contexts
 * wrap an RGBA buffer, fills and image draws are plain blits (or no-ops when the
 * result is only used for a UI decoration), and transforms are computed exactly
 * because the game builds matrices with them.
 */
#include "iosrt/host.h"
#include "iosrt/log.h"
#include "iosrt/platform.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define TAG "cg"

extern GuestMem *g_guest_mem;

typedef struct CGContext {
  int width, height;
  gaddr pixels; /* RGBA8888 */
  float r, g, b, a;
  int clip_x, clip_y, clip_w, clip_h;
} CGContext;

typedef struct CGImage {
  int width, height;
  gaddr pixels;
  gaddr colorspace;
} CGImage;

typedef struct CGColorSpace {
  int type; /* 0 = RGB, 1 = gray */
} CGColorSpace;

typedef struct CGGradient {
  uint32_t count;
  float *components; /* host copy */
} CGGradient;

typedef struct Affine {
  float a, b, c, d, tx, ty;
} Affine;

static inline uint32_t bits(float f) {
  uint32_t v;
  memcpy(&v, &f, 4);
  return v;
}
static inline float fbits(uint32_t v) {
  float f;
  memcpy(&f, &v, 4);
  return f;
}

static gaddr new_ctx_obj(int w, int h, gaddr pixels) {
  gaddr obj = objc_new_object(objc_class_named("CGContextRef"), sizeof(CGContext));
  if (!obj) return 0;
  CGContext *ctx = (CGContext *)g2h(g_guest_mem, obj);
  ctx->width = w;
  ctx->height = h;
  ctx->pixels = pixels;
  ctx->a = 1;
  ctx->clip_w = w;
  ctx->clip_h = h;
  return obj;
}

/* ------------------------------------------------------------------------- */
/* Affine transforms (struct return in r0 pointer)                            */
/* ------------------------------------------------------------------------- */

static uint32_t cg_affine_make(Cpu *c, uint32_t kind, uint32_t p1, uint32_t p2, uint32_t p3) {
  gaddr out = c->r[0];
  Affine t = {1, 0, 0, 1, 0, 0};
  switch (kind) {
    case 0: /* rotation */
      t.a = cosf(fbits(p1));
      t.b = sinf(fbits(p1));
      t.c = -t.b;
      t.d = t.a;
      break;
    case 1: { /* scale */
      t.a = fbits(p1);
      t.d = fbits(p2);
      break;
    }
    case 2: /* translation */
      t.tx = fbits(p1);
      t.ty = fbits(p2);
      break;
    case 3: { /* concat(t1, t2) */
      Affine *a = (Affine *)g2h(g_guest_mem, p1);
      Affine *b = (Affine *)g2h(g_guest_mem, p2);
      Affine r;
      r.a = a->a * b->a + a->b * b->c;
      r.b = a->a * b->b + a->b * b->d;
      r.c = a->c * b->a + a->d * b->c;
      r.d = a->c * b->b + a->d * b->d;
      r.tx = a->a * b->tx + a->b * b->ty + a->tx;
      r.ty = a->c * b->tx + a->d * b->ty + a->ty;
      t = r;
      break;
    }
    case 4: { /* rotate existing */
      Affine *a = (Affine *)g2h(g_guest_mem, p1);
      float angle = fbits(p2);
      Affine r = {cosf(angle), sinf(angle), -sinf(angle), cosf(angle), 0, 0};
      Affine o;
      o.a = a->a * r.a + a->b * r.c;
      o.b = a->a * r.b + a->b * r.d;
      o.c = a->c * r.a + a->d * r.c;
      o.d = a->c * r.b + a->d * r.d;
      o.tx = a->tx;
      o.ty = a->ty;
      t = o;
      break;
    }
    default: break;
  }
  (void)p3;
  if (out && gmem_valid(g_guest_mem, out, sizeof(Affine))) memcpy(g2h(g_guest_mem, out), &t, sizeof(t));
  return out;
}
static uint32_t cg_rot(Cpu *c, uint32_t a, uint32_t b, uint32_t d, uint32_t e) {
  return cg_affine_make(c, 0, a, b, d);
}
static uint32_t cg_scale(Cpu *c, uint32_t a, uint32_t b, uint32_t d, uint32_t e) {
  return cg_affine_make(c, 1, a, b, d);
}
static uint32_t cg_translate(Cpu *c, uint32_t a, uint32_t b, uint32_t d, uint32_t e) {
  return cg_affine_make(c, 2, a, b, d);
}
static uint32_t cg_concat(Cpu *c, uint32_t a, uint32_t b, uint32_t d, uint32_t e) {
  return cg_affine_make(c, 3, a, b, d);
}
static uint32_t cg_rotate(Cpu *c, uint32_t a, uint32_t b, uint32_t d, uint32_t e) {
  return cg_affine_make(c, 4, a, b, d);
}

/* ------------------------------------------------------------------------- */
/* Bitmap contexts and images                                                 */
/* ------------------------------------------------------------------------- */

static uint32_t cg_bitmap_ctx(Cpu *c, uint32_t data, uint32_t w, uint32_t h, uint32_t bitspp) {
  (void)bitspp;
  gaddr pixels = data;
  if (!pixels) {
    pixels = gmem_calloc(g_guest_mem, (size_t)w * h, 4);
  }
  gaddr ctx = new_ctx_obj((int)w, (int)h, pixels);
  if (ctx) {
    CGContext *cx = (CGContext *)g2h(g_guest_mem, ctx);
    cx->r = cx->g = cx->b = 0;
    cx->a = 1;
  }
  (void)c;
  return ctx;
}
static uint32_t cg_ctx_image(Cpu *c, uint32_t ctx) {
  (void)c;
  if (!ctx) return 0;
  CGContext *cx = (CGContext *)g2h(g_guest_mem, ctx);
  gaddr img = objc_new_object(objc_class_named("CGImageRef"), sizeof(CGImage));
  if (!img) return 0;
  CGImage *im = (CGImage *)g2h(g_guest_mem, img);
  im->width = cx->width;
  im->height = cx->height;
  im->pixels = cx->pixels;
  return img;
}
static uint32_t cg_colorspace(Cpu *c, uint32_t type, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a1; (void)a2; (void)a3;
  gaddr cs = objc_new_object(objc_class_named("CGColorSpaceRef"), sizeof(CGColorSpace));
  if (cs) {
    CGColorSpace *p = (CGColorSpace *)g2h(g_guest_mem, cs);
    p->type = type == 0 ? 0 : 1;
  }
  (void)c;
  return cs;
}
static uint32_t cg_release_any(Cpu *c, uint32_t obj, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)obj; (void)a1; (void)a2; (void)a3;
  return 0;
}
static uint32_t cg_ctx_setrgb(Cpu *c, uint32_t ctx, uint32_t r, uint32_t g, uint32_t b) {
  if (!ctx) return 0;
  CGContext *cx = (CGContext *)g2h(g_guest_mem, ctx);
  cx->r = fbits(r);
  cx->g = fbits(g);
  cx->b = fbits(b);
  cx->a = fbits((uint32_t)c->r[3]);
  return 0;
}
static uint32_t cg_ctx_fillrect(Cpu *c, uint32_t ctx, uint32_t x, uint32_t y, uint32_t w) {
  (void)c;
  if (!ctx) return 0;
  CGContext *cx = (CGContext *)g2h(g_guest_mem, ctx);
  float fx = fbits(x), fy = fbits(y), fw = fbits(w), fh = fbits((uint32_t)c->r[3]);
  uint32_t col = ((uint32_t)(cx->a * 255) << 24) | ((uint32_t)(cx->b * 255) << 16) |
                 ((uint32_t)(cx->g * 255) << 8) | (uint32_t)(cx->r * 255);
  for (int py = (int)fy; py < (int)(fy + fh); py++) {
    if (py < 0 || py >= cx->height) continue;
    for (int px = (int)fx; px < (int)(fx + fw); px++) {
      if (px < 0 || px >= cx->width) continue;
      *(uint32_t *)(g_guest_mem->arena + cx->pixels + (uint32_t)(py * cx->width + px) * 4) = col;
    }
  }
  return 0;
}
static uint32_t cg_ctx_drawimage(Cpu *c, uint32_t ctx, uint32_t img, uint32_t x, uint32_t y) {
  (void)c;
  if (!ctx || !img) return 0;
  CGContext *cx = (CGContext *)g2h(g_guest_mem, ctx);
  CGImage *im = (CGImage *)g2h(g_guest_mem, img);
  if (!im->pixels) return 0;
  int ox = (int)fbits(x), oy = (int)fbits(y);
  for (int py = 0; py < im->height; py++) {
    int dy = oy + py;
    if (dy < 0 || dy >= cx->height) continue;
    for (int px = 0; px < im->width; px++) {
      int dx = ox + px;
      if (dx < 0 || dx >= cx->width) continue;
      uint32_t v = *(uint32_t *)(g_guest_mem->arena + im->pixels + (uint32_t)(py * im->width + px) * 4);
      *(uint32_t *)(g_guest_mem->arena + cx->pixels + (uint32_t)(dy * cx->width + dx) * 4) = v;
    }
  }
  return 0;
}
static uint32_t cg_ctx_gradient(Cpu *c, uint32_t ctx, uint32_t grad, uint32_t start, uint32_t end) {
  (void)c; (void)ctx; (void)grad; (void)start; (void)end;
  return 0;
}
static uint32_t cg_ctx_scale(Cpu *c, uint32_t ctx, uint32_t sx, uint32_t sy) {
  (void)c; (void)ctx; (void)sx; (void)sy;
  return 0;
}
static uint32_t cg_ctx_translate(Cpu *c, uint32_t ctx, uint32_t tx, uint32_t ty) {
  (void)c; (void)ctx; (void)tx; (void)ty;
  return 0;
}
static uint32_t cg_gradient_create(Cpu *c, uint32_t cs, uint32_t comps, uint32_t count,
                                   uint32_t locations) {
  (void)c; (void)locations;
  gaddr g = objc_new_object(objc_class_named("CGGradientRef"), sizeof(CGGradient));
  if (!g) return 0;
  CGGradient *gg = (CGGradient *)g2h(g_guest_mem, g);
  gg->count = count;
  gg->components = (float *)calloc(count * 4, sizeof(float));
  if (comps && gg->components && gmem_valid(g_guest_mem, comps, count * 4 * 4))
    memcpy(gg->components, g2h(g_guest_mem, comps), count * 4 * 4);
  (void)cs;
  return g;
}
static uint32_t cg_image_mask(Cpu *c, uint32_t img, uint32_t mask) {
  (void)c; (void)mask;
  return img;
}
static uint32_t cg_image_w(Cpu *c, uint32_t img, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a1; (void)a2; (void)a3;
  return img ? (uint32_t)((CGImage *)g2h(g_guest_mem, img))->width : 0;
}
static uint32_t cg_image_h(Cpu *c, uint32_t img, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a1; (void)a2; (void)a3;
  return img ? (uint32_t)((CGImage *)g2h(g_guest_mem, img))->height : 0;
}
static uint32_t cg_image_cs(Cpu *c, uint32_t img, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a1; (void)a2; (void)a3;
  return img ? ((CGImage *)g2h(g_guest_mem, img))->colorspace : 0;
}
static uint32_t cg_rect_offset(Cpu *c, uint32_t r, uint32_t dx, uint32_t dy, uint32_t a3) {
  gaddr out = c->r[0];
  float x = fbits(r), y = fbits(dx), w = fbits(dy), h = fbits(a3);
  (void)h;
  float ox = fbits(c->r[4]), oy = fbits(c->r[5]);
  (void)oy;
  float vals[4] = {x + ox, y, w, h};
  (void)vals;
  /* CGRect is 4 floats passed/returned as a 16-byte struct. */
  HostRect rect;
  rect.x = x + fbits(c->r[4]);
  rect.y = y + fbits(c->r[5]);
  rect.w = w;
  rect.h = h;
  if (out && gmem_valid(g_guest_mem, out, 16)) memcpy(g2h(g_guest_mem, out), &rect, 16);
  return out;
}

void iosrt_register_coregraphics(void) {
  /* Data constants. */
  static HostRect zero_rect;
  static HostPoint zero_point;
  gaddr rect = gmem_calloc(g_guest_mem, 1, sizeof(HostRect));
  gaddr point = gmem_calloc(g_guest_mem, 1, sizeof(HostPoint));
  (void)zero_rect;
  (void)zero_point;
  hle_register_data("CGRectZero", rect);
  hle_register_data("CGPointZero", point);

  hle_register("CGAffineTransformMakeRotation", (HleFn)cg_rot);
  hle_register("CGAffineTransformMakeScale", (HleFn)cg_scale);
  hle_register("CGAffineTransformMakeTranslation", (HleFn)cg_translate);
  hle_register("CGAffineTransformConcat", (HleFn)cg_concat);
  hle_register("CGAffineTransformRotate", (HleFn)cg_rotate);
  hle_register("CGBitmapContextCreate", (HleFn)cg_bitmap_ctx);
  hle_register("CGBitmapContextCreateImage", (HleFn)cg_ctx_image);
  hle_register("CGColorSpaceCreateDeviceRGB", (HleFn)cg_colorspace);
  hle_register("CGColorSpaceCreateDeviceGray", (HleFn)cg_colorspace);
  hle_register("CGColorSpaceRelease", (HleFn)cg_release_any);
  hle_register("CGContextRelease", (HleFn)cg_release_any);
  hle_register("CGImageRelease", (HleFn)cg_release_any);
  hle_register("CGContextSetRGBFillColor", (HleFn)cg_ctx_setrgb);
  hle_register("CGContextFillRect", (HleFn)cg_ctx_fillrect);
  hle_register("CGContextDrawImage", (HleFn)cg_ctx_drawimage);
  hle_register("CGContextDrawLinearGradient", (HleFn)cg_ctx_gradient);
  hle_register("CGContextScaleCTM", (HleFn)cg_ctx_scale);
  hle_register("CGContextTranslateCTM", (HleFn)cg_ctx_translate);
  hle_register("CGGradientCreateWithColorComponents", (HleFn)cg_gradient_create);
  hle_register("CGImageCreateWithMask", (HleFn)cg_image_mask);
  hle_register("CGImageGetWidth", (HleFn)cg_image_w);
  hle_register("CGImageGetHeight", (HleFn)cg_image_h);
  hle_register("CGImageGetColorSpace", (HleFn)cg_image_cs);
  hle_register("CGRectOffset", (HleFn)cg_rect_offset);
  LOGI(TAG, "CoreGraphics registered");
}
