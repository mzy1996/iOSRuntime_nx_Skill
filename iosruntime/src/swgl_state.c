/**
 * @file swgl_state.c
 * @brief Software GLES1 context state: matrices, caps, lighting, fog, queries.
 *
 * Every entry point here is called by the thin HLE wrappers in swgl_imports.c
 * after argument marshalling. All state lives in the single g_gl context; the
 * guest is single threaded so no locking is needed.
 */
#include "iosrt/swgl_internal.h"
#include <stdio.h>
#include <stdlib.h>

#include <stdlib.h>

#define TAG "swgl"

SwglCtx g_gl;

/* ------------------------------------------------------------------ helpers */
static bool write_ints(gaddr addr, const GLint *src, int count) {
  GuestMem *m = swgl_mem();
  if (!gmem_valid(m, addr, (size_t)count * 4)) {
    swgl_set_error(GL_INVALID_VALUE);
    return false;
  }
  memcpy(m->arena + addr, src, (size_t)count * 4);
  return true;
}

static bool write_floats(gaddr addr, const float *src, int count) {
  GuestMem *m = swgl_mem();
  if (!gmem_valid(m, addr, (size_t)count * 4)) {
    swgl_set_error(GL_INVALID_VALUE);
    return false;
  }
  memcpy(m->arena + addr, src, (size_t)count * 4);
  return true;
}

static bool write_bytes(gaddr addr, const uint8_t *src, int count) {
  GuestMem *m = swgl_mem();
  if (!gmem_valid(m, addr, (size_t)count)) {
    swgl_set_error(GL_INVALID_VALUE);
    return false;
  }
  memcpy(m->arena + addr, src, (size_t)count);
  return true;
}

void swgl_set_error(GLenum err) {
  if (g_gl.error == GL_NO_ERROR) g_gl.error = err;
}

/* -------------------------------------------------------------- matrix math */
void swgl_mat_identity(float m[16]) {
  memset(m, 0, 16 * sizeof(float));
  m[0] = m[5] = m[10] = m[15] = 1.0f;
}

void swgl_mat_load(float dst[16], const float src[16]) {
  memcpy(dst, src, 16 * sizeof(float));
}

void swgl_mat_multiply(float out[16], const float a[16], const float b[16]) {
  float t[16];
  for (int c = 0; c < 4; c++) {
    for (int r = 0; r < 4; r++) {
      t[c * 4 + r] = a[r] * b[c * 4] + a[4 + r] * b[c * 4 + 1] +
                     a[8 + r] * b[c * 4 + 2] + a[12 + r] * b[c * 4 + 3];
    }
  }
  memcpy(out, t, sizeof(t));
}

void swgl_transform_point(const float m[16], const float p[4], float out[4]) {
  out[0] = m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12] * p[3];
  out[1] = m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13] * p[3];
  out[2] = m[2] * p[0] + m[6] * p[1] + m[10] * p[2] + m[14] * p[3];
  out[3] = m[3] * p[0] + m[7] * p[1] + m[11] * p[2] + m[15] * p[3];
}

void swgl_mat_translate(float m[16], float x, float y, float z) {
  float t[16];
  swgl_mat_identity(t);
  t[12] = x;
  t[13] = y;
  t[14] = z;
  swgl_mat_multiply(m, m, t);
}

void swgl_mat_scale(float m[16], float x, float y, float z) {
  float s[16];
  swgl_mat_identity(s);
  s[0] = x;
  s[5] = y;
  s[10] = z;
  swgl_mat_multiply(m, m, s);
}

void swgl_mat_rotate(float m[16], float angle_deg, float x, float y, float z) {
  float len = sqrtf(x * x + y * y + z * z);
  if (len < 1e-8f) return;
  x /= len;
  y /= len;
  z /= len;
  float a = angle_deg * (3.14159265358979323846f / 180.0f);
  float c = cosf(a), s = sinf(a);
  float ic = 1.0f - c;
  float r[16];
  swgl_mat_identity(r);
  r[0] = x * x * ic + c;
  r[1] = y * x * ic + z * s;
  r[2] = x * z * ic - y * s;
  r[4] = x * y * ic - z * s;
  r[5] = y * y * ic + c;
  r[6] = y * z * ic + x * s;
  r[8] = x * z * ic + y * s;
  r[9] = y * z * ic - x * s;
  r[10] = z * z * ic + c;
  swgl_mat_multiply(m, m, r);
}

void swgl_mat_frustum(float m[16], float l, float r, float b, float t, float n, float f) {
  float q[16];
  memset(q, 0, sizeof(q));
  q[0] = 2.0f * n / (r - l);
  q[4] = 0.0f;
  q[8] = (r + l) / (r - l);
  q[12] = 0.0f;

  q[5] = 2.0f * n / (t - b);
  q[9] = (t + b) / (t - b);
  q[13] = 0.0f;

  q[10] = -(f + n) / (f - n);
  q[14] = -2.0f * f * n / (f - n);

  q[11] = -1.0f;
  q[15] = 0.0f;
  swgl_mat_multiply(m, m, q);
}

void swgl_mat_ortho(float m[16], float l, float r, float b, float t, float n, float f) {
  float q[16];
  memset(q, 0, sizeof(q));
  q[0] = 2.0f / (r - l);
  q[5] = 2.0f / (t - b);
  q[10] = -2.0f / (f - n);
  q[12] = -(r + l) / (r - l);
  q[13] = -(t + b) / (t - b);
  q[14] = -(f + n) / (f - n);
  q[15] = 1.0f;
  swgl_mat_multiply(m, m, q);
}

void swgl_normal_matrix(const float mv[16], float out[9]) {
  float a00 = mv[0], a10 = mv[1], a20 = mv[2];
  float a01 = mv[4], a11 = mv[5], a21 = mv[6];
  float a02 = mv[8], a12 = mv[9], a22 = mv[10];
  float det = a00 * (a11 * a22 - a12 * a21) - a01 * (a10 * a22 - a12 * a20) +
              a02 * (a10 * a21 - a11 * a20);
  if (fabsf(det) < 1e-12f) {
    /* Degenerate modelview: use its upper 3x3 (row major). */
    out[0] = a00; out[1] = a01; out[2] = a02;
    out[3] = a10; out[4] = a11; out[5] = a12;
    out[6] = a20; out[7] = a21; out[8] = a22;
    return;
  }
  float inv = 1.0f / det;
  /* inverse-transpose == cofactor matrix / det */
  out[0] = (a11 * a22 - a12 * a21) * inv;
  out[1] = -(a01 * a22 - a02 * a21) * inv;
  out[2] = (a01 * a12 - a02 * a11) * inv;
  out[3] = -(a10 * a22 - a12 * a20) * inv;
  out[4] = (a00 * a22 - a02 * a20) * inv;
  out[5] = -(a00 * a12 - a02 * a10) * inv;
  out[6] = (a10 * a21 - a11 * a20) * inv;
  out[7] = -(a00 * a21 - a01 * a20) * inv;
  out[8] = (a00 * a11 - a01 * a10) * inv;
}

/* --------------------------------------------------------------- defaults */
static void material_defaults(SwglMaterial *m) {
  m->ambient[0] = m->ambient[1] = m->ambient[2] = 0.2f;
  m->ambient[3] = 1.0f;
  m->diffuse[0] = m->diffuse[1] = m->diffuse[2] = 0.8f;
  m->diffuse[3] = 1.0f;
  m->specular[0] = m->specular[1] = m->specular[2] = 0.0f;
  m->specular[3] = 1.0f;
  m->emissive[0] = m->emissive[1] = m->emissive[2] = 0.0f;
  m->emissive[3] = 1.0f;
  m->shininess = 0.0f;
}

