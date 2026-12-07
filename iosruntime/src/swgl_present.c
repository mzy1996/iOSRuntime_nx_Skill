/**
 * @file swgl_present.c
 * @brief Default framebuffer, OES framebuffer/renderbuffer objects and present.
 *
 * The renderer supports two ways of reaching the screen, matching how an EAGL
 * application is likely to be emulated:
 *
 *   - It draws to framebuffer 0, whose colour buffer is the "default" buffer
 *     returned by swgl_color_buffer().
 *   - It creates a colour renderbuffer for the CAEAGLLayer drawable
 *     (renderbufferStorage:fromDrawable:) and attaches it to an FBO. In that
 *     case the FBO's colour renderbuffer is presented.
 *
 * swgl_present() therefore presents the drawable-like target: framebuffer 0, or
 * the currently bound FBO when its colour attachment is a renderbuffer (render
 * to texture targets are textures, never the drawable).
 */
#include "iosrt/swgl_internal.h"
#include <stdio.h>
#include <stdlib.h>

unsigned g_swgl_present_count;
extern GuestMem *g_guest_mem;
#include "iosrt/platform.h"
#include "iosrt/log.h"

#include <stdlib.h>

#define TAG "swgl"

static SwglFbo g_fbos[SWGL_MAX_FRAMEBUFFERS];
static SwglRbo g_rbos[SWGL_MAX_RENDERBUFFERS];
static GLuint next_fbo_id = 1;
static GLuint next_rbo_id = 1;

/* ------------------------------------------------------------- object table */
SwglFbo *swgl_fbo_get(GLuint id) {
  if (!id) return NULL;
  for (int i = 0; i < SWGL_MAX_FRAMEBUFFERS; i++)
    if (g_fbos[i].used && g_fbos[i].id == id) return &g_fbos[i];
  return NULL;
}

SwglRbo *swgl_rbo_get(GLuint id) {
  if (!id) return NULL;
  for (int i = 0; i < SWGL_MAX_RENDERBUFFERS; i++)
    if (g_rbos[i].used && g_rbos[i].id == id) return &g_rbos[i];
  return NULL;
}

static SwglFbo *fbo_new(void) {
  for (int i = 0; i < SWGL_MAX_FRAMEBUFFERS; i++) {
    if (!g_fbos[i].used) {
      memset(&g_fbos[i], 0, sizeof(g_fbos[i]));
      g_fbos[i].used = true;
      g_fbos[i].id = next_fbo_id++;
      if (next_fbo_id == 0) next_fbo_id = 1;
      return &g_fbos[i];
    }
  }
  return NULL;
}

static SwglRbo *rbo_new(void) {
  for (int i = 0; i < SWGL_MAX_RENDERBUFFERS; i++) {
    if (!g_rbos[i].used) {
      memset(&g_rbos[i], 0, sizeof(g_rbos[i]));
      g_rbos[i].used = true;
      g_rbos[i].id = next_rbo_id++;
      if (next_rbo_id == 0) next_rbo_id = 1;
      return &g_rbos[i];
    }
  }
  return NULL;
}

void swgl_fbo_texture_deleted(GLuint id) {
  bool touched = false;
  for (int i = 0; i < SWGL_MAX_FRAMEBUFFERS; i++) {
    SwglFbo *fb = &g_fbos[i];
    if (!fb->used) continue;
    if (fb->color.type == 1 && fb->color.name == id) {
      fb->color.type = 0;
      fb->color.name = 0;
      touched = true;
    }
    if (fb->depth.type == 1 && fb->depth.name == id) {
      fb->depth.type = 0;
      fb->depth.name = 0;
      touched = true;
    }
    if (fb->stencil.type == 1 && fb->stencil.name == id) {
      fb->stencil.type = 0;
      fb->stencil.name = 0;
      touched = true;
    }
  }
  if (touched && g_gl.cur_fbo) swgl_target_refresh();
}

void swgl_fbo_renderbuffer_deleted(GLuint id) {
  bool touched = false;
  for (int i = 0; i < SWGL_MAX_FRAMEBUFFERS; i++) {
    SwglFbo *fb = &g_fbos[i];
    if (!fb->used) continue;
    if (fb->color.type == 2 && fb->color.name == id) {
      fb->color.type = 0;
      fb->color.name = 0;
      touched = true;
    }
    if (fb->depth.type == 2 && fb->depth.name == id) {
      fb->depth.type = 0;
      fb->depth.name = 0;
      touched = true;
    }
    if (fb->stencil.type == 2 && fb->stencil.name == id) {
      fb->stencil.type = 0;
      fb->stencil.name = 0;
      touched = true;
    }
  }
  if (touched && g_gl.cur_fbo) swgl_target_refresh();
}

bool swgl_fbo_uses_texture(GLuint fbo_id, GLuint tex_id) {
  SwglFbo *fb = swgl_fbo_get(fbo_id);
  if (!fb) return false;
  return (fb->color.type == 1 && fb->color.name == tex_id) ||
         (fb->depth.type == 1 && fb->depth.name == tex_id) ||
         (fb->stencil.type == 1 && fb->stencil.name == tex_id);
}

/* --------------------------------------------------------------- targets */
static void free_owned(SwglFbo *fb) {
  free(fb->owned_depth);
  free(fb->owned_stencil);
  fb->owned_depth = NULL;
  fb->owned_stencil = NULL;
  fb->owned_w = fb->owned_h = 0;
}

static bool ensure_owned(SwglFbo *fb, int w, int h) {
  if (w <= 0 || h <= 0) return false;
  if (fb->owned_depth && fb->owned_w == w && fb->owned_h == h) return true;
  free_owned(fb);
  size_t n = (size_t)w * (size_t)h;
  fb->owned_depth = (float *)malloc(n * sizeof(float));
  fb->owned_stencil = (uint8_t *)calloc(n, 1);
  if (!fb->owned_depth || !fb->owned_stencil) {
    free_owned(fb);
    return false;
  }
  for (size_t i = 0; i < n; i++) fb->owned_depth[i] = 1.0f;
  fb->owned_w = w;
  fb->owned_h = h;
  return true;
}