static void light_defaults(SwglLight *l) {
  memset(l, 0, sizeof(*l));
  l->ambient[0] = l->ambient[1] = l->ambient[2] = 0.0f;
  l->ambient[3] = 1.0f;
  l->diffuse[0] = l->diffuse[1] = l->diffuse[2] = 1.0f;
  l->diffuse[3] = 1.0f;
  l->specular[0] = l->specular[1] = l->specular[2] = 1.0f;
  l->specular[3] = 1.0f;
  l->position[0] = 0.0f;
  l->position[1] = 0.0f;
  l->position[2] = 1.0f;
  l->position[3] = 0.0f;
  l->spot_dir[0] = 0.0f;
  l->spot_dir[1] = 0.0f;
  l->spot_dir[2] = -1.0f;
  l->spot_exponent = 0.0f;
  l->spot_cutoff = 180.0f;
  l->atten[0] = 1.0f;
  l->atten[1] = 0.0f;
  l->atten[2] = 0.0f;
}

static void tex_env_defaults(SwglTexEnv *e) {
  memset(e, 0, sizeof(*e));
  e->mode = GL_MODULATE;
  e->color[0] = e->color[1] = e->color[2] = e->color[3] = 0.0f;
  e->combine_rgb = GL_MODULATE;
  e->combine_alpha = GL_MODULATE;
  for (int i = 0; i < 3; i++) {
    e->rgb_src[i] = (i == 0) ? GL_TEXTURE : GL_PREVIOUS;
    e->alpha_src[i] = (i == 0) ? GL_TEXTURE : GL_PREVIOUS;
    e->rgb_op[i] = GL_SRC_COLOR;
    e->alpha_op[i] = GL_SRC_ALPHA;
  }
  e->rgb_scale = 1.0f;
  e->alpha_scale = 1.0f;
}

void swgl_state_defaults(void) {
  memset(&g_gl, 0, sizeof(g_gl));

  g_gl.matrix_mode = GL_MODELVIEW;
  g_gl.mv.top = 0;
  g_gl.proj.top = 0;
  swgl_mat_identity(g_gl.mv.m[0]);
  swgl_mat_identity(g_gl.proj.m[0]);
  for (int u = 0; u < SWGL_MAX_TEX_UNITS; u++) {
    g_gl.tex_mat[u].top = 0;
    swgl_mat_identity(g_gl.tex_mat[u].m[0]);
  }

  g_gl.active_texture = 0;
  g_gl.client_active_texture = 0;

  g_gl.current_color[0] = g_gl.current_color[1] = g_gl.current_color[2] = 1.0f;
  g_gl.current_color[3] = 1.0f;
  g_gl.current_normal[2] = 1.0f;
  for (int u = 0; u < SWGL_MAX_TEX_UNITS; u++) g_gl.current_texcoord[u][3] = 1.0f;

  g_gl.clear_color[0] = g_gl.clear_color[1] = g_gl.clear_color[2] = 0.0f;
  g_gl.clear_color[3] = 0.0f;
  g_gl.clear_depth = 1.0f;
  g_gl.clear_stencil = 0;
  for (int i = 0; i < 4; i++) g_gl.color_mask[i] = true;
  g_gl.depth_mask = true;
  g_gl.depth_func = GL_LESS;
  g_gl.depth_range[0] = 0.0f;
  g_gl.depth_range[1] = 1.0f;

  g_gl.blend_src = GL_ONE;
  g_gl.blend_dst = GL_ZERO;
  g_gl.alpha_func = GL_ALWAYS;
  g_gl.alpha_ref = 0.0f;

  g_gl.cull_face = GL_BACK;
  g_gl.front_face = GL_CCW;
  g_gl.shade_model = GL_SMOOTH;

  g_gl.fog_mode = GL_EXP;
  g_gl.fog_density = 1.0f;
  g_gl.fog_start = 0.0f;
  g_gl.fog_end = 1.0f;
  g_gl.fog_color[0] = g_gl.fog_color[1] = g_gl.fog_color[2] = 0.0f;
  g_gl.fog_color[3] = 0.0f;

  g_gl.light_model_ambient[0] = 0.2f;
  g_gl.light_model_ambient[1] = 0.2f;
  g_gl.light_model_ambient[2] = 0.2f;
  g_gl.light_model_ambient[3] = 1.0f;
  for (int i = 0; i < SWGL_MAX_LIGHTS; i++) light_defaults(&g_gl.light[i]);
  material_defaults(&g_gl.material_front);
  material_defaults(&g_gl.material_back);
  /* GL default back material follows front until changed. */
  g_gl.material_back = g_gl.material_front;

  g_gl.stencil_func = GL_ALWAYS;
  g_gl.stencil_ref = 0;
  g_gl.stencil_value_mask = 0xFFFFFFFFu;
  g_gl.stencil_write_mask = 0xFFFFFFFFu;
  g_gl.stencil_fail = GL_KEEP;
  g_gl.stencil_zfail = GL_KEEP;
  g_gl.stencil_zpass = GL_KEEP;

  g_gl.line_width = 1.0f;
  g_gl.point_size = 1.0f;
  g_gl.point_size_min = 0.0f;
  g_gl.point_size_max = 64.0f;
  g_gl.point_atten[0] = 1.0f;
  g_gl.point_atten[1] = 0.0f;
  g_gl.point_atten[2] = 0.0f;

  for (int u = 0; u < SWGL_MAX_TEX_UNITS; u++) tex_env_defaults(&g_gl.tex_env[u]);

  g_gl.unpack_alignment = 4;
  g_gl.pack_alignment = 4;

  g_gl.vertex_array.size = 4;
  g_gl.vertex_array.type = GL_FLOAT;
  g_gl.normal_array.size = 3;
  g_gl.normal_array.type = GL_FLOAT;
  g_gl.color_array.size = 4;
  g_gl.color_array.type = GL_FLOAT;
  for (int u = 0; u < SWGL_MAX_TEX_UNITS; u++) {
    g_gl.texcoord_array[u].size = 4;
    g_gl.texcoord_array[u].type = GL_FLOAT;
  }

  g_gl.error = GL_NO_ERROR;
}

/* ------------------------------------------------------------------- caps */
static int cap_index(GLenum cap) {
  switch (cap) {
    case GL_ALPHA_TEST: return SWGL_CAP_ALPHA_TEST;
    case GL_BLEND: return SWGL_CAP_BLEND;
    case GL_COLOR_MATERIAL: return SWGL_CAP_COLOR_MATERIAL;
    case GL_CULL_FACE: return SWGL_CAP_CULL_FACE;
    case GL_DEPTH_TEST: return SWGL_CAP_DEPTH_TEST;
    case GL_DITHER: return SWGL_CAP_DITHER;
    case GL_FOG: return SWGL_CAP_FOG;
    case GL_LIGHTING: return SWGL_CAP_LIGHTING;
    case GL_NORMALIZE: return SWGL_CAP_NORMALIZE;
    case GL_POLYGON_OFFSET_FILL: return SWGL_CAP_POLYGON_OFFSET_FILL;
    case GL_RESCALE_NORMAL: return SWGL_CAP_RESCALE_NORMAL;
    case GL_SCISSOR_TEST: return SWGL_CAP_SCISSOR_TEST;
    case GL_STENCIL_TEST: return SWGL_CAP_STENCIL_TEST;
    case GL_LINE_SMOOTH: return SWGL_CAP_LINE_SMOOTH;
    case GL_POINT_SMOOTH: return SWGL_CAP_POINT_SMOOTH;
    case GL_MULTISAMPLE: return SWGL_CAP_MULTISAMPLE;
    case GL_SAMPLE_ALPHA_TO_COVERAGE: return SWGL_CAP_SAMPLE_ALPHA_TO_COVERAGE;
    case GL_SAMPLE_COVERAGE: return SWGL_CAP_SAMPLE_COVERAGE;
    default: break;
  }
  if (cap >= GL_CLIP_PLANE0 && cap < GL_CLIP_PLANE0 + SWGL_MAX_CLIP_PLANES)
    return SWGL_CAP_CLIP_PLANE0 + (int)(cap - GL_CLIP_PLANE0);
  if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + SWGL_MAX_LIGHTS)
    return SWGL_CAP_LIGHT0 + (int)(cap - GL_LIGHT0);
  return -1;
}