static void target_default(void) {
  g_gl.target.color = g_gl.default_color;
  g_gl.target.depth = g_gl.default_depth;
  g_gl.target.stencil = g_gl.default_stencil;
  g_gl.target.w = g_gl.width;
  g_gl.target.h = g_gl.height;
}

void swgl_target_refresh(void) {
  if (g_gl.cur_fbo == 0) {
    target_default();
    return;
  }
  SwglFbo *fb = swgl_fbo_get(g_gl.cur_fbo);
  if (!fb) {
    target_default();
    return;
  }

  uint32_t *color = NULL;
  float *depth = NULL;
  uint8_t *stencil = NULL;
  int w = 0, h = 0;

  if (fb->color.type == 1) {
    SwglTexture *t = swgl_tex_get(fb->color.name);
    if (t) {
      int lv = fb->color.level;
      if (lv >= 0 && lv < SWGL_MAX_MIP_LEVELS && t->level[lv].pixels) {
        color = t->level[lv].pixels;
        w = t->level[lv].w;
        h = t->level[lv].h;
        /* The rasteriser stores scanlines top-down (so the drawable can be
         * presented directly). A texture sampled with v=0 must read the
         * framebuffer's bottom row, so remember to flip V when sampling. */
        t->flip_v = true;
      }
    }
  } else if (fb->color.type == 2) {
    SwglRbo *rb = swgl_rbo_get(fb->color.name);
    if (rb && rb->color) {
      color = rb->color;
      w = rb->w;
      h = rb->h;
    }
  }

  if (!color || w <= 0 || h <= 0) {
    /* Incomplete draw framebuffer: fall back to the drawable. */
    target_default();
    return;
  }

  if (fb->depth.type == 2) {
    SwglRbo *rb = swgl_rbo_get(fb->depth.name);
    if (rb && rb->depth) depth = rb->depth;
  }
  if (!depth) {
    if (ensure_owned(fb, w, h)) depth = fb->owned_depth;
  }

  if (fb->stencil.type == 2) {
    SwglRbo *rb = swgl_rbo_get(fb->stencil.name);
    if (rb && rb->stencil) stencil = rb->stencil;
  }
  if (!stencil && fb->owned_stencil) stencil = fb->owned_stencil;
  if (!stencil) {
    /* A depth renderbuffer may also own stencil data (packed formats). */
    if (fb->depth.type == 2) {
      SwglRbo *rb = swgl_rbo_get(fb->depth.name);
      if (rb && rb->stencil) stencil = rb->stencil;
    }
  }

  g_gl.target.color = color;
  g_gl.target.depth = depth;
  g_gl.target.stencil = stencil;
  g_gl.target.w = w;
  g_gl.target.h = h;
}

SwglTarget *swgl_target(void) {
  if (!g_gl.target.color) swgl_target_refresh();
  return &g_gl.target;
}

/* ------------------------------------------------------------ FBO entry points */
void swgl_gl_gen_framebuffers(GLsizei n, gaddr out) {
  GuestMem *m = swgl_mem();
  if (n < 0) { swgl_set_error(GL_INVALID_VALUE); return; }
  if (n == 0) return;
  if (!gmem_valid(m, out, (size_t)n * 4)) { swgl_set_error(GL_INVALID_VALUE); return; }
  for (GLsizei i = 0; i < n; i++) {
    SwglFbo *fb = fbo_new();
    uint32_t id = fb ? fb->id : 0;
    memcpy(m->arena + out + (gaddr)i * 4, &id, 4);
  }
}

void swgl_gl_delete_framebuffers(GLsizei n, gaddr names) {
  GuestMem *m = swgl_mem();
  if (n < 0) { swgl_set_error(GL_INVALID_VALUE); return; }
  if (n == 0) return;
  if (!gmem_valid(m, names, (size_t)n * 4)) { swgl_set_error(GL_INVALID_VALUE); return; }
  for (GLsizei i = 0; i < n; i++) {
    GLuint id;
    memcpy(&id, m->arena + names + (gaddr)i * 4, 4);
    SwglFbo *fb = swgl_fbo_get(id);
    if (!fb) continue;
    free_owned(fb);
    memcpy(&id, &fb->id, 4);
    memset(fb, 0, sizeof(*fb));
    if (g_gl.cur_fbo == id) {
      g_gl.cur_fbo = 0;
      swgl_target_refresh();
    }
  }
}

void swgl_gl_bind_framebuffer(GLenum target, GLuint id) {
  if (target != GL_FRAMEBUFFER_OES) { swgl_set_error(GL_INVALID_ENUM); return; }
  if (id != 0 && !swgl_fbo_get(id)) { swgl_set_error(GL_INVALID_OPERATION); return; }
  if (g_gl.cur_fbo != id) {
    g_gl.cur_fbo = id;
    g_gl.stats.fbo_switches++;
  }
  swgl_target_refresh();
}

static SwglAttachment *attachment_slot(SwglFbo *fb, GLenum attachment) {
  switch (attachment) {
    case GL_COLOR_ATTACHMENT0_OES: return &fb->color;
    case GL_DEPTH_ATTACHMENT_OES: return &fb->depth;
    case GL_STENCIL_ATTACHMENT_OES: return &fb->stencil;
    default: return NULL;
  }
}

void swgl_gl_framebuffer_texture_2d(GLenum target, GLenum attachment,
                                    GLenum textarget, GLuint texture, GLint level) {
  if (target != GL_FRAMEBUFFER_OES) { swgl_set_error(GL_INVALID_ENUM); return; }
  SwglFbo *fb = swgl_fbo_get(g_gl.cur_fbo);
  if (!fb) { swgl_set_error(GL_INVALID_OPERATION); return; }
  SwglAttachment *a = attachment_slot(fb, attachment);
  if (!a) { swgl_set_error(GL_INVALID_ENUM); return; }
  if (textarget != GL_TEXTURE_2D) { swgl_set_error(GL_INVALID_ENUM); return; }
  if (texture != 0) {
    if (!swgl_tex_get(texture)) { swgl_set_error(GL_INVALID_OPERATION); return; }
    if (level < 0 || level >= SWGL_MAX_MIP_LEVELS) {
      swgl_set_error(GL_INVALID_VALUE);
      return;
    }
  }
  a->type = texture ? 1 : 0;
  a->name = texture;
  a->level = level;
  swgl_target_refresh();
}