static void set_cap(GLenum cap, bool on) {
  if (cap == GL_TEXTURE_2D) {
    g_gl.tex_enabled[g_gl.active_texture] = on;
    return;
  }
  int ci = cap_index(cap);
  if (ci < 0) {
    swgl_set_error(GL_INVALID_ENUM);
    return;
  }
  SWGL_CAP_SET(ci, on);
  if (ci >= SWGL_CAP_LIGHT0 && ci < SWGL_CAP_LIGHT0 + SWGL_MAX_LIGHTS)
    g_gl.light[ci - SWGL_CAP_LIGHT0].enabled = on;
  if (ci >= SWGL_CAP_CLIP_PLANE0 && ci < SWGL_CAP_CLIP_PLANE0 + SWGL_MAX_CLIP_PLANES)
    g_gl.clip_enabled[ci - SWGL_CAP_CLIP_PLANE0] = on;
  /* keep the mirrored booleans in sync */
  switch (ci) {
    case SWGL_CAP_ALPHA_TEST: g_gl.alpha_test = on; break;
    case SWGL_CAP_BLEND: g_gl.blend_enabled = on; break;
    case SWGL_CAP_COLOR_MATERIAL: g_gl.color_material = on; break;
    case SWGL_CAP_CULL_FACE: g_gl.cull = on; break;
    case SWGL_CAP_FOG: g_gl.fog_enabled = on; break;
    case SWGL_CAP_LIGHTING: g_gl.lighting = on; break;
    case SWGL_CAP_SCISSOR_TEST: g_gl.scissor_test = on; break;
    case SWGL_CAP_STENCIL_TEST: g_gl.stencil_test = on; break;
    default: break;
  }
}

void swgl_gl_enable(GLenum cap) { set_cap(cap, true); }
void swgl_gl_disable(GLenum cap) { set_cap(cap, false); }

GLboolean swgl_gl_is_enabled(GLenum cap) {
  if (cap == GL_TEXTURE_2D) return g_gl.tex_enabled[g_gl.active_texture] ? GL_TRUE : GL_FALSE;
  int ci = cap_index(cap);
  if (ci < 0) {
    swgl_set_error(GL_INVALID_ENUM);
    return GL_FALSE;
  }
  return SWGL_CAP_ON(ci) ? GL_TRUE : GL_FALSE;
}

static SwglArray *client_array(GLenum array, int *client_texunit) {
  switch (array) {
    case GL_VERTEX_ARRAY: *client_texunit = -1; return &g_gl.vertex_array;
    case GL_NORMAL_ARRAY: *client_texunit = -1; return &g_gl.normal_array;
    case GL_COLOR_ARRAY: *client_texunit = -1; return &g_gl.color_array;
    case GL_TEXTURE_COORD_ARRAY:
      *client_texunit = g_gl.client_active_texture;
      return &g_gl.texcoord_array[g_gl.client_active_texture];
    default: return NULL;
  }
}

void swgl_gl_enable_client_state(GLenum array) {
  int unit = -1;
  SwglArray *a = client_array(array, &unit);
  if (!a) { swgl_set_error(GL_INVALID_ENUM); return; }
  a->enabled = true;
}

void swgl_gl_disable_client_state(GLenum array) {
  int unit = -1;
  SwglArray *a = client_array(array, &unit);
  if (!a) { swgl_set_error(GL_INVALID_ENUM); return; }
  a->enabled = false;
}

/* --------------------------------------------------------------- matrices */
static SwglMatStack *current_stack(void) {
  switch (g_gl.matrix_mode) {
    case GL_MODELVIEW: return &g_gl.mv;
    case GL_PROJECTION: return &g_gl.proj;
    case GL_TEXTURE: return &g_gl.tex_mat[g_gl.active_texture];
    default: return NULL;
  }
}

void swgl_gl_matrix_mode(GLenum mode) {
  if (mode != GL_MODELVIEW && mode != GL_PROJECTION && mode != GL_TEXTURE) {
    swgl_set_error(GL_INVALID_ENUM);
    return;
  }
  g_gl.matrix_mode = mode;
}

void swgl_gl_load_identity(void) {
  SwglMatStack *s = current_stack();
  if (s) swgl_mat_identity(s->m[s->top]);
}

void swgl_gl_load_matrixf(const float *m) {
  SwglMatStack *s = current_stack();
  /* ZI_FIX_PROJ: diagnostic. When the guest hands us a non-finite projection
   * matrix (its camera maths produced inf/NaN), substitute an orthographic
   * projection so the rest of the pipeline can be validated. */
  if (m && s == &g_gl.proj) {
    static int mode = -1;
    if (mode < 0) mode = getenv("ZI_FIX_PROJ") ? 1 : 0;
    if (mode) {
      int bad = 0;
      for (int i = 0; i < 16; i++) {
        float v = m[i];
        if (!(v == v) || v > 1e30f || v < -1e30f) bad = 1;
      }
      if (bad) {
        printf("swgl: replacing non-finite projection with ortho 768x1024\n");
        float ortho[16] = {2.0f / 768.0f, 0, 0, 0,
                           0, -2.0f / 1024.0f, 0, 0,
                           0, 0, -1.0f, 0,
                           -1.0f, 1.0f, 0, 1};
        memcpy(s->m[s->top], ortho, sizeof ortho);
        return;
      }
    }
  }
  if (!s || !m) return;
  swgl_mat_load(s->m[s->top], m);
}

void swgl_gl_mult_matrixf(const float *m) {
  SwglMatStack *s = current_stack();
  if (!s || !m) return;
  swgl_mat_multiply(s->m[s->top], s->m[s->top], m);
}

void swgl_gl_push_matrix(void) {
  SwglMatStack *s = current_stack();
  if (!s) return;
  if (s->top + 1 >= SWGL_MAX_MATRIX_STACK) {
    swgl_set_error(GL_INVALID_OPERATION);
    return;
  }
  memcpy(s->m[s->top + 1], s->m[s->top], sizeof(float) * 16);
  s->top++;
}

void swgl_gl_pop_matrix(void) {
  SwglMatStack *s = current_stack();
  if (!s) return;
  if (s->top <= 0) {
    swgl_set_error(GL_INVALID_OPERATION);
    return;
  }
  s->top--;
}

void swgl_gl_translatef(float x, float y, float z) {
  SwglMatStack *s = current_stack();
  if (s) swgl_mat_translate(s->m[s->top], x, y, z);
}

void swgl_gl_scalef(float x, float y, float z) {
  SwglMatStack *s = current_stack();
  if (s) swgl_mat_scale(s->m[s->top], x, y, z);
}

void swgl_gl_rotatef(float angle, float x, float y, float z) {
  SwglMatStack *s = current_stack();
  if (s) swgl_mat_rotate(s->m[s->top], angle, x, y, z);
}

void swgl_gl_frustumf(float l, float r, float b, float t, float n, float f) {
  SwglMatStack *s = current_stack();
  if (!s) return;
  if (n <= 0.0f || f <= n || r == l || t == b) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  swgl_mat_frustum(s->m[s->top], l, r, b, t, n, f);
}

void swgl_gl_orthof(float l, float r, float b, float t, float n, float f) {
  SwglMatStack *s = current_stack();
  if (!s) return;
  if (r == l || t == b || f == n) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  swgl_mat_ortho(s->m[s->top], l, r, b, t, n, f);
}

/* ------------------------------------------------------- viewport / scissor */
void swgl_gl_viewport(GLint x, GLint y, GLsizei w, GLsizei h) {
  if (w < 0 || h < 0) { swgl_set_error(GL_INVALID_VALUE); return; }
  g_gl.viewport[0] = x;
  g_gl.viewport[1] = y;
  g_gl.viewport[2] = w;
  g_gl.viewport[3] = h;
}

void swgl_gl_scissor(GLint x, GLint y, GLsizei w, GLsizei h) {
  if (w < 0 || h < 0) { swgl_set_error(GL_INVALID_VALUE); return; }
  g_gl.scissor[0] = x;
  g_gl.scissor[1] = y;
  g_gl.scissor[2] = w;
  g_gl.scissor[3] = h;
}

/* ------------------------------------------------------------------- clear */
void swgl_gl_clear_color(float r, float g, float b, float a) {
  g_gl.clear_color[0] = swgl_clampf(r, 0.0f, 1.0f);
  g_gl.clear_color[1] = swgl_clampf(g, 0.0f, 1.0f);
  g_gl.clear_color[2] = swgl_clampf(b, 0.0f, 1.0f);
  g_gl.clear_color[3] = swgl_clampf(a, 0.0f, 1.0f);
}

void swgl_gl_clear_depthf(float d) { g_gl.clear_depth = swgl_clampf(d, 0.0f, 1.0f); }
void swgl_gl_clear_stencil(GLint s) { g_gl.clear_stencil = s; }

static void scissor_rect(const SwglTarget *t, int *x0, int *y0, int *x1, int *y1) {
  int ax = 0, ay = 0, bx = t->w, by = t->h;
  if (g_gl.scissor_test) {
    /* GL scissor is bottom-left based. */
    int sx = g_gl.scissor[0];
    int sy = t->h - (g_gl.scissor[1] + g_gl.scissor[3]);
    int ex = sx + g_gl.scissor[2];
    int ey = sy + g_gl.scissor[3];
    if (sx > ax) ax = sx;
    if (sy > ay) ay = sy;
    if (ex < bx) bx = ex;
    if (ey < by) by = ey;
  }
  if (ax < 0) ax = 0;
  if (ay < 0) ay = 0;
  if (bx > t->w) bx = t->w;
  if (by > t->h) by = t->h;
  *x0 = ax;
  *y0 = ay;
  *x1 = bx;
  *y1 = by;
}

void swgl_gl_clear(GLbitfield mask) {
  SwglTarget *t = swgl_target();
  if (!t || !t->color) return;
  int x0, y0, x1, y1;
  scissor_rect(t, &x0, &y0, &x1, &y1);
  if (x1 <= x0 || y1 <= y0) return;

  if (mask & GL_COLOR_BUFFER_BIT) {
    uint32_t c = swgl_pack_rgba(swgl_clamp255(g_gl.clear_color[0] * 255.0f),
                                swgl_clamp255(g_gl.clear_color[1] * 255.0f),
                                swgl_clamp255(g_gl.clear_color[2] * 255.0f),
                                swgl_clamp255(g_gl.clear_color[3] * 255.0f));
    bool full = g_gl.color_mask[0] && g_gl.color_mask[1] && g_gl.color_mask[2] &&
                g_gl.color_mask[3];
    for (int y = y0; y < y1; y++) {
      uint32_t *row = t->color + (size_t)y * t->w;
      if (full) {
        for (int x = x0; x < x1; x++) row[x] = c;
      } else {
        uint32_t keep = 0;
        if (!g_gl.color_mask[0]) keep |= 0x000000FFu;
        if (!g_gl.color_mask[1]) keep |= 0x0000FF00u;
        if (!g_gl.color_mask[2]) keep |= 0x00FF0000u;
        if (!g_gl.color_mask[3]) keep |= 0xFF000000u;
        uint32_t add = c & ~keep;
        for (int x = x0; x < x1; x++) row[x] = (row[x] & keep) | add;
      }
    }
  }
  if ((mask & GL_DEPTH_BUFFER_BIT) && t->depth && g_gl.depth_mask) {
    float d = g_gl.clear_depth;
    for (int y = y0; y < y1; y++) {
      float *row = t->depth + (size_t)y * t->w;
      for (int x = x0; x < x1; x++) row[x] = d;
    }
  }
  if ((mask & GL_STENCIL_BUFFER_BIT) && t->stencil) {
    uint8_t s = (uint8_t)(g_gl.clear_stencil & 0xFF);
    uint32_t wm = g_gl.stencil_write_mask & 0xFFu;
    if (wm == 0xFFu) {
      for (int y = y0; y < y1; y++) memset(t->stencil + (size_t)y * t->w + x0, s, (size_t)(x1 - x0));
    } else if (wm) {
      for (int y = y0; y < y1; y++) {
        uint8_t *row = t->stencil + (size_t)y * t->w;
        for (int x = x0; x < x1; x++) row[x] = (uint8_t)((row[x] & ~wm) | (s & wm));
      }
    }
  }
}

/* ------------------------------------------------------- render state sets */
void swgl_gl_blend_func(GLenum src, GLenum dst) {
  g_gl.blend_src = src;
  g_gl.blend_dst = dst;
}

void swgl_gl_depth_func(GLenum func) { g_gl.depth_func = func; }
void swgl_gl_depth_mask(GLboolean flag) { g_gl.depth_mask = flag != 0; }

void swgl_gl_depth_range(float n, float f) {
  g_gl.depth_range[0] = swgl_clampf(n, 0.0f, 1.0f);
  g_gl.depth_range[1] = swgl_clampf(f, 0.0f, 1.0f);
}

void swgl_gl_alpha_func(GLenum func, float ref) {
  g_gl.alpha_func = func;
  g_gl.alpha_ref = swgl_clampf(ref, 0.0f, 1.0f);
}

void swgl_gl_cull_face(GLenum mode) { g_gl.cull_face = mode; }
void swgl_gl_front_face(GLenum mode) { g_gl.front_face = mode; }
void swgl_gl_shade_model(GLenum mode) { g_gl.shade_model = mode; }

void swgl_gl_color_mask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
  g_gl.color_mask[0] = r != 0;
  g_gl.color_mask[1] = g != 0;
  g_gl.color_mask[2] = b != 0;
  g_gl.color_mask[3] = a != 0;
}

void swgl_gl_color4f(float r, float g, float b, float a) {
  g_gl.current_color[0] = r;
  g_gl.current_color[1] = g;
  g_gl.current_color[2] = b;
  g_gl.current_color[3] = a;
}

void swgl_gl_color4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a) {
  g_gl.current_color[0] = r * (1.0f / 255.0f);
  g_gl.current_color[1] = g * (1.0f / 255.0f);
  g_gl.current_color[2] = b * (1.0f / 255.0f);
  g_gl.current_color[3] = a * (1.0f / 255.0f);
}

void swgl_gl_normal3f(float x, float y, float z) {
  g_gl.current_normal[0] = x;
  g_gl.current_normal[1] = y;
  g_gl.current_normal[2] = z;
}

/* --------------------------------------------------------------------- fog */
void swgl_gl_fogf(GLenum pname, float param) {
  switch (pname) {
    case GL_FOG_MODE: g_gl.fog_mode = (GLenum)param; break;
    case GL_FOG_DENSITY: g_gl.fog_density = param; break;
    case GL_FOG_START: g_gl.fog_start = param; break;
    case GL_FOG_END: g_gl.fog_end = param; break;
    case GL_FOG_COLOR:
      g_gl.fog_color[0] = g_gl.fog_color[1] = g_gl.fog_color[2] = param;
      g_gl.fog_color[3] = 1.0f;
      break;
    default: swgl_set_error(GL_INVALID_ENUM); break;
  }
}

void swgl_gl_fogfv(GLenum pname, const float *params) {
  if (!params) return;
  if (pname == GL_FOG_COLOR) {
    for (int i = 0; i < 4; i++) g_gl.fog_color[i] = params[i];
    return;
  }
  swgl_gl_fogf(pname, params[0]);
}

/* ---------------------------------------------------------------- lighting */
static SwglLight *light_ptr(GLenum light) {
  if (light < GL_LIGHT0 || light >= GL_LIGHT0 + SWGL_MAX_LIGHTS) {
    swgl_set_error(GL_INVALID_ENUM);
    return NULL;
  }
  return &g_gl.light[light - GL_LIGHT0];
}

static SwglMaterial *material_ptr(GLenum face) {
  if (face == GL_FRONT) return &g_gl.material_front;
  if (face == GL_BACK) return &g_gl.material_back;
  if (face == GL_FRONT_AND_BACK) return NULL; /* handled by caller */
  swgl_set_error(GL_INVALID_ENUM);
  return NULL;
}