void swgl_gl_framebuffer_renderbuffer(GLenum target, GLenum attachment,
                                      GLenum rbtarget, GLuint rb) {
  if (target != GL_FRAMEBUFFER_OES) { swgl_set_error(GL_INVALID_ENUM); return; }
  SwglFbo *fb = swgl_fbo_get(g_gl.cur_fbo);
  if (!fb) { swgl_set_error(GL_INVALID_OPERATION); return; }
  SwglAttachment *a = attachment_slot(fb, attachment);
  if (!a) { swgl_set_error(GL_INVALID_ENUM); return; }
  if (rbtarget != GL_RENDERBUFFER_OES) { swgl_set_error(GL_INVALID_ENUM); return; }
  if (rb != 0 && !swgl_rbo_get(rb)) { swgl_set_error(GL_INVALID_OPERATION); return; }
  a->type = rb ? 2 : 0;
  a->name = rb;
  a->level = 0;
  swgl_target_refresh();
}

GLenum swgl_gl_check_framebuffer_status(GLenum target) {
  if (target != GL_FRAMEBUFFER_OES) { swgl_set_error(GL_INVALID_ENUM); return 0; }
  if (g_gl.cur_fbo == 0) return GL_FRAMEBUFFER_COMPLETE_OES;
  SwglFbo *fb = swgl_fbo_get(g_gl.cur_fbo);
  if (!fb) return GL_FRAMEBUFFER_UNSUPPORTED_OES;
  if (fb->color.type == 0) return GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT_OES;

  int cw = 0, ch = 0;
  if (fb->color.type == 1) {
    SwglTexture *t = swgl_tex_get(fb->color.name);
    if (!t || fb->color.level < 0 || fb->color.level >= SWGL_MAX_MIP_LEVELS)
      return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_OES;
    if (!t->level[fb->color.level].pixels) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_OES;
    cw = t->level[fb->color.level].w;
    ch = t->level[fb->color.level].h;
  } else {
    SwglRbo *rb = swgl_rbo_get(fb->color.name);
    if (!rb || !rb->color) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_OES;
    cw = rb->w;
    ch = rb->h;
  }
  if (cw <= 0 || ch <= 0) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_OES;

  if (fb->depth.type == 1) {
    SwglTexture *t = swgl_tex_get(fb->depth.name);
    if (!t || fb->depth.level < 0 || fb->depth.level >= SWGL_MAX_MIP_LEVELS)
      return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_OES;
    if (!t->level[fb->depth.level].pixels) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_OES;
  } else if (fb->depth.type == 2) {
    SwglRbo *rb = swgl_rbo_get(fb->depth.name);
    if (!rb) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_OES;
    if (rb->w != cw || rb->h != ch) return GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS_OES;
  }
  if (fb->stencil.type == 2) {
    SwglRbo *rb = swgl_rbo_get(fb->stencil.name);
    if (!rb) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_OES;
    if (rb->w != cw || rb->h != ch) return GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS_OES;
  }
  return GL_FRAMEBUFFER_COMPLETE_OES;
}

void swgl_gl_get_framebuffer_attachment_parameteriv(GLenum target, GLenum attachment,
                                                    GLenum pname, gaddr out) {
  if (target != GL_FRAMEBUFFER_OES) { swgl_set_error(GL_INVALID_ENUM); return; }
  SwglFbo *fb = swgl_fbo_get(g_gl.cur_fbo);
  GLint v = 0;
  GLenum objtype = 0;
  if (fb) {
    SwglAttachment *a = attachment_slot(fb, attachment);
    if (a) {
      switch (pname) {
        case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_OES:
          objtype = (a->type == 1) ? GL_TEXTURE : (a->type == 2 ? GL_RENDERBUFFER_OES : 0);
          v = (GLint)objtype;
          break;
        case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_OES:
          v = (GLint)a->name;
          break;
        case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL_OES:
          v = a->level;
          break;
        case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE_OES:
          v = 0;
          break;
        default: swgl_set_error(GL_INVALID_ENUM); return;
      }
    }
  }
  GuestMem *m = swgl_mem();
  if (!gmem_valid(m, out, 4)) { swgl_set_error(GL_INVALID_VALUE); return; }
  memcpy(m->arena + out, &v, 4);
}

/* ----------------------------------------------------- renderbuffer objects */
void swgl_gl_gen_renderbuffers(GLsizei n, gaddr out) {
  GuestMem *m = swgl_mem();
  if (n < 0) { swgl_set_error(GL_INVALID_VALUE); return; }
  if (n == 0) return;
  if (!gmem_valid(m, out, (size_t)n * 4)) { swgl_set_error(GL_INVALID_VALUE); return; }
  for (GLsizei i = 0; i < n; i++) {
    SwglRbo *rb = rbo_new();
    uint32_t id = rb ? rb->id : 0;
    memcpy(m->arena + out + (gaddr)i * 4, &id, 4);
  }
}

void swgl_gl_delete_renderbuffers(GLsizei n, gaddr names) {
  GuestMem *m = swgl_mem();
  if (n < 0) { swgl_set_error(GL_INVALID_VALUE); return; }
  if (n == 0) return;
  if (!gmem_valid(m, names, (size_t)n * 4)) { swgl_set_error(GL_INVALID_VALUE); return; }
  for (GLsizei i = 0; i < n; i++) {
    GLuint id;
    memcpy(&id, m->arena + names + (gaddr)i * 4, 4);
    SwglRbo *rb = swgl_rbo_get(id);
    if (!rb) continue;
    free(rb->color);
    free(rb->depth);
    free(rb->stencil);
    memset(rb, 0, sizeof(*rb));
    if (g_gl.cur_rbo == id) g_gl.cur_rbo = 0;
    swgl_fbo_renderbuffer_deleted(id);
  }
  if (g_gl.cur_fbo) swgl_target_refresh();
}