static void material_set_vector(SwglMaterial *m, GLenum pname, const float *p) {
  switch (pname) {
    case GL_AMBIENT: for (int i = 0; i < 4; i++) m->ambient[i] = p[i]; break;
    case GL_DIFFUSE: for (int i = 0; i < 4; i++) m->diffuse[i] = p[i]; break;
    case GL_SPECULAR: for (int i = 0; i < 4; i++) m->specular[i] = p[i]; break;
    case GL_EMISSION: for (int i = 0; i < 4; i++) m->emissive[i] = p[i]; break;
    case GL_AMBIENT_AND_DIFFUSE:
      for (int i = 0; i < 4; i++) {
        m->ambient[i] = p[i];
        m->diffuse[i] = p[i];
      }
      break;
    case GL_SHININESS: m->shininess = p[0]; break;
    default: swgl_set_error(GL_INVALID_ENUM); break;
  }
}

void swgl_gl_light_modelfv(GLenum pname, const float *params) {
  if (!params) return;
  switch (pname) {
    case GL_LIGHT_MODEL_AMBIENT:
      for (int i = 0; i < 4; i++) g_gl.light_model_ambient[i] = params[i];
      break;
    case GL_LIGHT_MODEL_TWO_SIDE:
      g_gl.two_side = params[0] != 0.0f;
      break;
    default: swgl_set_error(GL_INVALID_ENUM); break;
  }
}

void swgl_gl_lightf(GLenum light, GLenum pname, float param) {
  SwglLight *l = light_ptr(light);
  if (!l) return;
  switch (pname) {
    case GL_SPOT_EXPONENT: l->spot_exponent = param; break;
    case GL_SPOT_CUTOFF: l->spot_cutoff = param; break;
    case GL_CONSTANT_ATTENUATION: l->atten[0] = param; break;
    case GL_LINEAR_ATTENUATION: l->atten[1] = param; break;
    case GL_QUADRATIC_ATTENUATION: l->atten[2] = param; break;
    default: swgl_set_error(GL_INVALID_ENUM); break;
  }
}

void swgl_gl_lightfv(GLenum light, GLenum pname, const float *params) {
  SwglLight *l = light_ptr(light);
  if (!l || !params) return;
  switch (pname) {
    case GL_AMBIENT: for (int i = 0; i < 4; i++) l->ambient[i] = params[i]; break;
    case GL_DIFFUSE: for (int i = 0; i < 4; i++) l->diffuse[i] = params[i]; break;
    case GL_SPECULAR: for (int i = 0; i < 4; i++) l->specular[i] = params[i]; break;
    case GL_POSITION: {
      float p[4] = {params[0], params[1], params[2], params[3]};
      float e[4];
      swgl_transform_point(g_gl.mv.m[g_gl.mv.top], p, e);
      for (int i = 0; i < 4; i++) l->position[i] = e[i];
      break;
    }
    case GL_SPOT_DIRECTION: {
      const float *mv = g_gl.mv.m[g_gl.mv.top];
      float x = mv[0] * params[0] + mv[4] * params[1] + mv[8] * params[2];
      float y = mv[1] * params[0] + mv[5] * params[1] + mv[9] * params[2];
      float z = mv[2] * params[0] + mv[6] * params[1] + mv[10] * params[2];
      l->spot_dir[0] = x;
      l->spot_dir[1] = y;
      l->spot_dir[2] = z;
      break;
    }
    case GL_SPOT_EXPONENT: l->spot_exponent = params[0]; break;
    case GL_SPOT_CUTOFF: l->spot_cutoff = params[0]; break;
    case GL_CONSTANT_ATTENUATION: l->atten[0] = params[0]; break;
    case GL_LINEAR_ATTENUATION: l->atten[1] = params[0]; break;
    case GL_QUADRATIC_ATTENUATION: l->atten[2] = params[0]; break;
    default: swgl_set_error(GL_INVALID_ENUM); break;
  }
}

void swgl_gl_materialf(GLenum face, GLenum pname, float param) {
  if (face == GL_FRONT_AND_BACK) {
    if (pname != GL_SHININESS) { swgl_set_error(GL_INVALID_ENUM); return; }
    g_gl.material_front.shininess = param;
    g_gl.material_back.shininess = param;
    return;
  }
  SwglMaterial *m = material_ptr(face);
  if (!m) return;
  if (pname == GL_SHININESS)
    m->shininess = param;
  else
    swgl_set_error(GL_INVALID_ENUM);
}

void swgl_gl_materialfv(GLenum face, GLenum pname, const float *params) {
  if (!params) return;
  if (face == GL_FRONT_AND_BACK) {
    material_set_vector(&g_gl.material_front, pname, params);
    material_set_vector(&g_gl.material_back, pname, params);
    return;
  }
  SwglMaterial *m = material_ptr(face);
  if (m) material_set_vector(m, pname, params);
}

void swgl_gl_clip_planef(GLenum plane, const float *eqn) {
  if (plane < GL_CLIP_PLANE0 || plane >= GL_CLIP_PLANE0 + SWGL_MAX_CLIP_PLANES) {
    swgl_set_error(GL_INVALID_ENUM);
    return;
  }
  if (!eqn) return;
  int i = (int)(plane - GL_CLIP_PLANE0);
  for (int k = 0; k < 4; k++) g_gl.clip_plane[i][k] = eqn[k];
}

/* --------------------------------------------------------------- misc state */
void swgl_gl_pixel_storei(GLenum pname, GLint param) {
  switch (pname) {
    case GL_UNPACK_ALIGNMENT:
      if (param != 1 && param != 2 && param != 4 && param != 8) {
        swgl_set_error(GL_INVALID_VALUE);
        return;
      }
      g_gl.unpack_alignment = param;
      break;
    case GL_PACK_ALIGNMENT:
      if (param != 1 && param != 2 && param != 4 && param != 8) {
        swgl_set_error(GL_INVALID_VALUE);
        return;
      }
      g_gl.pack_alignment = param;
      break;
    default: swgl_set_error(GL_INVALID_ENUM); break;
  }
}

void swgl_gl_point_parameterf(GLenum pname, float param) {
  switch (pname) {
    case GL_POINT_SIZE_MIN: g_gl.point_size_min = param; break;
    case GL_POINT_SIZE_MAX: g_gl.point_size_max = param; break;
    default: swgl_set_error(GL_INVALID_ENUM); break;
  }
}

void swgl_gl_point_size(float size) {
  if (size <= 0.0f) { swgl_set_error(GL_INVALID_VALUE); return; }
  g_gl.point_size = size;
}

void swgl_gl_line_width(float width) {
  if (width <= 0.0f) { swgl_set_error(GL_INVALID_VALUE); return; }
  g_gl.line_width = width;
}

void swgl_gl_polygon_offset(float factor, float units) {
  g_gl.polygon_offset_factor = factor;
  g_gl.polygon_offset_units = units;
}

void swgl_gl_stencil_func(GLenum func, GLint ref, GLuint mask) {
  g_gl.stencil_func = func;
  g_gl.stencil_ref = ref;
  g_gl.stencil_value_mask = mask;
}

void swgl_gl_stencil_mask(GLuint mask) { g_gl.stencil_write_mask = mask; }

void swgl_gl_stencil_op(GLenum sfail, GLenum zfail, GLenum zpass) {
  g_gl.stencil_fail = sfail;
  g_gl.stencil_zfail = zfail;
  g_gl.stencil_zpass = zpass;
}

void swgl_gl_hint(GLenum target, GLenum mode) {
  (void)target;
  (void)mode;
}

void swgl_gl_active_texture(GLenum texture) {
  if (texture < GL_TEXTURE0 || texture >= GL_TEXTURE0 + SWGL_MAX_TEX_UNITS) {
    swgl_set_error(GL_INVALID_ENUM);
    return;
  }
  g_gl.active_texture = (int)(texture - GL_TEXTURE0);
}

void swgl_gl_client_active_texture(GLenum texture) {
  if (texture < GL_TEXTURE0 || texture >= GL_TEXTURE0 + SWGL_MAX_TEX_UNITS) {
    swgl_set_error(GL_INVALID_ENUM);
    return;
  }
  g_gl.client_active_texture = (int)(texture - GL_TEXTURE0);
}

/* --------------------------------------------------------- array pointers */
static int type_size(GLenum type) {
  switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE: return 1;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT: return 2;
    case GL_FLOAT:
    case GL_FIXED: return 4;
    default: return 0;
  }
}

static bool valid_array_type(GLenum type) { return type_size(type) != 0; }

void swgl_gl_vertex_pointer(GLint size, GLenum type, GLsizei stride, gaddr ptr) {
  if (size < 2 || size > 4 || !valid_array_type(type) || stride < 0) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  g_gl.vertex_array.size = size;
  g_gl.vertex_array.type = type;
  g_gl.vertex_array.stride = stride;
  g_gl.vertex_array.ptr = ptr;
  g_gl.vertex_array.buffer = g_gl.bound_array_buffer;
}

void swgl_gl_normal_pointer(GLenum type, GLsizei stride, gaddr ptr) {
  if (!valid_array_type(type) || stride < 0) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  g_gl.normal_array.size = 3;
  g_gl.normal_array.type = type;
  g_gl.normal_array.stride = stride;
  g_gl.normal_array.ptr = ptr;
  g_gl.normal_array.buffer = g_gl.bound_array_buffer;
}

void swgl_gl_color_pointer(GLint size, GLenum type, GLsizei stride, gaddr ptr) {
  if (size != 3 && size != 4) { swgl_set_error(GL_INVALID_VALUE); return; }
  if (!valid_array_type(type) || stride < 0) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  g_gl.color_array.size = size;
  g_gl.color_array.type = type;
  g_gl.color_array.stride = stride;
  g_gl.color_array.ptr = ptr;
  g_gl.color_array.buffer = g_gl.bound_array_buffer;
}

void swgl_gl_texcoord_pointer(GLint size, GLenum type, GLsizei stride, gaddr ptr) {
  if (size < 2 || size > 4 || !valid_array_type(type) || stride < 0) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  int u = g_gl.client_active_texture;
  g_gl.texcoord_array[u].size = size;
  g_gl.texcoord_array[u].type = type;
  g_gl.texcoord_array[u].stride = stride;
  g_gl.texcoord_array[u].ptr = ptr;
  g_gl.texcoord_array[u].buffer = g_gl.bound_array_buffer;
}

/* ---------------------------------------------------------------- buffers */
static GLuint next_buffer_id = 1;
/* Buffer object table; only this file and the draw path need it. */
static SwglBuffer g_gl_buffers[SWGL_MAX_BUFFER_OBJECTS];

SwglBuffer *swgl_buffer_get(GLuint id) {
  if (!id) return NULL;
  for (int i = 0; i < SWGL_MAX_BUFFER_OBJECTS; i++) {
    if (g_gl_buffers[i].used && g_gl_buffers[i].id == id) return &g_gl_buffers[i];
  }
  return NULL;
}

static SwglBuffer *buffer_new(void) {
  for (int i = 0; i < SWGL_MAX_BUFFER_OBJECTS; i++) {
    if (!g_gl_buffers[i].used) {
      memset(&g_gl_buffers[i], 0, sizeof(SwglBuffer));
      g_gl_buffers[i].used = true;
      g_gl_buffers[i].id = next_buffer_id++;
      if (next_buffer_id == 0) next_buffer_id = 1;
      return &g_gl_buffers[i];
    }
  }
  return NULL;
}

void swgl_gl_gen_buffers(GLsizei n, gaddr out) {
  GuestMem *m = swgl_mem();
  if (n < 0) { swgl_set_error(GL_INVALID_VALUE); return; }
  if (n == 0) return;
  if (!gmem_valid(m, out, (size_t)n * 4)) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  for (GLsizei i = 0; i < n; i++) {
    SwglBuffer *b = buffer_new();
    uint32_t id = b ? b->id : 0;
    memcpy(m->arena + out + (gaddr)i * 4, &id, 4);
  }
}

void swgl_gl_delete_buffers(GLsizei n, gaddr names) {
  GuestMem *m = swgl_mem();
  if (n < 0) { swgl_set_error(GL_INVALID_VALUE); return; }
  if (n == 0) return;
  if (!gmem_valid(m, names, (size_t)n * 4)) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  for (GLsizei i = 0; i < n; i++) {
    GLuint id;
    memcpy(&id, m->arena + names + (gaddr)i * 4, 4);
    SwglBuffer *b = swgl_buffer_get(id);
    if (!b) continue;
    if (g_gl.bound_array_buffer == id) g_gl.bound_array_buffer = 0;
    if (g_gl.bound_element_buffer == id) g_gl.bound_element_buffer = 0;
    for (int a = 0; a < SWGL_MAX_TEX_UNITS; a++) {
      if (g_gl.texcoord_array[a].buffer == id) g_gl.texcoord_array[a].buffer = 0;
    }
    if (g_gl.vertex_array.buffer == id) g_gl.vertex_array.buffer = 0;
    if (g_gl.normal_array.buffer == id) g_gl.normal_array.buffer = 0;
    if (g_gl.color_array.buffer == id) g_gl.color_array.buffer = 0;
    free(b->data);
    memset(b, 0, sizeof(*b));
  }
}

void swgl_gl_bind_buffer(GLenum target, GLuint buffer) {
  if (target != GL_ARRAY_BUFFER && target != GL_ELEMENT_ARRAY_BUFFER) {
    swgl_set_error(GL_INVALID_ENUM);
    return;
  }
  if (buffer != 0 && !swgl_buffer_get(buffer)) {
    swgl_set_error(GL_INVALID_OPERATION);
    return;
  }
  if (target == GL_ARRAY_BUFFER)
    g_gl.bound_array_buffer = buffer;
  else
    g_gl.bound_element_buffer = buffer;
}

void swgl_gl_buffer_data(GLenum target, size_t size, gaddr data, GLenum usage) {
  if (target != GL_ARRAY_BUFFER && target != GL_ELEMENT_ARRAY_BUFFER) {
    swgl_set_error(GL_INVALID_ENUM);
    return;
  }
  GLuint id = (target == GL_ARRAY_BUFFER) ? g_gl.bound_array_buffer
                                          : g_gl.bound_element_buffer;
  SwglBuffer *b = swgl_buffer_get(id);
  if (!b) { swgl_set_error(GL_INVALID_OPERATION); return; }
  free(b->data);
  b->data = NULL;
  b->size = 0;
  b->usage = usage;
  if (size == 0) return;
  b->data = (uint8_t *)malloc(size);
  if (!b->data) { swgl_set_error(GL_OUT_OF_MEMORY); return; }
  if (data) {
    GuestMem *m = swgl_mem();
    if (!gmem_valid(m, data, size)) {
      free(b->data);
      b->data = NULL;
      swgl_set_error(GL_INVALID_VALUE);
      return;
    }
    memcpy(b->data, m->arena + data, size);
  } else {
    memset(b->data, 0, size);
  }
  b->size = size;
}

void swgl_gl_buffer_subdata(GLenum target, size_t offset, size_t size, gaddr data) {
  GLuint id = (target == GL_ARRAY_BUFFER) ? g_gl.bound_array_buffer
                                          : g_gl.bound_element_buffer;
  SwglBuffer *b = swgl_buffer_get(id);
  if (!b || !b->data) { swgl_set_error(GL_INVALID_OPERATION); return; }
  if (offset > b->size || size > b->size - offset) {
    swgl_set_error(GL_INVALID_VALUE);
    return;
  }
  if (!data) return;
  GuestMem *m = swgl_mem();
  if (!gmem_valid(m, data, size)) { swgl_set_error(GL_INVALID_VALUE); return; }
  memcpy(b->data + offset, m->arena + data, size);
}