void swgl_gl_bind_renderbuffer(GLenum target, GLuint id) {
  if (target != GL_RENDERBUFFER_OES) { swgl_set_error(GL_INVALID_ENUM); return; }
  if (id != 0 && !swgl_rbo_get(id)) { swgl_set_error(GL_INVALID_OPERATION); return; }
  g_gl.cur_rbo = id;
}

static bool format_is_depth(GLenum f) {
  return f == GL_DEPTH_COMPONENT16_OES || f == GL_DEPTH_COMPONENT24_OES ||
         f == GL_DEPTH_COMPONENT32_OES || f == GL_DEPTH_COMPONENT;
}
static bool format_is_stencil(GLenum f) {
  return f == GL_STENCIL_INDEX8_OES || f == GL_STENCIL_INDEX;
}
static bool format_is_packed_depth_stencil(GLenum f) {
  return f == GL_DEPTH24_STENCIL8_OES;
}

void swgl_gl_renderbuffer_storage(GLenum target, GLenum internalformat,
                                  GLsizei width, GLsizei height) {
  if (target != GL_RENDERBUFFER_OES) { swgl_set_error(GL_INVALID_ENUM); return; }
  {
    static int trace = -1;
    if (trace < 0) trace = getenv("ZI_TRACE_GL") ? 1 : 0;
    if (trace) LOGI(TAG, "glRenderbufferStorageOES(%04x, fmt=%04x, %dx%d)", target, internalformat,
                    width, height);
  }
  SwglRbo *rb = swgl_rbo_get(g_gl.cur_rbo);
  if (!rb) { swgl_set_error(GL_INVALID_OPERATION); return; }
  if (width <= 0 || height <= 0 || width > SWGL_MAX_TEXTURE_SIZE ||
      height > SWGL_MAX_TEXTURE_SIZE) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  free(rb->color);
  free(rb->depth);
  free(rb->stencil);
  rb->color = NULL;
  rb->depth = NULL;
  rb->stencil = NULL;
  rb->w = width;
  rb->h = height;
  rb->format = internalformat;
  size_t n = (size_t)width * (size_t)height;
  bool ok = true;
  if (format_is_packed_depth_stencil(internalformat)) {
    rb->depth = (float *)malloc(n * sizeof(float));
    rb->stencil = (uint8_t *)calloc(n, 1);
    ok = rb->depth && rb->stencil;
    if (ok) for (size_t i = 0; i < n; i++) rb->depth[i] = 1.0f;
  } else if (format_is_depth(internalformat)) {
    rb->depth = (float *)malloc(n * sizeof(float));
    ok = rb->depth != NULL;
    if (ok) for (size_t i = 0; i < n; i++) rb->depth[i] = 1.0f;
  } else if (format_is_stencil(internalformat)) {
    rb->stencil = (uint8_t *)calloc(n, 1);
    ok = rb->stencil != NULL;
  } else {
    /* Every colour format (RGBA4, RGB5_A1, RGB565, RGBA8, ...) is stored
     * expanded to RGBA8888 so it can be sampled and blitted directly. */
    rb->color = (uint32_t *)calloc(n, sizeof(uint32_t));
    ok = rb->color != NULL;
  }
  if (!ok) {
    swgl_set_error(GL_OUT_OF_MEMORY);
    return;
  }
  if (g_gl.cur_fbo) swgl_target_refresh();
}

void swgl_gl_get_renderbuffer_parameteriv(GLenum target, GLenum pname, gaddr out) {
  if (target != GL_RENDERBUFFER_OES) { swgl_set_error(GL_INVALID_ENUM); return; }
  SwglRbo *rb = swgl_rbo_get(g_gl.cur_rbo);
  GLint v[4] = {0, 0, 0, 0};
  int n = 1;
  if (rb) {
    switch (pname) {
      case GL_RENDERBUFFER_WIDTH_OES: v[0] = rb->w; break;
      case GL_RENDERBUFFER_HEIGHT_OES: v[0] = rb->h; break;
      case GL_RENDERBUFFER_INTERNAL_FORMAT_OES: v[0] = (GLint)rb->format; break;
      case GL_RENDERBUFFER_RED_SIZE_OES:
      case GL_RENDERBUFFER_GREEN_SIZE_OES:
      case GL_RENDERBUFFER_BLUE_SIZE_OES:
        v[0] = rb->color ? 8 : 0;
        break;
      case GL_RENDERBUFFER_ALPHA_SIZE_OES: v[0] = rb->color ? 8 : 0; break;
      case GL_RENDERBUFFER_DEPTH_SIZE_OES: v[0] = rb->depth ? 24 : 0; break;
      case GL_RENDERBUFFER_STENCIL_SIZE_OES: v[0] = rb->stencil ? 8 : 0; break;
      default: swgl_set_error(GL_INVALID_ENUM); return;
    }
  }
  GuestMem *m = swgl_mem();
  if (!gmem_valid(m, out, (size_t)n * 4)) { swgl_set_error(GL_INVALID_VALUE); return; }
  memcpy(m->arena + out, v, (size_t)n * 4);
}

/* ---------------------------------------------------------------- readpixels */
void swgl_gl_read_pixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format,
                         GLenum type, gaddr pixels) {
  if (w < 0 || h < 0) { swgl_set_error(GL_INVALID_VALUE); return; }
  if (w == 0 || h == 0) return;
  if (!pixels) { swgl_set_error(GL_INVALID_VALUE); return; }
  if (type != GL_UNSIGNED_BYTE || (format != GL_RGBA && format != GL_RGB)) {
    swgl_set_error(GL_INVALID_ENUM);
    return;
  }
  SwglTarget *t = swgl_target();
  if (!t || !t->color) { swgl_set_error(GL_INVALID_OPERATION); return; }
  int comps = (format == GL_RGBA) ? 4 : 3;
  int row_bytes = w * comps;
  int stride = (row_bytes + g_gl.pack_alignment - 1) & ~(g_gl.pack_alignment - 1);
  GuestMem *m = swgl_mem();
  if (!gmem_valid(m, pixels, (size_t)stride * (size_t)(h - 1) + (size_t)row_bytes)) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  uint8_t *dst = m->arena + pixels;
  for (int row = 0; row < h; row++) {
    int sy = t->h - (y + row) - 1;
    uint8_t *outrow = dst + (size_t)row * stride;
    for (int col = 0; col < w; col++) {
      int sx = x + col;
      uint32_t px = 0;
      if (sx >= 0 && sx < t->w && sy >= 0 && sy < t->h)
        px = t->color[(size_t)sy * t->w + sx];
      outrow[col * comps + 0] = (uint8_t)(px & 0xFF);
      outrow[col * comps + 1] = (uint8_t)((px >> 8) & 0xFF);
      outrow[col * comps + 2] = (uint8_t)((px >> 16) & 0xFF);
      if (comps == 4) outrow[col * comps + 3] = (uint8_t)((px >> 24) & 0xFF);
    }
  }
}

/* -------------------------------------------------------------- lifecycle */
bool swgl_init(int width, int height) {
  if (g_gl.inited) swgl_shutdown();
  if (width <= 0) width = 1024;
  if (height <= 0) height = 768;
  if (width > SWGL_MAX_TEXTURE_SIZE) width = SWGL_MAX_TEXTURE_SIZE;
  if (height > SWGL_MAX_TEXTURE_SIZE) height = SWGL_MAX_TEXTURE_SIZE;

  swgl_state_defaults();
  memset(g_fbos, 0, sizeof(g_fbos));
  memset(g_rbos, 0, sizeof(g_rbos));
  next_fbo_id = 1;
  next_rbo_id = 1;

  g_gl.width = width;
  g_gl.height = height;

  size_t n = (size_t)width * (size_t)height;
  g_gl.default_color = (uint32_t *)calloc(n, sizeof(uint32_t));
  g_gl.default_depth = (float *)malloc(n * sizeof(float));
  g_gl.default_stencil = (uint8_t *)calloc(n, 1);
  if (!g_gl.default_color || !g_gl.default_depth || !g_gl.default_stencil) {
    free(g_gl.default_color);
    free(g_gl.default_depth);
    free(g_gl.default_stencil);
    g_gl.default_color = NULL;
    g_gl.default_depth = NULL;
    g_gl.default_stencil = NULL;
    return false;
  }
  for (size_t i = 0; i < n; i++) g_gl.default_depth[i] = 1.0f;

  g_gl.viewport[0] = 0;
  g_gl.viewport[1] = 0;
  g_gl.viewport[2] = width;
  g_gl.viewport[3] = height;
  g_gl.scissor[0] = 0;
  g_gl.scissor[1] = 0;
  g_gl.scissor[2] = width;
  g_gl.scissor[3] = height;

  swgl_tex_init();
  g_gl.cur_fbo = 0;
  g_gl.cur_rbo = 0;
  swgl_target_refresh();

  g_gl.inited = true;
  g_gl.frame_start_us = plat_time_us();
  g_gl.stats.last_frame_ms = 0.0;
  return true;
}

void swgl_shutdown(void) {
  if (!g_gl.inited) return;
  swgl_tex_shutdown();
  for (int i = 0; i < SWGL_MAX_FRAMEBUFFERS; i++) {
    if (g_fbos[i].used) {
      free(g_fbos[i].owned_depth);
      free(g_fbos[i].owned_stencil);
    }
  }
  memset(g_fbos, 0, sizeof(g_fbos));
  for (int i = 0; i < SWGL_MAX_RENDERBUFFERS; i++) {
    if (g_rbos[i].used) {
      free(g_rbos[i].color);
      free(g_rbos[i].depth);
      free(g_rbos[i].stencil);
    }
  }
  memset(g_rbos, 0, sizeof(g_rbos));
  free(g_gl.default_color);
  free(g_gl.default_depth);
  free(g_gl.default_stencil);
  memset(&g_gl, 0, sizeof(g_gl));
}