/* ---------------------------------------------------------------- queries */
static const char *vendor_string = "iOSRuntime_nx";
static const char *renderer_string = "iOSRuntime_nx software rasterizer";
static const char *version_string = "OpenGL ES-CM 1.1";
/* The extension set an iPhone/iPad PowerVR SGX535 reported to iOS 3.2 apps.
 * Irrlicht's GLES driver selects its texture and buffer paths from this list,
 * so it must look like a real device rather than a minimal implementation. */
static const char *extensions_string =
    "GL_OES_blend_equation_separate GL_OES_blend_func_separate "
    "GL_OES_blend_subtract GL_OES_byte_coordinates "
    "GL_OES_compressed_paletted_texture GL_OES_depth_texture "
    "GL_OES_draw_texture GL_OES_element_index_uint "
    "GL_OES_extended_matrix_palette GL_OES_fbo_render_mipmap "
    "GL_OES_fixed_point GL_OES_framebuffer_object GL_OES_mapbuffer "
    "GL_OES_matrix_get GL_OES_matrix_palette GL_OES_packed_depth_stencil "
    "GL_OES_point_size_array GL_OES_point_sprite GL_OES_read_format "
    "GL_OES_rgb8_rgba8 GL_OES_single_precision GL_OES_stencil_wrap "
    "GL_OES_texture_cube_map GL_OES_texture_env_crossbar "
    "GL_OES_texture_mirrored_repeat GL_OES_texture_npot "
    "GL_EXT_blend_minmax GL_EXT_multi_draw_arrays "
    "GL_EXT_texture_filter_anisotropic GL_EXT_texture_lod_bias "
    "GL_IMG_read_format GL_IMG_texture_compression_pvrtc "
    "GL_IMG_texture_format_BGRA8888 GL_APPLE_texture_2D_limited_npot "
    "GL_APPLE_texture_format_BGRA8888 GL_APPLE_framebuffer_multisample";

/* Fallback storage for GL query strings when the guest heap cannot serve
 * them (or before it is initialised). GL requires the returned pointers to
 * stay valid, and the documented guest map leaves 0x00600000-0x01000000
 * unused between the Mach-O image and the heap, so a small string arena can
 * live there safely. */
static uint32_t g_str_fallback_used;

static gaddr string_fallback(const char *s) {
  GuestMem *m = swgl_mem();
  size_t len = strlen(s) + 1;
  const gaddr base = 0x00610000u;
  const uint32_t cap = 0x00010000u;
  if (!m->arena || m->size < 0x01000000u) return 0;
  if (len > cap || g_str_fallback_used + len > cap) return 0;
  gaddr a = base + g_str_fallback_used;
  memcpy(m->arena + a, s, len);
  g_str_fallback_used += (uint32_t)((len + 15u) & ~(size_t)15u);
  return a;
}

static gaddr intern_string(gaddr *cache, const char *s) {
  if (*cache) return *cache;
  GuestMem *m = swgl_mem();
  if (!m->arena || !s) return 0;
  gaddr g = gmem_strdup(m, s);
  if (!g) g = string_fallback(s);
  if (g) *cache = g;
  return g;
}

GLenum swgl_gl_get_error(void) {
  GLenum e = g_gl.error;
  g_gl.error = GL_NO_ERROR;
  return e;
}

gaddr swgl_gl_get_string(GLenum name) {
  switch (name) {
    case GL_VENDOR: return intern_string(&g_gl.str_vendor, vendor_string);
    case GL_RENDERER: return intern_string(&g_gl.str_renderer, renderer_string);
    case GL_VERSION: return intern_string(&g_gl.str_version, version_string);
    case GL_EXTENSIONS: return intern_string(&g_gl.str_extensions, extensions_string);
    default: swgl_set_error(GL_INVALID_ENUM); return 0;
  }
}

/* Map a GL pname to the number of scalar values produced and their values.
 * Returns the count, or -1 when the pname is unknown. */