/* ---------------------------------------------------------------- present */
bool swgl_present(void) {
  if (!g_gl.inited) return false;

  uint64_t now = plat_time_us();
  double ms = (double)(now - g_gl.frame_start_us) / 1000.0;
  g_gl.frame_start_us = now;
  g_gl.stats.last_frame_ms = ms;

  const uint32_t *pixels = g_gl.default_color;
  int w = g_gl.width, h = g_gl.height;

  if (g_gl.cur_fbo != 0) {
    SwglFbo *fb = swgl_fbo_get(g_gl.cur_fbo);
    if (fb && fb->color.type == 2 && g_gl.target.color) {
      pixels = g_gl.target.color;
      w = g_gl.target.w;
      h = g_gl.target.h;
    }
  }
  if (!pixels || w <= 0 || h <= 0) return false;
  {
    static unsigned presents;
    presents++;
    g_swgl_present_count = presents;
    /* ZI_PRESENT_DUMP=<n>: dump the guest PC history at the n-th present, so
     * the call path of a specific frame can be inspected offline. */
    {
      static long dump_at = -2;
      if (dump_at == -2) {
        const char *e = getenv("ZI_PRESENT_DUMP");
        dump_at = e ? strtol(e, NULL, 0) : -1;
      }
      /* ZI_DUMP_AT="present:addr:len:path;..." dumps guest memory at a frame. */
      {
        static int init;
        static long p_at[8]; static gaddr p_addr[8]; static long p_len[8]; static char p_path[8][256];
        static int p_n;
        if (!init) {
          init = 1;
          const char *e = getenv("ZI_DUMP_AT");
          while (e && *e && p_n < 8) {
            long at = strtol(e, (char **)&e, 0);
            if (*e == ':') e++;
            unsigned long ad = strtoul(e, (char **)&e, 0);
            if (*e == ':') e++;
            long ln = strtol(e, (char **)&e, 0);
            if (*e == ':') e++;
            const char *st = e;
            while (*e && *e != ';') e++;
            size_t n = (size_t)(e - st);
            if (n > 255) n = 255;
            memcpy(p_path[p_n], st, n);
            p_path[p_n][n] = 0;
            p_at[p_n] = at; p_addr[p_n] = ad; p_len[p_n] = ln;
            p_n++;
            if (*e == ';') e++;
          }
        }
        for (int k = 0; k < p_n; k++) {
          if ((long)presents == p_at[k]) {
            FILE *df = fopen(p_path[k], "wb");
            if (df && g_guest_mem && p_addr[k] + p_len[k] <= g_guest_mem->size) {
              fwrite(g_guest_mem->arena + p_addr[k], 1, (size_t)p_len[k], df);
              LOGI("gl", "present #%u: dumped %ld bytes at %08x to %s", presents, p_len[k],
                   p_addr[k], p_path[k]);
            }
            if (df) fclose(df);
          }
        }
      }
      /* ZI_SCAN_VT="present:vtable:path;..." scans the guest heap for objects
       * whose first word is the given vtable and dumps them (address + 0x80
       * bytes).  Used to find the moving touch-screen object. */
      {
        static int init;
        static long s_at[4]; static gaddr s_vt[4]; static char s_path[4][256]; static int s_n;
        if (!init) {
          init = 1;
          const char *e = getenv("ZI_SCAN_VT");
          while (e && *e && s_n < 4) {
            long at = strtol(e, (char **)&e, 0);
            if (*e == ':') e++;
            bool range = (*e == 'r' || *e == 'R');
            if (range) e++;
            unsigned long vt = strtoul(e, (char **)&e, 16);
            if (range) vt |= 0x80000000ul;
            if (*e == ':') e++;
            const char *st = e;
            while (*e && *e != ';') e++;
            size_t n = (size_t)(e - st);
            if (n > 255) n = 255;
            memcpy(s_path[s_n], st, n);
            s_path[s_n][n] = 0;
            s_at[s_n] = at; s_vt[s_n] = vt;
            s_n++;
            if (*e == ';') e++;
          }
        }
        for (int k = 0; k < s_n; k++) {
          if ((long)presents != s_at[k] || !g_guest_mem) continue;
          FILE *df = fopen(s_path[k], "wb");
          if (!df) continue;
          gaddr hits[8]; int nh = 0;
          uint32_t *arena = (uint32_t *)g_guest_mem->arena;
          size_t words = g_guest_mem->size / 4;
          LOGI("gl", "scan: arena=%p size=%zx first=%08x words=%zx", (void *)arena,
               g_guest_mem->size, words ? arena[0] : 0, words);
          LOGI("gl", "scan: guest 0x1000 = %08x, 0x1000000 = %08x", arena[0x400], arena[0x400000]);
          uint32_t want = s_vt[k], want_hi = 0;
          if (want & 0x80000000u) { /* range scan: |base */
            want &= 0x7FFFFFFFu;
            want_hi = want + 0x800u;
            LOGI("gl", "scan: range %08x..%08x", want, want_hi);
          }
          for (size_t i = 0x1000000u / 4; i < words && nh < 8; i++) {
            uint32_t v = arena[i];
            if (want_hi ? (v >= want && v < want_hi) : (v == want)) {
              gaddr a = (gaddr)i * 4;
              hits[nh++] = a;
            }
          }
          for (int h = 0; h < nh; h++) {
            uint32_t addr = hits[h];
            fwrite(&addr, 4, 1, df);
            fwrite(g_guest_mem->arena + addr, 1, 0x80, df);
            /* CFont (vtable address point 0x5a61a0): dump the character
             * table (count at +0x18, wchar array at +0x1c). */
            if (s_vt[k] == 0x5a61a0 && addr + 0x24 <= g_guest_mem->size) {
              uint32_t n = 0, arr = 0;
              memcpy(&n, g_guest_mem->arena + addr + 0x18, 4);
              memcpy(&arr, g_guest_mem->arena + addr + 0x1c, 4);
              uint32_t marker = 0xFFFFFFF2u;
              fwrite(&marker, 4, 1, df);
              fwrite(&n, 4, 1, df);
              if (arr && n < 8192 && arr + n * 4 <= g_guest_mem->size)
                fwrite(g_guest_mem->arena + arr, 4, n, df);
              /* Dump the module entries for glyph 1 and glyph 945 (the CJK
               * index used by the captions) for both possible entry sizes. */
              {
                uint32_t spr0 = 0;
                memcpy(&spr0, g_guest_mem->arena + addr + 0x14, 4);
                if (spr0 && spr0 + 0x64 <= g_guest_mem->size) {
                  uint32_t base44 = 0, flags60 = 0;
                  memcpy(&base44, g_guest_mem->arena + spr0 + 0x44, 4);
                  memcpy(&flags60, g_guest_mem->arena + spr0 + 0x60, 4);
                  uint32_t marker = 0xFFFFFFF4u;
                  fwrite(&marker, 4, 1, df);
                  fwrite(&base44, 4, 1, df);
                  fwrite(&flags60, 4, 1, df);
                  uint32_t idxs[2] = {1u, 945u};
                  for (int ii = 0; ii < 2; ii++) {
                    uint32_t off4 = base44 + idxs[ii] * 4;
                    uint32_t off7 = base44 + idxs[ii] * 7;
                    if (off4 + 14 <= g_guest_mem->size)
                      fwrite(g_guest_mem->arena + off4, 1, 14, df);
                    if (off7 + 14 <= g_guest_mem->size)
                      fwrite(g_guest_mem->arena + off7, 1, 14, df);
                  }
                }
              }
              /* Also dump the font's CSSprite ([font+0x14]) and its texture
               * pointers so a missing atlas is visible offline. */
              {
                uint32_t spr = 0;
                memcpy(&spr, g_guest_mem->arena + addr + 0x14, 4);
                uint32_t m3 = 0xFFFFFFF3u;
                fwrite(&m3, 4, 1, df);
                fwrite(&spr, 4, 1, df);
                if (spr && spr + 0x40 <= g_guest_mem->size)
                  fwrite(g_guest_mem->arena + spr, 1, 0x40, df);
              }
            }
            /* GS_NewMenu (vtable address point 0x5a5e0c): also dump the
             * IMenu at [obj+4] and its control array (menu+4, count at
             * menu+0xfe4). */
            if (s_vt[k] == 0x5a5e0c && addr + 8 <= g_guest_mem->size) {
              uint32_t menu = 0;
              memcpy(&menu, g_guest_mem->arena + addr + 4, 4);
              if (menu && menu + 0xfe8 < g_guest_mem->size) {
                uint32_t marker = 0xFFFFFFF1u;
                fwrite(&marker, 4, 1, df);
                fwrite(&menu, 4, 1, df);
                fwrite(g_guest_mem->arena + menu, 1, 0x40, df);
                uint32_t cnt = 0;
                memcpy(&cnt, g_guest_mem->arena + menu + 0xfe4, 4);
                if (cnt > 32) cnt = 32;
                for (uint32_t ci = 0; ci < cnt; ci++) {
                  uint32_t ctrl = 0;
                  memcpy(&ctrl, g_guest_mem->arena + menu + 4 + ci * 4, 4);
                  fwrite(&ctrl, 4, 1, df);
                  if (ctrl && ctrl + 0x40 <= g_guest_mem->size)
                    fwrite(g_guest_mem->arena + ctrl, 1, 0x40, df);
                  else {
                    char zero[0x40] = {0};
                    fwrite(zero, 1, 0x40, df);
                  }
                }
              }
            }
            /* TouchScreenBase keeps its touch map root at +0xc: dump the
             * first node too so its coordinates are visible offline. */
            if (addr + 0x20 < g_guest_mem->size) {
              uint32_t root = 0;
              memcpy(&root, g_guest_mem->arena + addr + 0xc, 4);
              if (root && root + 0x40 < g_guest_mem->size) {
                uint32_t marker = 0xFFFFFFF0u;
                fwrite(&marker, 4, 1, df);
                fwrite(&root, 4, 1, df);
                fwrite(g_guest_mem->arena + root, 1, 0x40, df);
              }
            }
          }
          fclose(df);
          LOGI("gl", "present #%u: scan vt %08x -> %d hits in %s", presents, s_vt[k], nh,
               s_path[k]);
        }
      }
      /* ZI_DUMP_ELEMS="present:path": dump CTouchElement::s_elementArray
       * (0x5de1ac: {data, ?, count}) and each element's first 0x40 bytes. */
      {
        static int einit; static long e_at; static char e_path[256];
        if (!einit) {
          einit = 1;
          const char *e = getenv("ZI_DUMP_ELEMS");
          if (e) {
            e_at = strtol(e, (char **)&e, 0);
            if (*e == ':') e++;
            snprintf(e_path, sizeof e_path, "%s", e);
          } else {
            e_at = -1;
          }
        }
        if (e_at > 0 && (long)presents == e_at && g_guest_mem) {
          uint32_t data = 0, count = 0;
          memcpy(&data, g_guest_mem->arena + 0x5de1ac, 4);
          memcpy(&count, g_guest_mem->arena + 0x5de1ac + 8, 4);
          FILE *df = fopen(e_path, "wb");
          if (df) {
            fwrite(&count, 4, 1, df);
            if (data && data + count * 4 <= g_guest_mem->size && count < 256) {
              for (uint32_t i = 0; i < count; i++) {
                uint32_t el = 0;
                memcpy(&el, g_guest_mem->arena + data + i * 4, 4);
                fwrite(&el, 4, 1, df);
                if (el && el + 0x40 <= g_guest_mem->size)
                  fwrite(g_guest_mem->arena + el, 1, 0x40, df);
                else {
                  char zero[0x40] = {0};
                  fwrite(zero, 1, 0x40, df);
                }
              }
            }
            fclose(df);
            LOGI("gl", "present #%u: dumped %u touch elements to %s", presents, count, e_path);
          }
        }
      }
      if (dump_at > 0 && (long)presents == dump_at) {
        extern void pc_history_dump(void);
        LOGI("gl", "present #%u: dumping guest PC history", presents);
        pc_history_dump();
      }
    }
    /* ZI_TRACE_MAT: log the projection matrix at a few presents, to compare a
     * bright frame with a black one. */
    {
      static int mmod = -1;
      if (mmod < 0) mmod = getenv("ZI_TRACE_MAT") ? 1 : 0;
      if (mmod && (presents == 60 || presents == 90 || presents == 120 ||
                   presents == 180)) {
        const float *pj = g_gl.proj.m[g_gl.proj.top];
        LOGI("gl", "proj #%u: %g %g %g %g | %g %g %g %g", presents, pj[0], pj[1], pj[2],
             pj[3], pj[4], pj[5], pj[6], pj[7]);
      }
    }
    /* ZI_TRACE_CENTRE: report the last triangle that covered the screen centre
     * during the frame that just finished. */
    {
      extern float g_ctr_r, g_ctr_g, g_ctr_b;
      extern int g_ctr_tex, g_ctr_have, g_ctr_count;
      extern float g_ctr_maxarea, g_ctr_a;
      static int cmod = -1;
      if (cmod < 0) cmod = getenv("ZI_TRACE_CENTRE") ? 1 : 0;
      if (cmod && g_ctr_have) {
        LOGW("gl", "centre last@%u rgba=(%g %g %g %g) tex=%d count=%d maxarea=%g", presents,
             g_ctr_r, g_ctr_g, g_ctr_b, g_ctr_a, g_ctr_tex, g_ctr_count, g_ctr_maxarea);
        g_ctr_have = 0;
        g_ctr_count = 0;
        g_ctr_maxarea = 0;
      }
    }
    /* ZI_TRACE_STATE=<present>: dump the state that can black out a frame. */
    {
      static long want = -2;
      if (want == -2) {
        const char *e = getenv("ZI_TRACE_STATE");
        want = e ? strtol(e, NULL, 0) : -1;
      }
      if (want >= 0 && ((long)presents == want || (long)presents == want + 40)) {
        LOGW("gl", "state@%u scissor=%d [%d,%d %d x %d] depth_mask=%d alpha_test=%d (ref=%g) "
             "color_mask=%d%d%d%d blend=%d tex=%d%d", presents, (int)g_gl.scissor_test,
             g_gl.scissor[0], g_gl.scissor[1], g_gl.scissor[2], g_gl.scissor[3],
             (int)g_gl.depth_mask, (int)g_gl.alpha_test, g_gl.alpha_ref,
             (int)g_gl.color_mask[0], (int)g_gl.color_mask[1], (int)g_gl.color_mask[2],
             (int)g_gl.color_mask[3], (int)g_gl.blend_enabled, (int)g_gl.tex_enabled[0],
             (int)g_gl.tex_enabled[1]);
        const float *mv = g_gl.mv.m[g_gl.mv.top];
        LOGW("gl", "modelview@%u: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", presents,
             mv[0], mv[1], mv[2], mv[3], mv[4], mv[5], mv[6], mv[7], mv[8], mv[9], mv[10], mv[11],
             mv[12], mv[13], mv[14], mv[15]);
      }
    }
    /* ZI_TRACE_TEXSET: track the distinct set of textures used per frame; a
     * change in the set around the transition points at the new layer. */
    {
      extern uint64_t g_frame_tex_mask_lo, g_frame_tex_mask_hi;
      static int tmod = -1;
      static uint64_t plo, phi;
      if (tmod < 0) tmod = getenv("ZI_TRACE_TEXSET") ? 1 : 0;
      if (tmod && (g_frame_tex_mask_lo != plo || g_frame_tex_mask_hi != phi)) {
        LOGW("gl", "texset@presents %u: lo=%016llx hi=%016llx", presents,
             (unsigned long long)g_frame_tex_mask_lo, (unsigned long long)g_frame_tex_mask_hi);
        plo = g_frame_tex_mask_lo;
        phi = g_frame_tex_mask_hi;
      }
      g_frame_tex_mask_lo = g_frame_tex_mask_hi = 0;
    }
    /* ZI_TRACE_BLACK: report when the presented image stops having any bright
     * pixels, together with the draw statistics of that frame. */
    {
      static int bmod = -1;
      static int was_bright = 1;
      if (bmod < 0) bmod = getenv("ZI_TRACE_BLACK") ? 1 : 0;
      if (bmod) {
        int bright = 0;
        for (int i = 0; i < w * h; i += 7) {
          uint32_t v = pixels[i];
          if ((v & 0xFF) > 40 || ((v >> 8) & 0xFF) > 40 || ((v >> 16) & 0xFF) > 40) bright++;
        }
        if (was_bright && bright == 0) {
          was_bright = 0;
          LOGW("gl", "first all-black present #%u draws=%llu tris=%llu", presents,
               (unsigned long long)g_gl.stats.draws, (unsigned long long)g_gl.stats.triangles);
        } else if (!was_bright && bright > 200) {
          was_bright = 1;
          LOGW("gl", "image bright again at present #%u", presents);
        }
      }
    }
    static int pmod = -1;
    if (pmod < 0) pmod = getenv("ZI_TRACE_GL") ? 1 : 0;
    if (pmod && (presents <= 5 || presents % 60 == 0)) {
      size_t sampled = 0, nonblack = 0;
      for (int i = 0; i < w * h; i += 13) {
        sampled++;
        if ((pixels[i] & 0x00FFFFFFu) != 0) nonblack++;
      }
      LOGI("gl", "present #%u %dx%d draws=%llu tris=%llu tex=%llu fbo=%u nonblack=%zu/%zu", presents, w, h,
           (unsigned long long)g_gl.stats.draws, (unsigned long long)g_gl.stats.triangles,
           (unsigned long long)g_gl.stats.texture_uploads, (unsigned)g_gl.cur_fbo, nonblack,
           sampled);
    }
  }
  /* Cutscene playback: if the media layer is showing a pre-decoded clip, blit
   * it over the frame the guest just drew. */
  {
    extern void media_overlay_tick(void);
    media_overlay_tick();
  }
  /* The iPad app renders into its native portrait drawable and lets the
   * compositor rotate it into the interface orientation; do the same here so
   * every platform backend receives an upright image. */
  {
    static int rotmode = -1;
    if (rotmode < 0) {
      const char *e = getenv("ZI_PRESENT_ROTATE");
      rotmode = e ? atoi(e) : g_iosrt.cfg.present_rotate;
      if (rotmode != 90 && rotmode != 180 && rotmode != 270) rotmode = 0;
    }
  if ((rotmode == 90 || rotmode == 180 || rotmode == 270) && w != h) {
    static uint32_t *rot;
    static size_t rot_cap;
    size_t need = (size_t)w * (size_t)h;
    if (rot_cap < need) {
      free(rot);
      rot = (uint32_t *)malloc(need * sizeof(uint32_t));
      rot_cap = rot ? need : 0;
    }
    if (rot) {
      int ow = rotmode == 180 ? w : h, oh = rotmode == 180 ? h : w;
      for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
          uint32_t px = pixels[(size_t)y * (size_t)w + (size_t)x];
          int dx, dy;
          if (rotmode == 90) {         /* clockwise */
            dx = h - 1 - y;
            dy = x;
          } else if (rotmode == 270) { /* counter-clockwise */
            dx = y;
            dy = w - 1 - x;
          } else {                     /* 180 */
            dx = w - 1 - x;
            dy = h - 1 - y;
          }
          if (g_iosrt.cfg.present_flip) dy = oh - 1 - dy;
          rot[(size_t)dy * (size_t)ow + (size_t)dx] = px;
        }
      }
      pixels = rot;
      w = ow;
      h = oh;
    }
  }
  }
  plat_present_rgba(pixels, w, h);
  return true;
}

const uint32_t *swgl_color_buffer(void) { return g_gl.default_color; }
int swgl_width(void) { return g_gl.width; }
int swgl_height(void) { return g_gl.height; }

void swgl_get_stats(SwglStats *out) {
  if (!out) return;
  *out = g_gl.stats;
  out->last_frame_ms = g_gl.stats.last_frame_ms;
}