static int state_scalar(GLenum pname, float *v) {
  const float *mv = g_gl.mv.m[g_gl.mv.top];
  const float *pj = g_gl.proj.m[g_gl.proj.top];
  const float *tx = g_gl.tex_mat[g_gl.active_texture].m[g_gl.tex_mat[g_gl.active_texture].top];
  switch (pname) {
    case GL_MODELVIEW_MATRIX: memcpy(v, mv, 64); return 16;
    case GL_PROJECTION_MATRIX: memcpy(v, pj, 64); return 16;
    case GL_TEXTURE_MATRIX: memcpy(v, tx, 64); return 16;
    case GL_VIEWPORT:
      for (int i = 0; i < 4; i++) v[i] = (float)g_gl.viewport[i];
      return 4;
    case GL_SCISSOR_BOX:
      for (int i = 0; i < 4; i++) v[i] = (float)g_gl.scissor[i];
      return 4;
    case GL_COLOR_CLEAR_VALUE: memcpy(v, g_gl.clear_color, 16); return 4;
    case GL_DEPTH_CLEAR_VALUE: v[0] = g_gl.clear_depth; return 1;
    case GL_DEPTH_RANGE: v[0] = g_gl.depth_range[0]; v[1] = g_gl.depth_range[1]; return 2;
    case GL_CURRENT_COLOR: memcpy(v, g_gl.current_color, 16); return 4;
    case GL_CURRENT_NORMAL: memcpy(v, g_gl.current_normal, 12); return 3;
    case GL_CURRENT_TEXTURE_COORDS:
      memcpy(v, g_gl.current_texcoord[g_gl.active_texture], 16);
      return 4;
    case GL_LINE_WIDTH: v[0] = g_gl.line_width; return 1;
    case GL_POINT_SIZE: v[0] = g_gl.point_size; return 1;
    case GL_POINT_SIZE_MIN: v[0] = g_gl.point_size_min; return 1;
    case GL_POINT_SIZE_MAX: v[0] = g_gl.point_size_max; return 1;
    case GL_POINT_DISTANCE_ATTENUATION:
      v[0] = g_gl.point_atten[0];
      v[1] = g_gl.point_atten[1];
      v[2] = g_gl.point_atten[2];
      return 3;
    case GL_POLYGON_OFFSET_FACTOR: v[0] = g_gl.polygon_offset_factor; return 1;
    case GL_POLYGON_OFFSET_UNITS: v[0] = g_gl.polygon_offset_units; return 1;
    case GL_FOG_COLOR: memcpy(v, g_gl.fog_color, 16); return 4;
    case GL_FOG_DENSITY: v[0] = g_gl.fog_density; return 1;
    case GL_FOG_START: v[0] = g_gl.fog_start; return 1;
    case GL_FOG_END: v[0] = g_gl.fog_end; return 1;
    case GL_FOG_MODE: v[0] = (float)g_gl.fog_mode; return 1;
    case GL_LIGHT_MODEL_AMBIENT: memcpy(v, g_gl.light_model_ambient, 16); return 4;
    case GL_LIGHT_MODEL_TWO_SIDE: v[0] = g_gl.two_side ? 1.0f : 0.0f; return 1;
    case GL_ALPHA_TEST_REF: v[0] = g_gl.alpha_ref; return 1;
    case GL_ALPHA_TEST_FUNC: v[0] = (float)g_gl.alpha_func; return 1;
    case GL_DEPTH_FUNC: v[0] = (float)g_gl.depth_func; return 1;
    case GL_BLEND_SRC: v[0] = (float)g_gl.blend_src; return 1;
    case GL_BLEND_DST: v[0] = (float)g_gl.blend_dst; return 1;
    case GL_MAX_TEXTURE_SIZE: v[0] = (float)SWGL_MAX_TEXTURE_SIZE; return 1;
    case GL_MAX_LIGHTS: v[0] = (float)SWGL_MAX_LIGHTS; return 1;
    case GL_MAX_CLIP_PLANES: v[0] = (float)SWGL_MAX_CLIP_PLANES; return 1;
    case GL_MAX_TEXTURE_UNITS: v[0] = (float)SWGL_MAX_TEX_UNITS; return 1;
    case GL_MAX_VIEWPORT_DIMS:
      v[0] = (float)SWGL_MAX_TEXTURE_SIZE;
      v[1] = (float)SWGL_MAX_TEXTURE_SIZE;
      return 2;
    case GL_MAX_ELEMENTS_VERTICES: v[0] = 65536.0f; return 1;
    case GL_MAX_ELEMENTS_INDICES: v[0] = 65536.0f; return 1;
    case GL_MAX_TEXTURE_ANISOTROPY: v[0] = 1.0f; return 1;
    case GL_MAX_VERTEX_UNITS_OES: v[0] = 0.0f; return 1;
    case GL_ALIASED_LINE_WIDTH_RANGE:
      v[0] = 1.0f;
      v[1] = 1.0f;
      return 2;
    case GL_ALIASED_POINT_SIZE_RANGE:
      v[0] = 1.0f;
      v[1] = 64.0f;
      return 2;
    case GL_NUM_COMPRESSED_TEXTURE_FORMATS: v[0] = 4.0f; return 1;
    case GL_COMPRESSED_TEXTURE_FORMATS:
      v[0] = (float)GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG;
      v[1] = (float)GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG;
      v[2] = (float)GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG;
      v[3] = (float)GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG;
      return 4;
    case GL_IMPLEMENTATION_COLOR_READ_FORMAT_OES: v[0] = (float)GL_RGBA; return 1;
    case GL_IMPLEMENTATION_COLOR_READ_TYPE_OES: v[0] = (float)GL_UNSIGNED_BYTE; return 1;
    case GL_RED_BITS: case GL_GREEN_BITS: case GL_BLUE_BITS: case GL_ALPHA_BITS:
      v[0] = 8.0f; return 1;
    case GL_DEPTH_BITS: v[0] = 24.0f; return 1;
    case GL_STENCIL_BITS: v[0] = 8.0f; return 1;
    case GL_SUBPIXEL_BITS: v[0] = 4.0f; return 1;
    case GL_SAMPLES: v[0] = 0.0f; return 1;
    case GL_SAMPLE_BUFFERS: v[0] = 0.0f; return 1;
    case GL_MATRIX_MODE: v[0] = (float)g_gl.matrix_mode; return 1;
    case GL_ACTIVE_TEXTURE: v[0] = (float)(GL_TEXTURE0 + g_gl.active_texture); return 1;
    case GL_CLIENT_ACTIVE_TEXTURE:
      v[0] = (float)(GL_TEXTURE0 + g_gl.client_active_texture);
      return 1;
    case GL_TEXTURE_BINDING_2D:
      v[0] = (float)g_gl.bound_tex[g_gl.active_texture];
      return 1;
    case GL_ARRAY_BUFFER_BINDING: v[0] = (float)g_gl.bound_array_buffer; return 1;
    case GL_ELEMENT_ARRAY_BUFFER_BINDING:
      v[0] = (float)g_gl.bound_element_buffer;
      return 1;
    case GL_FRAMEBUFFER_BINDING_OES: v[0] = (float)g_gl.cur_fbo; return 1;
    case GL_RENDERBUFFER_BINDING_OES: v[0] = (float)g_gl.cur_rbo; return 1;
    case GL_PACK_ALIGNMENT: v[0] = (float)g_gl.pack_alignment; return 1;
    case GL_UNPACK_ALIGNMENT: v[0] = (float)g_gl.unpack_alignment; return 1;
    case GL_DEPTH_WRITEMASK: v[0] = g_gl.depth_mask ? 1.0f : 0.0f; return 1;
    case GL_COLOR_WRITEMASK:
      for (int i = 0; i < 4; i++) v[i] = g_gl.color_mask[i] ? 1.0f : 0.0f;
      return 4;
    case GL_SHADE_MODEL: v[0] = (float)g_gl.shade_model; return 1;
    case GL_FRONT_FACE: v[0] = (float)g_gl.front_face; return 1;
    case GL_CULL_FACE_MODE: v[0] = (float)g_gl.cull_face; return 1;
    case GL_STENCIL_FUNC: v[0] = (float)g_gl.stencil_func; return 1;
    case GL_STENCIL_REF: v[0] = (float)g_gl.stencil_ref; return 1;
    case GL_STENCIL_VALUE_MASK: v[0] = (float)g_gl.stencil_value_mask; return 1;
    case GL_STENCIL_WRITEMASK: v[0] = (float)g_gl.stencil_write_mask; return 1;
    case GL_STENCIL_FAIL: v[0] = (float)g_gl.stencil_fail; return 1;
    case GL_STENCIL_PASS_DEPTH_FAIL: v[0] = (float)g_gl.stencil_zfail; return 1;
    case GL_STENCIL_PASS_DEPTH_PASS: v[0] = (float)g_gl.stencil_zpass; return 1;
    case GL_STENCIL_CLEAR_VALUE: v[0] = (float)g_gl.clear_stencil; return 1;
    default: return -1;
  }
}

static bool is_cap_pname(GLenum pname) {
  return cap_index(pname) >= 0 || pname == GL_TEXTURE_2D;
}

void swgl_gl_get_booleanv(GLenum pname, gaddr out) {
  uint8_t tmp[16];
  if (is_cap_pname(pname)) {
    tmp[0] = swgl_gl_is_enabled(pname) ? 1 : 0;
    write_bytes(out, tmp, 1);
    return;
  }
  if (pname == GL_DEPTH_WRITEMASK) {
    tmp[0] = g_gl.depth_mask ? 1 : 0;
    write_bytes(out, tmp, 1);
    return;
  }
  if (pname == GL_COLOR_WRITEMASK) {
    for (int i = 0; i < 4; i++) tmp[i] = g_gl.color_mask[i] ? 1 : 0;
    write_bytes(out, tmp, 4);
    return;
  }
  float v[16] = {0};
  int cnt = state_scalar(pname, v);
  if (cnt < 0) { swgl_set_error(GL_INVALID_ENUM); return; }
  for (int i = 0; i < cnt && i < 16; i++) tmp[i] = v[i] != 0.0f ? 1 : 0;
  write_bytes(out, tmp, cnt);
}

void swgl_gl_get_floatv(GLenum pname, gaddr out) {
  float v[16];
  int cnt = state_scalar(pname, v);
  if (cnt < 0) {
    if (is_cap_pname(pname)) {
      v[0] = swgl_gl_is_enabled(pname) ? 1.0f : 0.0f;
      write_floats(out, v, 1);
      return;
    }
    swgl_set_error(GL_INVALID_ENUM);
    return;
  }
  write_floats(out, v, cnt);
}

void swgl_gl_get_integerv(GLenum pname, gaddr out) {
  GLint iv[16];
  if (is_cap_pname(pname)) {
    iv[0] = swgl_gl_is_enabled(pname) ? 1 : 0;
    write_ints(out, iv, 1);
    return;
  }
  float v[16];
  int cnt = state_scalar(pname, v);
  if (cnt < 0) { swgl_set_error(GL_INVALID_ENUM); return; }
  for (int i = 0; i < cnt; i++) iv[i] = (GLint)v[i];
  write_ints(out, iv, cnt);
}

void swgl_gl_get_pointerv(GLenum pname, gaddr out) {
  uint32_t ptr = 0;
  switch (pname) {
    case GL_VERTEX_ARRAY_POINTER: ptr = g_gl.vertex_array.ptr; break;
    case GL_NORMAL_ARRAY_POINTER: ptr = g_gl.normal_array.ptr; break;
    case GL_COLOR_ARRAY_POINTER: ptr = g_gl.color_array.ptr; break;
    case GL_TEXTURE_COORD_ARRAY_POINTER:
      ptr = g_gl.texcoord_array[g_gl.client_active_texture].ptr;
      break;
    default: swgl_set_error(GL_INVALID_ENUM); return;
  }
  GuestMem *m = swgl_mem();
  if (!gmem_valid(m, out, 4)) { swgl_set_error(GL_INVALID_VALUE); return; }
  memcpy(m->arena + out, &ptr, 4);
}
