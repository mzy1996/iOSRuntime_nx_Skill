/**
 * @file swgl_raster.c
 * @brief Fixed-function vertex pipeline, clipping and rasterisation.
 *
 * Pipeline per draw call:
 *   client arrays / VBO -> modelview + projection -> eye space lighting and fog
 *   coordinate -> homogeneous frustum + user clip planes -> perspective divide
 *   -> viewport (GL bottom-left -> top-down window) -> 2D clip to the target
 *   -> fixed-point triangle fill (top-left rule) with perspective-correct
 *   interpolation -> per-fragment texture env, alpha test, stencil, depth, fog
 *   and blend.
 *
 * Triangles, lines, line strips/loops and points are supported. Polygon offsets
 * and anti-aliasing are ignored (spec allows no-op for the former on some
 * implementations, and the game does not depend on MSAA).
 */
#include "iosrt/swgl_internal.h"
#include "iosrt/log.h"

#include <stdlib.h>

#define TAG "swgl"

#define FP_SHIFT 4
#define FP_ONE (1 << FP_SHIFT)
#define FP_HALF (FP_ONE / 2)

/* Attribute slots interpolated across a triangle. */
enum {
  AT_INVW = 0,
  AT_R,
  AT_G,
  AT_B,
  AT_A,
  AT_U0,
  AT_V0,
  AT_U1,
  AT_V1,
  AT_FOG,
  AT_Z,
  AT_COUNT
};

typedef struct RVtx {
  float cx, cy, cz, cw; /* clip space */
  float ex, ey, ez;     /* eye space */
  float r, g, b, a;
  float u0, v0, u1, v1;
  float fog;
} RVtx;

uint64_t g_frame_tex_mask_lo, g_frame_tex_mask_hi;
unsigned g_black_draws;
unsigned g_black_tris, g_total_tris, g_black_frame, g_degen_tris;
float g_ctr_r, g_ctr_g, g_ctr_b; int g_ctr_tex, g_ctr_have;
int g_ctr_count; float g_ctr_maxarea; float g_ctr_a;

typedef struct SVtx {
  float x, y;       /* pixel coordinates, origin top-left */
  float z;          /* window depth (already depth-ranged) */
  float invw;
  float r, g, b, a; /* attribute / w */
  float u0, v0, u1, v1;
  float fog;        /* fog coordinate / w */
} SVtx;

typedef struct Frag {
  float z;
  float r, g, b, a;
  float u0, v0, u1, v1;
  float fog;
} Frag;

/* ------------------------------------------------------------ array reads */
enum { RD_NONE = 0, RD_FLOAT, RD_FIXED, RD_BYTE, RD_UBYTE, RD_SHORT, RD_USHORT };

static int read_type(GLenum type) {
  switch (type) {
    case GL_FLOAT: return RD_FLOAT;
    case GL_FIXED: return RD_FIXED;
    case GL_BYTE: return RD_BYTE;
    case GL_UNSIGNED_BYTE: return RD_UBYTE;
    case GL_SHORT: return RD_SHORT;
    case GL_UNSIGNED_SHORT: return RD_USHORT;
    default: return RD_NONE;
  }
}

static int type_bytes(int t) {
  switch (t) {
    case RD_BYTE:
    case RD_UBYTE: return 1;
    case RD_SHORT:
    case RD_USHORT: return 2;
    case RD_FLOAT:
    case RD_FIXED: return 4;
    default: return 0;
  }
}

static inline float rd_comp(const uint8_t *p, int type) {
  switch (type) {
    case RD_FLOAT: {
      float f;
      memcpy(&f, p, 4);
      return f;
    }
    case RD_FIXED: {
      int32_t v;
      memcpy(&v, p, 4);
      return (float)v * (1.0f / 65536.0f);
    }
    case RD_BYTE: return (float)*(const int8_t *)p;
    case RD_UBYTE: return (float)*p;
    case RD_SHORT: {
      int16_t v;
      memcpy(&v, p, 2);
      return (float)v;
    }
    case RD_USHORT: {
      uint16_t v;
      memcpy(&v, p, 2);
      return (float)v;
    }
    default: return 0.0f;
  }
}

/* Colour arrays: integer types are normalised to [0,1] (GL semantics). */
static inline float rd_color(const uint8_t *p, int type) {
  switch (type) {
    case RD_FLOAT: {
      float f;
      memcpy(&f, p, 4);
      return f;
    }
    case RD_FIXED: {
      int32_t v;
      memcpy(&v, p, 4);
      return (float)v * (1.0f / 65536.0f);
    }
    case RD_BYTE: return (float)*(const int8_t *)p * (1.0f / 127.0f);
    case RD_UBYTE: return (float)*p * (1.0f / 255.0f);
    case RD_SHORT: {
      int16_t v;
      memcpy(&v, p, 2);
      return (float)v * (1.0f / 32767.0f);
    }
    case RD_USHORT: {
      uint16_t v;
      memcpy(&v, p, 2);
      return (float)v * (1.0f / 65535.0f);
    }
    default: return 0.0f;
  }
}

typedef struct ArrayView {
  const uint8_t *base;
  int stride;
  int type;
  int size; /* components in the array */
} ArrayView;

typedef struct VtxInputs {
  ArrayView vtx, nrm, col, uv[SWGL_MAX_TEX_UNITS];
  bool has_vtx, has_nrm, has_col, has_uv[SWGL_MAX_TEX_UNITS];
  float current_color[4];
  float current_normal[3];
  float current_uv[SWGL_MAX_TEX_UNITS][4];
} VtxInputs;

/* ----------------------------------------------------------- draw context */
typedef struct DrawCtx {
  SwglTarget *t;
  int vx, vy, vw, vh;
  int sx0, sy0, sx1, sy1; /* scissor rect, top-down, exclusive */

  bool cull;
  GLenum cull_face;
  bool front_ccw;

  bool lighting, two_side, color_material;
  float mvp[16], mv[16], nrm[9];
  float texmat[SWGL_MAX_TEX_UNITS][16];
  bool texmat_identity[SWGL_MAX_TEX_UNITS];

  bool tex_on[SWGL_MAX_TEX_UNITS];
  SwglTexture *tex[SWGL_MAX_TEX_UNITS];
  SwglTexEnv env[SWGL_MAX_TEX_UNITS];

  bool flat;
  bool fog;
  GLenum fog_mode;
  float fog_density, fog_start, fog_end;
  float fog_color[4];

  bool alpha_test;
  GLenum alpha_func;
  float alpha_ref;

  bool depth_test;
  GLenum depth_func;
  bool depth_write;
  float depth_near, depth_far;

  bool stencil;
  GLenum stencil_func;
  int stencil_ref;
  uint32_t stencil_mask, stencil_wmask;
  GLenum stencil_fail, stencil_zfail, stencil_zpass;

  bool blend;
  GLenum blend_src, blend_dst;
  bool cmask[4];

  float line_width, point_size;

  float lm_ambient[4];
  SwglMaterial mat_front, mat_back;
  bool lights_on[SWGL_MAX_LIGHTS];
  SwglLight lights[SWGL_MAX_LIGHTS];
} DrawCtx;

/* --------------------------------------------------------------- helpers */
static int get_type(GLenum type) { return read_type(type); }

static bool build_view(const SwglArray *a, ArrayView *v) {
  memset(v, 0, sizeof(*v));
  int type = get_type(a->type);
  if (type == RD_NONE) return false;
  int ts = type_bytes(type);
  int stride = a->stride ? a->stride : ts * a->size;
  if (stride <= 0) return false;
  const uint8_t *base = NULL;
  if (a->buffer) {
    SwglBuffer *b = swgl_buffer_get(a->buffer);
    if (!b || !b->data || a->ptr > b->size) return false;
    base = b->data + a->ptr;
  } else {
    GuestMem *m = swgl_mem();
    if (!m->arena || a->ptr >= m->size) return false;
    base = m->arena + a->ptr;
  }
  v->base = base;
  v->stride = stride;
  v->type = type;
  v->size = a->size;
  return true;
}

/* Number of vertices addressable from the array's base without leaving its
 * allocation (guest arena for client arrays, host copy for VBOs). */
static size_t array_capacity(const SwglArray *a, const ArrayView *v) {
  int ts = type_bytes(v->type);
  if (!ts || !v->base) return 0;
  size_t avail;
  if (a->buffer) {
    SwglBuffer *b = swgl_buffer_get(a->buffer);
    if (!b || !b->data || a->ptr > b->size) return 0;
    avail = b->size - a->ptr;
  } else {
    GuestMem *m = swgl_mem();
    if (!m->arena || a->ptr >= m->size) return 0;
    avail = m->size - a->ptr;
  }
  size_t comp = (size_t)ts * (size_t)v->size;
  if (avail < comp) return 0;
  return (avail - comp) / (size_t)v->stride + 1;
}

static inline int32_t to_fp(float v) {
  if (!(v > -32768.0f && v < 32767.0f)) v = swgl_clampf(v, -32760.0f, 32760.0f);
  return (int32_t)(v * (float)FP_ONE + (v >= 0.0f ? 0.5f : -0.5f));
}

static inline int floor_shift(int32_t fp, int shift) {
  return fp >= 0 ? (fp >> shift) : -(((-fp) + (1 << shift) - 1) >> shift);
}

/* ------------------------------------------------------------- lighting */
static void light_vertex(const DrawCtx *d, const float n_eye[3], const float eye[3],
                         const float base_color[4], float out[4]) {
  float nx = n_eye[0], ny = n_eye[1], nz = n_eye[2];
  float nl = sqrtf(nx * nx + ny * ny + nz * nz);
  if (nl > 1e-12f) {
    nx /= nl;
    ny /= nl;
    nz /= nl;
  } else {
    nx = 0.0f;
    ny = 0.0f;
    nz = 1.0f;
  }

  const SwglMaterial *mat = &d->mat_front;
  float vx = -eye[0], vy = -eye[1], vz = -eye[2];
  float vl = sqrtf(vx * vx + vy * vy + vz * vz);
  if (vl > 1e-12f) {
    vx /= vl;
    vy /= vl;
    vz /= vl;
  }

  if (d->two_side) {
    /* Back-facing when the normal points away from the eye. */
    if (nx * vx + ny * vy + nz * vz < 0.0f) {
      nx = -nx;
      ny = -ny;
      nz = -nz;
      mat = &d->mat_back;
    }
  }

  float ma[4], md[4];
  memcpy(ma, mat->ambient, sizeof(ma));
  memcpy(md, mat->diffuse, sizeof(md));
  if (d->color_material) {
    for (int i = 0; i < 4; i++) {
      ma[i] = base_color[i];
      md[i] = base_color[i];
    }
  }

  float r = mat->emissive[0] + d->lm_ambient[0] * ma[0];
  float g = mat->emissive[1] + d->lm_ambient[1] * ma[1];
  float b = mat->emissive[2] + d->lm_ambient[2] * ma[2];
  float shin = mat->shininess;

  for (int i = 0; i < SWGL_MAX_LIGHTS; i++) {
    if (!d->lights_on[i]) continue;
    const SwglLight *L = &d->lights[i];
    float lx, ly, lz, atten = 1.0f;
    if (L->position[3] != 0.0f) {
      lx = L->position[0] - eye[0];
      ly = L->position[1] - eye[1];
      lz = L->position[2] - eye[2];
      float dist = sqrtf(lx * lx + ly * ly + lz * lz);
      if (dist > 1e-12f) {
        lx /= dist;
        ly /= dist;
        lz /= dist;
      } else {
        lx = 0.0f;
        ly = 0.0f;
        lz = 1.0f;
      }
      float denom = L->atten[0] + L->atten[1] * dist + L->atten[2] * dist * dist;
      atten = denom > 1e-12f ? 1.0f / denom : 0.0f;
    } else {
      lx = L->position[0];
      ly = L->position[1];
      lz = L->position[2];
      float len = sqrtf(lx * lx + ly * ly + lz * lz);
      if (len > 1e-12f) {
        lx /= len;
        ly /= len;
        lz /= len;
      } else {
        lx = 0.0f;
        ly = 0.0f;
        lz = 1.0f;
      }
    }

    if (L->spot_cutoff != 180.0f) {
      float sx = -lx, sy = -ly, sz = -lz;
      float dp = sx * L->spot_dir[0] + sy * L->spot_dir[1] + sz * L->spot_dir[2];
      float limit = cosf(L->spot_cutoff * (3.14159265358979323846f / 180.0f));
      if (dp <= limit) continue;
      if (L->spot_exponent > 0.0f) atten *= powf(dp, L->spot_exponent);
    }
    if (atten <= 0.0f) continue;

    float ndl = nx * lx + ny * ly + nz * lz;
    if (ndl <= 0.0f) {
      /* Ambient still applies to this light. */
      r += ma[0] * L->ambient[0];
      g += ma[1] * L->ambient[1];
      b += ma[2] * L->ambient[2];
      continue;
    }

    float a = atten;
    r += ma[0] * L->ambient[0] * a + md[0] * L->diffuse[0] * ndl * a;
    g += ma[1] * L->ambient[1] * a + md[1] * L->diffuse[1] * ndl * a;
    b += ma[2] * L->ambient[2] * a + md[2] * L->diffuse[2] * ndl * a;

    if (shin > 0.0f) {
      float hx = lx + vx, hy = ly + vy, hz = lz + vz;
      float hl = sqrtf(hx * hx + hy * hy + hz * hz);
      if (hl > 1e-12f) {
        hx /= hl;
        hy /= hl;
        hz /= hl;
        float ndh = nx * hx + ny * hy + nz * hz;
        if (ndh > 0.0f) {
          float spec = powf(ndh, shin);
          r += mat->specular[0] * L->specular[0] * spec * a;
          g += mat->specular[1] * L->specular[1] * spec * a;
          b += mat->specular[2] * L->specular[2] * spec * a;
        }
      }
    }
  }

  out[0] = swgl_clampf(r, 0.0f, 1.0f);
  out[1] = swgl_clampf(g, 0.0f, 1.0f);
  out[2] = swgl_clampf(b, 0.0f, 1.0f);
  out[3] = swgl_clampf(md[3], 0.0f, 1.0f);
}

/* ------------------------------------------------------------- vertex stage */
static void fetch_vertex(const DrawCtx *d, const VtxInputs *in, int idx, RVtx *out) {
  float pos[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  if (in->has_vtx) {
    const uint8_t *p = in->vtx.base + (size_t)idx * (size_t)in->vtx.stride;
    int sz = in->vtx.size;
    pos[0] = rd_comp(p, in->vtx.type);
    if (sz > 1) pos[1] = rd_comp(p + type_bytes(in->vtx.type), in->vtx.type);
    if (sz > 2) pos[2] = rd_comp(p + 2 * type_bytes(in->vtx.type), in->vtx.type);
    if (sz > 3) pos[3] = rd_comp(p + 3 * type_bytes(in->vtx.type), in->vtx.type);
  }

  float n[3];
  if (in->has_nrm) {
    const uint8_t *p = in->nrm.base + (size_t)idx * (size_t)in->nrm.stride;
    int ts = type_bytes(in->nrm.type);
    n[0] = rd_comp(p, in->nrm.type);
    n[1] = rd_comp(p + ts, in->nrm.type);
    n[2] = rd_comp(p + 2 * ts, in->nrm.type);
  } else {
    n[0] = in->current_normal[0];
    n[1] = in->current_normal[1];
    n[2] = in->current_normal[2];
  }

  float col[4];
  if (in->has_col) {
    const uint8_t *p = in->col.base + (size_t)idx * (size_t)in->col.stride;
    int ts = type_bytes(in->col.type);
    col[0] = rd_color(p, in->col.type);
    col[1] = rd_color(p + ts, in->col.type);
    col[2] = rd_color(p + 2 * ts, in->col.type);
    col[3] = (in->col.size >= 4) ? rd_color(p + 3 * ts, in->col.type) : 1.0f;
  } else {
    memcpy(col, in->current_color, sizeof(col));
  }

  float uv[SWGL_MAX_TEX_UNITS][2];
  for (int u = 0; u < SWGL_MAX_TEX_UNITS; u++) {
    if (in->has_uv[u]) {
      const uint8_t *p = in->uv[u].base + (size_t)idx * (size_t)in->uv[u].stride;
      int ts = type_bytes(in->uv[u].type);
      uv[u][0] = rd_comp(p, in->uv[u].type);
      uv[u][1] = rd_comp(p + ts, in->uv[u].type);
    } else {
      uv[u][0] = in->current_uv[u][0];
      uv[u][1] = in->current_uv[u][1];
    }
  }

  /* eye space */
  out->ex = d->mv[0] * pos[0] + d->mv[4] * pos[1] + d->mv[8] * pos[2] + d->mv[12] * pos[3];
  out->ey = d->mv[1] * pos[0] + d->mv[5] * pos[1] + d->mv[9] * pos[2] + d->mv[13] * pos[3];
  out->ez = d->mv[2] * pos[0] + d->mv[6] * pos[1] + d->mv[10] * pos[2] + d->mv[14] * pos[3];
  /* clip space = projection * eye */
  const float *p = d->mvp; /* combined projection*modelview */
  out->cx = p[0] * pos[0] + p[4] * pos[1] + p[8] * pos[2] + p[12] * pos[3];
  out->cy = p[1] * pos[0] + p[5] * pos[1] + p[9] * pos[2] + p[13] * pos[3];
  out->cz = p[2] * pos[0] + p[6] * pos[1] + p[10] * pos[2] + p[14] * pos[3];
  out->cw = p[3] * pos[0] + p[7] * pos[1] + p[11] * pos[2] + p[15] * pos[3];

  if (d->lighting) {
    float nn[3];
    nn[0] = d->nrm[0] * n[0] + d->nrm[1] * n[1] + d->nrm[2] * n[2];
    nn[1] = d->nrm[3] * n[0] + d->nrm[4] * n[1] + d->nrm[5] * n[2];
    nn[2] = d->nrm[6] * n[0] + d->nrm[7] * n[1] + d->nrm[8] * n[2];
    float eye[3] = {out->ex, out->ey, out->ez};
    float lit[4];
    light_vertex(d, nn, eye, col, lit);
    out->r = lit[0];
    out->g = lit[1];
    out->b = lit[2];
    out->a = lit[3];
  } else {
    out->r = col[0];
    out->g = col[1];
    out->b = col[2];
    out->a = col[3];
  }

  for (int u = 0; u < SWGL_MAX_TEX_UNITS; u++) {
    float s = uv[u][0], t = uv[u][1];
    if (!d->texmat_identity[u]) {
      const float *m = d->texmat[u];
      float ns = m[0] * s + m[4] * t + m[12];
      float nt = m[1] * s + m[5] * t + m[13];
      float q = m[3] * s + m[7] * t + m[15];
      if (q != 0.0f && q != 1.0f) {
        ns /= q;
        nt /= q;
      }
      s = ns;
      t = nt;
    }
    if (u == 0) {
      out->u0 = s;
      out->v0 = t;
    } else {
      out->u1 = s;
      out->v1 = t;
    }
  }
  out->fog = fabsf(out->ez);
}

/* ---------------------------------------------------------------- clipping */
static inline float plane_distance(const RVtx *v, int plane, bool eye) {
  if (eye) {
    const float *p = g_gl.clip_plane[plane];
    return p[0] * v->ex + p[1] * v->ey + p[2] * v->ez + p[3];
  }
  switch (plane) {
    case 0: return v->cx + v->cw;
    case 1: return v->cw - v->cx;
    case 2: return v->cy + v->cw;
    case 3: return v->cw - v->cy;
    case 4: return v->cz + v->cw;
    case 5: return v->cw - v->cz;
    default: return 1.0f;
  }
}

static void lerp_vtx(RVtx *out, const RVtx *a, const RVtx *b, float t) {
  const float *pa = (const float *)a;
  const float *pb = (const float *)b;
  float *po = (float *)out;
  for (size_t i = 0; i < sizeof(RVtx) / sizeof(float); i++) po[i] = pa[i] + (pb[i] - pa[i]) * t;
}

static int clip_plane_poly(const RVtx *in, int n, RVtx *out, int plane, bool eye) {
  int m = 0;
  for (int i = 0; i < n; i++) {
    const RVtx *a = &in[i];
    const RVtx *b = &in[(i + 1) % n];
    float da = plane_distance(a, plane, eye);
    float db = plane_distance(b, plane, eye);
    if (da >= 0.0f) out[m++] = *a;
    if ((da >= 0.0f) != (db >= 0.0f)) {
      float t = da / (da - db);
      lerp_vtx(&out[m++], a, b, t);
    }
  }
  return m;
}

/* Clip a convex polygon against the frustum and enabled user clip planes. */
static int clip_polygon(const RVtx *in, int n, RVtx *out, RVtx *tmp) {
  int count = n;
  memcpy(out, in, sizeof(RVtx) * (size_t)n);
  for (int plane = 0; plane < 6 && count > 0; plane++) {
    count = clip_plane_poly(out, count, tmp, plane, false);
    memcpy(out, tmp, sizeof(RVtx) * (size_t)count);
  }
  for (int plane = 0; plane < SWGL_MAX_CLIP_PLANES && count > 0; plane++) {
    if (!g_gl.clip_enabled[plane]) continue;
    if (g_gl.clip_plane[plane][0] == 0.0f && g_gl.clip_plane[plane][1] == 0.0f &&
        g_gl.clip_plane[plane][2] == 0.0f && g_gl.clip_plane[plane][3] == 0.0f)
      continue;
    count = clip_plane_poly(out, count, tmp, plane, true);
    memcpy(out, tmp, sizeof(RVtx) * (size_t)count);
  }
  return count;
}

/* ------------------------------------------------------- fragment shading */
static inline bool depth_test_pass(GLenum func, float z, float ref) {
  switch (func) {
    case GL_NEVER: return false;
    case GL_LESS: return z < ref;
    case GL_EQUAL: return z == ref;
    case GL_LEQUAL: return z <= ref;
    case GL_GREATER: return z > ref;
    case GL_NOTEQUAL: return z != ref;
    case GL_GEQUAL: return z >= ref;
    case GL_ALWAYS:
    default: return true;
  }
}

static inline bool alpha_pass(GLenum func, float a, float ref) {
  switch (func) {
    case GL_NEVER: return false;
    case GL_LESS: return a < ref;
    case GL_EQUAL: return a == ref;
    case GL_LEQUAL: return a <= ref;
    case GL_GREATER: return a > ref;
    case GL_NOTEQUAL: return a != ref;
    case GL_GEQUAL: return a >= ref;
    case GL_ALWAYS:
    default: return true;
  }
}

static inline bool stencil_pass(GLenum func, uint32_t ref, uint32_t val) {
  switch (func) {
    case GL_NEVER: return false;
    case GL_LESS: return val < ref;
    case GL_EQUAL: return val == ref;
    case GL_LEQUAL: return val <= ref;
    case GL_GREATER: return val > ref;
    case GL_NOTEQUAL: return val != ref;
    case GL_GEQUAL: return val >= ref;
    case GL_ALWAYS:
    default: return true;
  }
}

static inline uint8_t stencil_apply(GLenum op, uint8_t val, uint8_t ref) {
  switch (op) {
    case GL_REPLACE: return ref;
    case GL_INCR: return val == 0xFF ? 0xFF : (uint8_t)(val + 1);
    case GL_DECR: return val == 0 ? 0 : (uint8_t)(val - 1);
    case GL_INVERT: return (uint8_t)~val;
    case GL_INCR_WRAP: return (uint8_t)(val + 1);
    case GL_DECR_WRAP: return (uint8_t)(val - 1);
    case GL_KEEP:
    default: return val;
  }
}

static inline void unpack_rgba(uint32_t c, float out[4]) {
  out[0] = (float)(c & 0xFF) * (1.0f / 255.0f);
  out[1] = (float)((c >> 8) & 0xFF) * (1.0f / 255.0f);
  out[2] = (float)((c >> 16) & 0xFF) * (1.0f / 255.0f);
  out[3] = (float)((c >> 24) & 0xFF) * (1.0f / 255.0f);
}

/* Evaluate one COMBINE source operand. */
static inline void combine_arg(GLenum src, GLenum op, const float texel[4],
                               const float constant[4], const float primary[4],
                               const float previous[4], float out[4]) {
  const float *s = previous;
  switch (src) {
    case GL_TEXTURE: s = texel; break;
    case GL_CONSTANT: s = constant; break;
    case GL_PRIMARY_COLOR: s = primary; break;
    case GL_PREVIOUS:
    default: s = previous; break;
  }
  switch (op) {
    case GL_SRC_COLOR:
      out[0] = s[0];
      out[1] = s[1];
      out[2] = s[2];
      out[3] = s[3];
      break;
    case GL_ONE_MINUS_SRC_COLOR:
      out[0] = 1.0f - s[0];
      out[1] = 1.0f - s[1];
      out[2] = 1.0f - s[2];
      out[3] = 1.0f - s[3];
      break;
    case GL_SRC_ALPHA:
      out[0] = out[1] = out[2] = out[3] = s[3];
      break;
    case GL_ONE_MINUS_SRC_ALPHA:
      out[0] = out[1] = out[2] = out[3] = 1.0f - s[3];
      break;
    default:
      out[0] = s[0];
      out[1] = s[1];
      out[2] = s[2];
      out[3] = s[3];
      break;
  }
}

static void texture_env_apply(const SwglTexEnv *e, uint32_t texel, const float primary[4],
                              float col[4]) {
  float t[4];
  unpack_rgba(texel, t);
  switch (e->mode) {
    case GL_REPLACE:
      col[0] = t[0];
      col[1] = t[1];
      col[2] = t[2];
      col[3] = t[3];
      break;
    case GL_DECAL:
      col[0] = col[0] * (1.0f - t[3]) + t[0] * t[3];
      col[1] = col[1] * (1.0f - t[3]) + t[1] * t[3];
      col[2] = col[2] * (1.0f - t[3]) + t[2] * t[3];
      break;
    case GL_BLEND:
      col[0] = col[0] * (1.0f - t[0]) + e->color[0] * t[0];
      col[1] = col[1] * (1.0f - t[1]) + e->color[1] * t[1];
      col[2] = col[2] * (1.0f - t[2]) + e->color[2] * t[2];
      col[3] *= t[3];
      break;
    case GL_ADD:
      col[0] += t[0];
      col[1] += t[1];
      col[2] += t[2];
      col[3] *= t[3];
      break;
    case GL_COMBINE: {
      float a0[4], a1[4], a2[4];
      combine_arg(e->rgb_src[0], e->rgb_op[0], t, e->color, primary, col, a0);
      combine_arg(e->rgb_src[1], e->rgb_op[1], t, e->color, primary, col, a1);
      combine_arg(e->rgb_src[2], e->rgb_op[2], t, e->color, primary, col, a2);
      float res[3] = {col[0], col[1], col[2]};
      switch (e->combine_rgb) {
        case GL_REPLACE:
          res[0] = a0[0];
          res[1] = a0[1];
          res[2] = a0[2];
          break;
        case GL_ADD:
          res[0] = a0[0] + a1[0];
          res[1] = a0[1] + a1[1];
          res[2] = a0[2] + a1[2];
          break;
        case GL_ADD_SIGNED:
          res[0] = a0[0] + a1[0] - 0.5f;
          res[1] = a0[1] + a1[1] - 0.5f;
          res[2] = a0[2] + a1[2] - 0.5f;
          break;
        case GL_SUBTRACT:
          res[0] = a0[0] - a1[0];
          res[1] = a0[1] - a1[1];
          res[2] = a0[2] - a1[2];
          break;
        case GL_INTERPOLATE:
          res[0] = a0[0] * a2[3] + a1[0] * (1.0f - a2[3]);
          res[1] = a0[1] * a2[3] + a1[1] * (1.0f - a2[3]);
          res[2] = a0[2] * a2[3] + a1[2] * (1.0f - a2[3]);
          break;
        case GL_MODULATE:
        default:
          res[0] = a0[0] * a1[0];
          res[1] = a0[1] * a1[1];
          res[2] = a0[2] * a1[2];
          break;
      }
      float scale = e->rgb_scale != 0.0f ? e->rgb_scale : 1.0f;
      col[0] = res[0] * scale;
      col[1] = res[1] * scale;
      col[2] = res[2] * scale;

      combine_arg(e->alpha_src[0], e->alpha_op[0], t, e->color, primary, col, a0);
      combine_arg(e->alpha_src[1], e->alpha_op[1], t, e->color, primary, col, a1);
      combine_arg(e->alpha_src[2], e->alpha_op[2], t, e->color, primary, col, a2);
      float ar = col[3];
      switch (e->combine_alpha) {
        case GL_REPLACE: ar = a0[3]; break;
        case GL_ADD: ar = a0[3] + a1[3]; break;
        case GL_ADD_SIGNED: ar = a0[3] + a1[3] - 0.5f; break;
        case GL_SUBTRACT: ar = a0[3] - a1[3]; break;
        case GL_INTERPOLATE: ar = a0[3] * a2[3] + a1[3] * (1.0f - a2[3]); break;
        case GL_MODULATE:
        default: ar = a0[3] * a1[3]; break;
      }
      col[3] = ar * (e->alpha_scale != 0.0f ? e->alpha_scale : 1.0f);
      break;
    }
    case GL_MODULATE:
    default:
      col[0] *= t[0];
      col[1] *= t[1];
      col[2] *= t[2];
      col[3] *= t[3];
      break;
  }
}

static inline float blend_factor(GLenum f, const float s[4], const float d[4], int ch) {
  switch (f) {
    case GL_ZERO: return 0.0f;
    case GL_ONE: return 1.0f;
    case GL_SRC_COLOR: return s[ch];
    case GL_ONE_MINUS_SRC_COLOR: return 1.0f - s[ch];
    case GL_DST_COLOR: return d[ch];
    case GL_ONE_MINUS_DST_COLOR: return 1.0f - d[ch];
    case GL_SRC_ALPHA: return s[3];
    case GL_ONE_MINUS_SRC_ALPHA: return 1.0f - s[3];
    case GL_DST_ALPHA: return d[3];
    case GL_ONE_MINUS_DST_ALPHA: return 1.0f - d[3];
    case GL_SRC_ALPHA_SATURATE:
      if (ch == 3) return 1.0f;
      return s[3] < (1.0f - d[3]) ? s[3] : (1.0f - d[3]);
    default: return 1.0f;
  }
}

static inline float fog_factor(const DrawCtx *d, float coord) {
  float f;
  switch (d->fog_mode) {
    case GL_LINEAR: {
      if (d->fog_end != d->fog_start)
        f = (d->fog_end - coord) * (1.0f / (d->fog_end - d->fog_start));
      else
        f = 0.0f;
      break;
    }
    case GL_EXP2: {
      float t = d->fog_density * coord;
      f = expf(-(t * t));
      break;
    }
    case GL_EXP:
    default:
      f = expf(-d->fog_density * coord);
      break;
  }
  return swgl_clampf(f, 0.0f, 1.0f);
}

/* Shade one fragment and write it. */
#if defined(__GNUC__)
__attribute__((always_inline))
#endif
static inline void frag_shade(const DrawCtx *d, int x, int y, const Frag *f,
                              int level0, bool lin0, int level1, bool lin1) {
  SwglTarget *t = d->t;
  size_t off = (size_t)y * (size_t)t->w + (size_t)x;
  float z = swgl_clampf(f->z, 0.0f, 1.0f);
  bool have_depth = d->depth_test && t->depth != NULL;

  /* Early depth rejection is only safe when no stencil side effects can
   * happen for this fragment. */
  if (have_depth && !d->stencil) {
    if (!depth_test_pass(d->depth_func, z, t->depth[off])) return;
  }

  float col[4] = {f->r, f->g, f->b, f->a};
  for (int u = 0; u < SWGL_MAX_TEX_UNITS; u++) {
    if (!d->tex_on[u] || !d->tex[u]) continue;
    uint32_t texel = swgl_sample_texture(d->tex[u], u == 0 ? level0 : level1,
                                         u == 0 ? f->u0 : f->u1,
                                         u == 0 ? f->v0 : f->v1,
                                         u == 0 ? lin0 : lin1);
    const SwglTexEnv *e = &d->env[u];
    if (e->mode == GL_MODULATE) {
      const float k = 1.0f / 255.0f;
      col[0] *= (float)(texel & 0xFF) * k;
      col[1] *= (float)((texel >> 8) & 0xFF) * k;
      col[2] *= (float)((texel >> 16) & 0xFF) * k;
      col[3] *= (float)((texel >> 24) & 0xFF) * k;
    } else if (e->mode == GL_REPLACE) {
      const float k = 1.0f / 255.0f;
      col[0] = (float)(texel & 0xFF) * k;
      col[1] = (float)((texel >> 8) & 0xFF) * k;
      col[2] = (float)((texel >> 16) & 0xFF) * k;
      col[3] = (float)((texel >> 24) & 0xFF) * k;
    } else {
      texture_env_apply(e, texel, col, col);
    }
  }

  if (d->alpha_test && !alpha_pass(d->alpha_func, col[3], d->alpha_ref)) return;

  if (d->stencil && t->stencil) {
    uint8_t *sp = &t->stencil[off];
    uint32_t mask = d->stencil_mask & 0xFFu;
    uint32_t ref = (uint32_t)d->stencil_ref & mask;
    uint32_t val = (uint32_t)(*sp) & mask;
    bool spass = stencil_pass(d->stencil_func, ref, val);
    bool dpass = have_depth ? depth_test_pass(d->depth_func, z, t->depth[off]) : true;
    GLenum op = spass ? (dpass ? d->stencil_zpass : d->stencil_zfail) : d->stencil_fail;
    uint8_t nv = stencil_apply(op, *sp, (uint8_t)((uint32_t)d->stencil_ref & 0xFFu));
    uint32_t wm = d->stencil_wmask & 0xFFu;
    *sp = (uint8_t)(((uint32_t)*sp & ~wm) | ((uint32_t)nv & wm));
    if (!spass) return;
    if (!dpass) return;
  }

  if (d->depth_write && have_depth) t->depth[off] = z;

  if (d->fog) {
    float ff = fog_factor(d, f->fog);
    col[0] = col[0] * ff + d->fog_color[0] * (1.0f - ff);
    col[1] = col[1] * ff + d->fog_color[1] * (1.0f - ff);
    col[2] = col[2] * ff + d->fog_color[2] * (1.0f - ff);
  }

  float out[4] = {swgl_clampf(col[0], 0.0f, 1.0f), swgl_clampf(col[1], 0.0f, 1.0f),
                  swgl_clampf(col[2], 0.0f, 1.0f), swgl_clampf(col[3], 0.0f, 1.0f)};
  uint32_t px = t->color[off];
  if (d->blend) {
    float dst[4];
    unpack_rgba(px, dst);
    float sf[4], df[4];
    for (int i = 0; i < 4; i++) {
      sf[i] = blend_factor(d->blend_src, out, dst, i);
      df[i] = blend_factor(d->blend_dst, out, dst, i);
    }
    for (int i = 0; i < 4; i++) out[i] = out[i] * sf[i] + dst[i] * df[i];
    out[0] = swgl_clampf(out[0], 0.0f, 1.0f);
    out[1] = swgl_clampf(out[1], 0.0f, 1.0f);
    out[2] = swgl_clampf(out[2], 0.0f, 1.0f);
    out[3] = swgl_clampf(out[3], 0.0f, 1.0f);
  }
  int nr = swgl_clamp255(out[0] * 255.0f);
  int ng = swgl_clamp255(out[1] * 255.0f);
  int nb = swgl_clamp255(out[2] * 255.0f);
  int na = swgl_clamp255(out[3] * 255.0f);
  uint32_t dst = px;
  int dr = (int)(dst & 0xFF), dg = (int)((dst >> 8) & 0xFF);
  int db = (int)((dst >> 16) & 0xFF), da = (int)((dst >> 24) & 0xFF);
  int fr = d->cmask[0] ? nr : dr;
  int fg = d->cmask[1] ? ng : dg;
  int fb = d->cmask[2] ? nb : db;
  int fa = d->cmask[3] ? na : da;
  t->color[off] = swgl_pack_rgba(fr, fg, fb, fa);
}

/* ------------------------------------------------------------ triangle fill */
/* ZI_TRACE_FULLSCREEN: report triangles whose screen bounding box covers almost
 * the whole viewport together with their vertex colour (finds a black overlay). */
/* ZI_TRACE_DRAW: when a viewport-covering triangle is rasterised, log the guest
 * return address of the GL draw call that produced it - that identifies the
 * game function drawing the overlay. */
/* ZI_TRACE_BLACKVTX: count every triangle whose vertex colour is black, per
 * presented frame - the black overlay is drawn as strips, so a bbox filter
 * misses most of it. */
/* Count degenerate (sub-2px on one edge) triangles per frame. */
void g_count_degen(float w, float h) {
  extern unsigned g_degen_tris;
  if (w < 2.0f && h < 2.0f) g_degen_tris++;
}

void g_count_black_tri(float r, float g, float b) {
  static int on = -1;
  if (on < 0) on = getenv("ZI_TRACE_BLACKVTX") ? 1 : 0;
  if (!on) return;
  extern unsigned g_swgl_present_count;
  extern unsigned g_black_tris, g_total_tris;
  extern unsigned g_black_frame;
  if (g_black_frame != g_swgl_present_count) {
    if (g_black_frame)
      LOGW("gl", "present %u: black=%u total=%u degen=%u", g_black_frame, g_black_tris,
           g_total_tris, g_degen_tris);
    g_black_frame = g_swgl_present_count;
    g_black_tris = 0;
    g_total_tris = 0;
  }
  g_total_tris++;
  if (r > 0.02f || g > 0.02f || b > 0.02f) return;
  g_black_tris++;
}

static void trace_draw_caller(const SVtx *a, const SVtx *bb, const SVtx *c) {
  static int on = -1;
  if (on < 0) on = getenv("ZI_TRACE_DRAW") ? 1 : 0;
  if (!on) return;
  float minx = a->x < bb->x ? (a->x < c->x ? a->x : c->x) : (bb->x < c->x ? bb->x : c->x);
  float maxx = a->x > bb->x ? (a->x > c->x ? a->x : c->x) : (bb->x > c->x ? bb->x : c->x);
  float miny = a->y < bb->y ? (a->y < c->y ? a->y : c->y) : (bb->y < c->y ? bb->y : c->y);
  float maxy = a->y > bb->y ? (a->y > c->y ? a->y : c->y) : (bb->y > c->y ? bb->y : c->y);
  if (maxx - minx < 0.9f * g_gl.width || maxy - miny < 0.9f * g_gl.height) return;
  extern Cpu *g_cpu;
  extern GuestMem *g_guest_mem;
  float r = a->r * a->invw, g = a->g * a->invw, b = a->b * a->invw;
  /* Only the black covering quad matters here. */
  if (r > 0.05f || g > 0.05f || b > 0.05f) return;
  (void)0;
  /* Count how many times per frame this black overlay is painted: repeated
   * 59%-black coverage is what drives the picture to zero. */
  {
    extern unsigned g_swgl_present_count;
    extern unsigned g_black_draws;
    static unsigned last;
    if (last != g_swgl_present_count) {
      if (last && g_black_draws > 1)
        LOGW("gl", "present %u painted the black overlay %u times", last, g_black_draws);
      last = g_swgl_present_count;
      g_black_draws = 0;
    }
    g_black_draws++;
    if (g_black_draws > 8) return;
  }
  LOGW("gl", "black fullscreen draw lr=%08x a=%g tex=%d blend=%d src=0x%x dst=0x%x dmask=%d",
       g_cpu ? (unsigned)g_cpu->r[14] : 0u, a->a * a->invw,
       (int)g_gl.bound_tex[g_gl.active_texture < SWGL_MAX_TEX_UNITS ? g_gl.active_texture : 0],
       (int)g_gl.blend_enabled, (unsigned)g_gl.blend_src, (unsigned)g_gl.blend_dst,
       (int)g_gl.depth_mask);
  /* Walk the guest stack looking for return addresses inside __text, to find
   * the game-level caller of the draw. */
  if (g_cpu && g_guest_mem) {
    uint32_t sp = g_cpu->r[13];
    LOGW("gl", "  stack scan from %08x:", sp);
    for (int i = 0; i < 96; i++) {
      uint32_t v = 0;
      if (sp + (uint32_t)i * 4 + 4 > g_guest_mem->size) break;
      gmem_read(g_guest_mem, sp + (uint32_t)i * 4, &v, 4);
      if (v >= 0x2160u && v < 0x3ee900u) LOGW("gl", "    [sp+%d] = %08x", i * 4, v);
    }
  }
}

static void trace_fullscreen(const SVtx *a, const SVtx *b, const SVtx *c) {
  static int on = -1; static int shown;
  if (on < 0) on = getenv("ZI_TRACE_FULLSCREEN") ? 1 : 0;
  if (!on || shown > 6) return;
  float minx = a->x < b->x ? (a->x < c->x ? a->x : c->x) : (b->x < c->x ? b->x : c->x);
  float maxx = a->x > b->x ? (a->x > c->x ? a->x : c->x) : (b->x > c->x ? b->x : c->x);
  float miny = a->y < b->y ? (a->y < c->y ? a->y : c->y) : (b->y < c->y ? b->y : c->y);
  float maxy = a->y > b->y ? (a->y > c->y ? a->y : c->y) : (b->y > c->y ? b->y : c->y);
  if (maxx - minx < 0.9f * g_gl.width || maxy - miny < 0.9f * g_gl.height) return;
  shown++;
  LOGW("gl", "fullscreen tri: rgba=(%g %g %g %g) bbox=(%g,%g)-(%g,%g) tex=%d",
       a->r * a->invw, a->g * a->invw, a->b * a->invw, a->a * a->invw, minx, miny, maxx, maxy,
       (int)g_gl.bound_tex[g_gl.active_texture]);
}

static void raster_triangle(DrawCtx *d, const SVtx *s0, const SVtx *s1, const SVtx *s2,
                            int level0, bool lin0, int level1, bool lin1) {
  trace_fullscreen(s0, s1, s2);
  trace_draw_caller(s0, s1, s2);
  {
    /* ZI_SKIP_MISSING_TEX: diagnostic/workaround - do not draw triangles whose
     * bound texture no longer exists.  Sampling those returns white, and a sprite
     * with a black vertex colour then paints a solid black cover. */
    static int smt = -1;
    if (smt < 0) smt = getenv("ZI_SKIP_MISSING_TEX") ? 1 : 0;
    if (smt && g_gl.tex_enabled[0]) {
      uint32_t bt2 = g_gl.bound_tex[g_gl.active_texture < SWGL_MAX_TEX_UNITS ? g_gl.active_texture : 0];
      if (bt2 != 0 && !swgl_tex_get(bt2)) return;
    }
  }
  {
    /* ZI_TRACE_GLYPH=<texid>: dump the screen quad and UV rect of triangles that
     * sample one texture - used to see whether glyph quads get sane UVs. */
    static long want = -2;
    if (want == -2) {
      const char *e = getenv("ZI_TRACE_GLYPH");
      want = e ? strtol(e, NULL, 0) : -1;
    }
    uint32_t bt = g_gl.bound_tex[g_gl.active_texture < SWGL_MAX_TEX_UNITS ? g_gl.active_texture : 0];
    if (want >= 0 && (long)bt == want) {
      static int shown;
      if (shown < 8) {
        shown++;
        LOGW("gl", "glyph tri: xy=(%g,%g)(%g,%g)(%g,%g) uv0=(%g,%g)(%g,%g)(%g,%g) uv1=(%g,%g)(%g,%g)(%g,%g)",
             s0->x, s0->y, s1->x, s1->y, s2->x, s2->y,
             s0->u0 * s0->invw, s0->v0 * s0->invw, s1->u0 * s1->invw, s1->v0 * s1->invw,
             s2->u0 * s2->invw, s2->v0 * s2->invw,
             s0->u1 * s0->invw, s0->v1 * s0->invw, s1->u1 * s1->invw, s1->v1 * s1->invw,
             s2->u1 * s2->invw, s2->v1 * s2->invw);
      }
    }
  }
  g_count_black_tri(s0->r * s0->invw, s0->g * s0->invw, s0->b * s0->invw);
  {
    float bx1 = s0->x, bx2 = s0->x, by1 = s0->y, by2 = s0->y;
    if (s1->x < bx1) bx1 = s1->x;
    if (s1->x > bx2) bx2 = s1->x;
    if (s2->x < bx1) bx1 = s2->x;
    if (s2->x > bx2) bx2 = s2->x;
    if (s1->y < by1) by1 = s1->y;
    if (s1->y > by2) by2 = s1->y;
    if (s2->y < by1) by1 = s2->y;
    if (s2->y > by2) by2 = s2->y;
    g_count_degen(bx2 - bx1, by2 - by1);
  }
  {
    /* ZI_SKIP_BLACK: diagnostic/workaround - drop large black triangles, which
     * in this game are the full-screen effect layer that blacks out the level. */
    static int sb = -1;
    if (sb < 0) sb = getenv("ZI_SKIP_BLACK") ? 1 : 0;
    if (sb) {
      float r = s0->r * s0->invw, g = s0->g * s0->invw, b = s0->b * s0->invw;
      if (r < 0.02f && g < 0.02f && b < 0.02f) {
        float minx = s0->x < s1->x ? (s0->x < s2->x ? s0->x : s2->x) : (s1->x < s2->x ? s1->x : s2->x);
        float maxx = s0->x > s1->x ? (s0->x > s2->x ? s0->x : s2->x) : (s1->x > s2->x ? s1->x : s2->x);
        float miny = s0->y < s1->y ? (s0->y < s2->y ? s0->y : s2->y) : (s1->y < s2->y ? s1->y : s2->y);
        float maxy = s0->y > s1->y ? (s0->y > s2->y ? s0->y : s2->y) : (s1->y > s2->y ? s1->y : s2->y);
        float area = (maxx - minx) * (maxy - miny);
        if (area >= 0.4f * (float)g_gl.width * (float)g_gl.height) return;
      }
    }
  }
  {
    /* Remember the last triangle covering the screen centre, for the presenter
     * to report: tells us what the viewer actually sees there. */
    float ax = s0->x, ay = s0->y, bx = s1->x, by = s1->y, cx = s2->x, cy = s2->y;
    {
      float minx = ax < bx ? (ax < cx ? ax : cx) : (bx < cx ? bx : cx);
      float maxx = ax > bx ? (ax > cx ? ax : cx) : (bx > cx ? bx : cx);
      float miny = ay < by ? (ay < cy ? ay : cy) : (by < cy ? by : cy);
      float maxy = ay > by ? (ay > cy ? ay : cy) : (by > cy ? by : cy);
      if (384.0f >= minx && 384.0f <= maxx && 512.0f >= miny && 512.0f <= maxy) {
        /* ZI_TRACE_CENTR2: log what this triangle actually paints at the screen
         * centre (sampled texel * vertex colour), in draw order. */
        {
          static int on = -1;
          if (on < 0) on = getenv("ZI_TRACE_CENTR2") ? 1 : 0;
          if (on) {
            extern unsigned g_swgl_present_count;
            static long want = -2;
            if (want == -2) {
              const char *e = getenv("ZI_TRACE_CENTR2");
              want = strtol(e, NULL, 0);
            }
            if ((long)g_swgl_present_count >= want && g_swgl_present_count <= want + 1) {
              float e0 = (by - cy) * (ax - cx) + (cx - bx) * (ay - cy);
              float w0 = ((by - cy) * (384.0f - cx) + (cx - bx) * (512.0f - cy)) / e0;
              float w1 = ((cy - ay) * (384.0f - cx) + (ax - cx) * (512.0f - cy)) / e0;
              float w2 = 1.0f - w0 - w1;
              float u = (w0 * s0->u0 + w1 * s1->u0 + w2 * s2->u0) /
                        (w0 * s0->invw + w1 * s1->invw + w2 * s2->invw);
              float v = (w0 * s0->v0 + w1 * s1->v0 + w2 * s2->v0) /
                        (w0 * s0->invw + w1 * s1->invw + w2 * s2->invw);
              uint32_t texid =
                  g_gl.bound_tex[g_gl.active_texture < SWGL_MAX_TEX_UNITS ? g_gl.active_texture : 0];
              SwglTexture *t = g_gl.tex_enabled[0] ? swgl_tex_get(texid) : NULL;
              uint32_t texel = t ? swgl_sample_texture(t, 0, u, v, false) : 0xFFFFFFFFu;
              LOGW("gl", "centr2: tex=%u found=%d %dx%d px=%d texel=%08x rgba=(%g %g %g %g)",
                   texid, t ? 1 : 0, t ? t->level[0].w : 0, t ? t->level[0].h : 0,
                   (t && t->level[0].pixels) ? 1 : 0, texel, s0->r * s0->invw, s0->g * s0->invw,
                   s0->b * s0->invw, s0->a * s0->invw);
            }
          }
        }
        g_ctr_r = s0->r * s0->invw;
        g_ctr_g = s0->g * s0->invw;
        g_ctr_b = s0->b * s0->invw;
        g_ctr_tex = (int)g_gl.bound_tex[g_gl.active_texture];
        g_ctr_a = s0->a * s0->invw;
        g_ctr_have = 1;
        g_ctr_count++;
        {
          float minx = ax < bx ? (ax < cx ? ax : cx) : (bx < cx ? bx : cx);
          float maxx = ax > bx ? (ax > cx ? ax : cx) : (bx > cx ? bx : cx);
          float miny = ay < by ? (ay < cy ? ay : cy) : (by < cy ? by : cy);
          float maxy = ay > by ? (ay > cy ? ay : cy) : (by > cy ? by : cy);
          float area = (maxx - minx) * (maxy - miny);
          if (area > g_ctr_maxarea) g_ctr_maxarea = area;
        }
      }
    }
  }
  /* ZI_SKIP_OVERLAY: diagnostic - drop viewport-covering triangles so we can
   * see whether the full-screen overlay is what blacks out the level. */
  {
    static int skip = -1;
    if (skip < 0) skip = getenv("ZI_SKIP_OVERLAY") ? 1 : 0;
    if (skip) {
      float minx = s0->x < s1->x ? (s0->x < s2->x ? s0->x : s2->x) : (s1->x < s2->x ? s1->x : s2->x);
      float maxx = s0->x > s1->x ? (s0->x > s2->x ? s0->x : s2->x) : (s1->x > s2->x ? s1->x : s2->x);
      float miny = s0->y < s1->y ? (s0->y < s2->y ? s0->y : s2->y) : (s1->y < s2->y ? s1->y : s2->y);
      float maxy = s0->y > s1->y ? (s0->y > s2->y ? s0->y : s2->y) : (s1->y > s2->y ? s1->y : s2->y);
      if (maxx - minx >= 0.9f * g_gl.width && maxy - miny >= 0.9f * g_gl.height) return;
    }
  }
  const SVtx *v[3] = {s0, s1, s2};
  int32_t x0 = to_fp(v[0]->x), y0 = to_fp(v[0]->y);
  int32_t x1 = to_fp(v[1]->x), y1 = to_fp(v[1]->y);
  int32_t x2 = to_fp(v[2]->x), y2 = to_fp(v[2]->y);
  int64_t area = (int64_t)(x1 - x0) * (int64_t)(y2 - y0) -
                 (int64_t)(y1 - y0) * (int64_t)(x2 - x0);
  if (area == 0) return;
  if (area < 0) {
    const SVtx *tmp = v[1];
    v[1] = v[2];
    v[2] = tmp;
    int32_t t;
    t = x1; x1 = x2; x2 = t;
    t = y1; y1 = y2; y2 = t;
    area = -area;
  }

  int32_t minx = x0, maxx = x0, miny = y0, maxy = y0;
  if (x1 < minx) minx = x1;
  if (x2 < minx) minx = x2;
  if (x1 > maxx) maxx = x1;
  if (x2 > maxx) maxx = x2;
  if (y1 < miny) miny = y1;
  if (y2 < miny) miny = y2;
  if (y1 > maxy) maxy = y1;
  if (y2 > maxy) maxy = y2;

  int bx0 = floor_shift(minx, FP_SHIFT);
  int bx1 = floor_shift(maxx, FP_SHIFT);
  int by0 = floor_shift(miny, FP_SHIFT);
  int by1 = floor_shift(maxy, FP_SHIFT);
  if (bx0 < d->sx0) bx0 = d->sx0;
  if (by0 < d->sy0) by0 = d->sy0;
  if (bx1 > d->sx1 - 1) bx1 = d->sx1 - 1;
  if (by1 > d->sy1 - 1) by1 = d->sy1 - 1;
  if (bx0 > bx1 || by0 > by1) return;

  const SVtx *a = v[0];
  const SVtx *b = v[1];
  const SVtx *c = v[2];

  int64_t edge0dx = (int64_t)(x2 - x1), edge0dy = (int64_t)(y2 - y1);
  int64_t edge1dx = (int64_t)(x0 - x2), edge1dy = (int64_t)(y0 - y2);
  int64_t edge2dx = (int64_t)(x1 - x0), edge2dy = (int64_t)(y1 - y0);

  int64_t px = (int64_t)bx0 * FP_ONE + FP_HALF;
  int64_t py = (int64_t)by0 * FP_ONE + FP_HALF;

  int64_t e0 = edge0dx * (py - y1) - edge0dy * (px - x1);
  int64_t e1 = edge1dx * (py - y2) - edge1dy * (px - x2);
  int64_t e2 = edge2dx * (py - y0) - edge2dy * (px - x0);
  int64_t stepx0 = -edge0dy * FP_ONE, stepy0 = edge0dx * FP_ONE;
  int64_t stepx1 = -edge1dy * FP_ONE, stepy1 = edge1dx * FP_ONE;
  int64_t stepx2 = -edge2dy * FP_ONE, stepy2 = edge2dx * FP_ONE;

  float inv_area = 1.0f / (float)area;
  /* Barycentrics at the bbox upper-left pixel centre. */
  float l0 = (float)e0 * inv_area;
  float l1 = (float)e1 * inv_area;
  float l2 = (float)e2 * inv_area;

  float av[AT_COUNT];
  int aidx[AT_COUNT];
  float adx[AT_COUNT], ady[AT_COUNT];
  int nact = 0;

  /* Interpolate only the attributes that actually vary across the triangle;
   * everything else is a constant of the plane and costs nothing per pixel. */
#define SET_DERIV(idx, A0, A1, A2)                                                     \
  do {                                                                                 \
    av[idx] = l0 * (A0) + l1 * (A1) + l2 * (A2);                                       \
    if ((A0) != (A1) || (A1) != (A2)) {                                                \
      aidx[nact] = (idx);                                                              \
      adx[nact] = ((A0) * (float)(y1 - y2) + (A1) * (float)(y2 - y0) +                  \
                   (A2) * (float)(y0 - y1)) * inv_area * (float)FP_ONE;                \
      ady[nact] = ((A0) * (float)(x2 - x1) + (A1) * (float)(x0 - x2) +                  \
                   (A2) * (float)(x1 - x0)) * inv_area * (float)FP_ONE;                \
      nact++;                                                                          \
    }                                                                                  \
  } while (0)

  SET_DERIV(AT_INVW, a->invw, b->invw, c->invw);
  SET_DERIV(AT_R, a->r, b->r, c->r);
  SET_DERIV(AT_G, a->g, b->g, c->g);
  SET_DERIV(AT_B, a->b, b->b, c->b);
  SET_DERIV(AT_A, a->a, b->a, c->a);
  SET_DERIV(AT_U0, a->u0, b->u0, c->u0);
  SET_DERIV(AT_V0, a->v0, b->v0, c->v0);
  SET_DERIV(AT_U1, a->u1, b->u1, c->u1);
  SET_DERIV(AT_V1, a->v1, b->v1, c->v1);
  SET_DERIV(AT_FOG, a->fog, b->fog, c->fog);
  SET_DERIV(AT_Z, a->z, b->z, c->z);
#undef SET_DERIV

  bool const_invw = true;
  for (int k = 0; k < nact; k++) {
    if (aidx[k] == AT_INVW) const_invw = false;
  }
  float inv_const = 0.0f;
  if (const_invw && av[AT_INVW] > 1e-12f) inv_const = 1.0f / av[AT_INVW];

  const bool flat = d->flat;
  float flat_r = c->r, flat_g = c->g, flat_b = c->b, flat_a = c->a;
  if (flat && c->invw > 1e-12f) {
    float wc = 1.0f / c->invw;
    flat_r *= wc;
    flat_g *= wc;
    flat_b *= wc;
    flat_a *= wc;
  }

  for (int y = by0; y <= by1; y++) {
    float row[AT_COUNT];
    memcpy(row, av, sizeof(row));
    int64_t re0 = e0, re1 = e1, re2 = e2;
    for (int x = bx0; x <= bx1; x++) {
      bool in0 = re0 > 0 || (re0 == 0 && (edge0dy > 0 || (edge0dy == 0 && edge0dx < 0)));
      bool in1 = re1 > 0 || (re1 == 0 && (edge1dy > 0 || (edge1dy == 0 && edge1dx < 0)));
      bool in2 = re2 > 0 || (re2 == 0 && (edge2dy > 0 || (edge2dy == 0 && edge2dx < 0)));
      if (in0 && in1 && in2) {
        float inv = inv_const;
        bool ok = const_invw;
        if (!const_invw) {
          float iw = row[AT_INVW];
          if (iw > 1e-12f) {
            inv = 1.0f / iw;
            ok = true;
          }
        }
        if (ok) {
          Frag f;
          f.z = row[AT_Z];
          if (flat) {
            f.r = flat_r;
            f.g = flat_g;
            f.b = flat_b;
            f.a = flat_a;
          } else {
            f.r = row[AT_R] * inv;
            f.g = row[AT_G] * inv;
            f.b = row[AT_B] * inv;
            f.a = row[AT_A] * inv;
          }
          f.u0 = row[AT_U0] * inv;
          f.v0 = row[AT_V0] * inv;
          f.u1 = row[AT_U1] * inv;
          f.v1 = row[AT_V1] * inv;
          f.fog = row[AT_FOG] * inv;
          frag_shade(d, x, y, &f, level0, lin0, level1, lin1);
        }
      }
      re0 += stepx0;
      re1 += stepx1;
      re2 += stepx2;
      for (int k = 0; k < nact; k++) row[aidx[k]] += adx[k];
    }
    e0 += stepy0;
    e1 += stepy1;
    e2 += stepy2;
    for (int k = 0; k < nact; k++) av[aidx[k]] += ady[k];
  }
}

/* ------------------------------------------------------------ screen set-up */
static void project_vertex(const DrawCtx *d, const RVtx *v, SVtx *s) {
  float iw = v->cw != 0.0f ? 1.0f / v->cw : 0.0f;
  float ndcx = v->cx * iw;
  float ndcy = v->cy * iw;
  float ndcz = v->cz * iw;
  s->x = (float)d->vx + (ndcx * 0.5f + 0.5f) * (float)d->vw;
  s->y = (float)d->vy + (0.5f - ndcy * 0.5f) * (float)d->vh;
  float z = ndcz * 0.5f + 0.5f;
  s->z = d->depth_near + swgl_clampf(z, 0.0f, 1.0f) * (d->depth_far - d->depth_near);
  s->invw = iw;
  s->r = v->r * iw;
  s->g = v->g * iw;
  s->b = v->b * iw;
  s->a = v->a * iw;
  s->u0 = v->u0 * iw;
  s->v0 = v->v0 * iw;
  s->u1 = v->u1 * iw;
  s->v1 = v->v1 * iw;
  s->fog = v->fog * iw;
}

/* 2D Sutherland-Hodgman clip of screen vertices against the target rectangle. */
static int clip2d_plane(const SVtx *in, int n, SVtx *out, int plane, float w, float h) {
  int m = 0;
  for (int i = 0; i < n; i++) {
    const SVtx *a = &in[i];
    const SVtx *b = &in[(i + 1) % n];
    float da, db;
    switch (plane) {
      case 0: da = a->x + 1.0f; db = b->x + 1.0f; break;
      case 1: da = w - a->x; db = w - b->x; break;
      case 2: da = a->y + 1.0f; db = b->y + 1.0f; break;
      default: da = h - a->y; db = h - b->y; break;
    }
    if (da >= 0.0f) out[m++] = *a;
    if ((da >= 0.0f) != (db >= 0.0f)) {
      float t = da / (da - db);
      SVtx *o = &out[m++];
      const float *pa = (const float *)a;
      const float *pb = (const float *)b;
      float *po = (float *)o;
      for (size_t k = 0; k < sizeof(SVtx) / sizeof(float); k++)
        po[k] = pa[k] + (pb[k] - pa[k]) * t;
    }
  }
  return m;
}

/* Texture LOD from screen-space derivatives (nearest mip level). */
static float triangle_lod(const DrawCtx *d, const SVtx *a, const SVtx *b, const SVtx *c) {
  float area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
  if (fabsf(area) < 1e-6f) return 0.0f;
  float inv_area = 1.0f / area;
  float lod = 0.0f;
  for (int u = 0; u < SWGL_MAX_TEX_UNITS; u++) {
    if (!d->tex_on[u] || !d->tex[u]) continue;
    const SwglTexture *t = d->tex[u];
    float tw = (float)(t->width > 0 ? t->width : 1);
    float th = (float)(t->height > 0 ? t->height : 1);
    /* Recover perspective-divided coordinates from the stored a/w values. */
    float wa = a->invw > 1e-12f ? 1.0f / a->invw : 0.0f;
    float wb = b->invw > 1e-12f ? 1.0f / b->invw : 0.0f;
    float wc = c->invw > 1e-12f ? 1.0f / c->invw : 0.0f;
    float u0 = (u == 0 ? a->u0 : a->u1) * wa;
    float v0 = (u == 0 ? a->v0 : a->v1) * wa;
    float u1 = (u == 0 ? b->u0 : b->u1) * wb;
    float v1 = (u == 0 ? b->v0 : b->v1) * wb;
    float u2 = (u == 0 ? c->u0 : c->u1) * wc;
    float v2 = (u == 0 ? c->v0 : c->v1) * wc;
    float dudx = ((u1 - u0) * (c->y - a->y) - (u2 - u0) * (b->y - a->y)) * inv_area;
    float dvdy = ((v1 - v0) * (c->x - a->x) - (v2 - v0) * (b->x - a->x)) * inv_area;
    float m = fmaxf(fabsf(dudx) * tw, fabsf(dvdy) * th);
    if (m > lod) lod = m;
  }
  if (lod <= 0.0f) return 0.0f;
  float l = log2f(lod);
  return l < 0.0f ? 0.0f : l;
}

/* ---------------------------------------------------------- draw primitives */
static void draw_triangle(DrawCtx *d, const VtxInputs *in, int i0, int i1, int i2) {
  static RVtx raw[3];
  static RVtx clipbuf[20];
  static RVtx tmpbuf[20];
  static SVtx screen[20];
  static SVtx screen2[20];

  fetch_vertex(d, in, i0, &raw[0]);
  fetch_vertex(d, in, i1, &raw[1]);
  fetch_vertex(d, in, i2, &raw[2]);

  {
    static int dbg, dmod = -1;
    if (dmod < 0) dmod = getenv("ZI_TRACE_GL") ? 1 : 0;
    if (dmod && dbg < 3) {
      dbg++;
      LOGI("swgl", "tri clip: (%.2f,%.2f,%.2f,%.3f) (%.2f,%.2f,%.2f,%.3f) (%.2f,%.2f,%.2f,%.3f)",
           raw[0].cx, raw[0].cy, raw[0].cz, raw[0].cw, raw[1].cx, raw[1].cy, raw[1].cz, raw[1].cw,
           raw[2].cx, raw[2].cy, raw[2].cz, raw[2].cw);
      LOGI("swgl", "tri eye: (%.1f,%.1f,%.1f) (%.1f,%.1f,%.1f) (%.1f,%.1f,%.1f)", raw[0].ex,
           raw[0].ey, raw[0].ez, raw[1].ex, raw[1].ey, raw[1].ez, raw[2].ex, raw[2].ey, raw[2].ez);
      LOGI("swgl", "tri uv: (%.3f,%.3f) (%.3f,%.3f) (%.3f,%.3f) tex0=%u (%dx%d) env=%04x", raw[0].u0,
           raw[0].v0, raw[1].u0, raw[1].v0, raw[2].u0, raw[2].v0,
           d->tex[0] ? (unsigned)d->tex[0]->id : 0u, d->tex[0] ? d->tex[0]->width : 0,
           d->tex[0] ? d->tex[0]->height : 0, d->env[0].mode);
      LOGI("swgl", "tri mv: %.3f %.3f %.3f %.3f | mvp: %.3f %.3f %.3f %.3f", d->mv[0],
           d->mv[1], d->mv[2], d->mv[3], d->mvp[0], d->mvp[1], d->mvp[2], d->mvp[3]);
    }
  }
  int n = clip_polygon(raw, 3, clipbuf, tmpbuf);
  if (n < 3) return;

  for (int i = 0; i < n; i++) project_vertex(d, &clipbuf[i], &screen[i]);

  /* Cull based on the projected triangle winding. In our top-down window
   * coordinates a GL counter-clockwise triangle has a negative cross product. */
  if (d->cull) {
    float cross = (screen[1].x - screen[0].x) * (screen[2].y - screen[0].y) -
                  (screen[1].y - screen[0].y) * (screen[2].x - screen[0].x);
    bool front = d->front_ccw ? (cross < 0.0f) : (cross > 0.0f);
    if (d->cull_face == GL_FRONT_AND_BACK) return;
    if (d->cull_face == GL_FRONT && front) return;
    if (d->cull_face == GL_BACK && !front) return;
  }

  int count = n;
  memcpy(screen2, screen, sizeof(SVtx) * (size_t)n);
  for (int plane = 0; plane < 4 && count > 0; plane++) {
    int m = clip2d_plane(screen2, count, screen, plane, (float)d->t->w, (float)d->t->h);
    count = m;
    memcpy(screen2, screen, sizeof(SVtx) * (size_t)count);
  }
  if (count < 3) return;

  float lod = triangle_lod(d, &screen2[0], &screen2[1], &screen2[2]);
  int level0 = 0, level1 = 0;
  bool lin0 = true, lin1 = true;
  if (d->tex_on[0] && d->tex[0]) swgl_tex_level_for(d->tex[0], lod, &level0, &lin0);
  if (d->tex_on[1] && d->tex[1]) swgl_tex_level_for(d->tex[1], lod, &level1, &lin1);

  g_gl.stats.triangles++;
  for (int i = 1; i + 1 < count; i++)
    raster_triangle(d, &screen2[0], &screen2[i], &screen2[i + 1], level0, lin0, level1, lin1);
}

static void draw_line_segment(DrawCtx *d, const VtxInputs *in, int i0, int i1) {
  static RVtx a, b;
  fetch_vertex(d, in, i0, &a);
  fetch_vertex(d, in, i1, &b);

  /* Segment clip against frustum + user planes. */
  for (int plane = 0; plane < 6; plane++) {
    float da = plane_distance(&a, plane, false);
    float db = plane_distance(&b, plane, false);
    if (da < 0.0f && db < 0.0f) return;
    if ((da < 0.0f) != (db < 0.0f)) {
      float t = da / (da - db);
      RVtx mid;
      lerp_vtx(&mid, &a, &b, t);
      if (da < 0.0f) a = mid; else b = mid;
    }
  }
  for (int plane = 0; plane < SWGL_MAX_CLIP_PLANES; plane++) {
    if (!g_gl.clip_enabled[plane]) continue;
    float da = plane_distance(&a, plane, true);
    float db = plane_distance(&b, plane, true);
    if (da < 0.0f && db < 0.0f) return;
    if ((da < 0.0f) != (db < 0.0f)) {
      float t = da / (da - db);
      RVtx mid;
      lerp_vtx(&mid, &a, &b, t);
      if (da < 0.0f) a = mid; else b = mid;
    }
  }
  if (a.cw <= 0.0f && b.cw <= 0.0f) return;

  SVtx s0, s1;
  project_vertex(d, &a, &s0);
  project_vertex(d, &b, &s1);

  int level0 = 0, level1 = 0;
  bool lin0 = true, lin1 = true;
  if (d->tex_on[0] && d->tex[0]) swgl_tex_level_for(d->tex[0], 0.0f, &level0, &lin0);
  if (d->tex_on[1] && d->tex[1]) swgl_tex_level_for(d->tex[1], 0.0f, &level1, &lin1);
  g_gl.stats.triangles++;

  int copies = 1;
  int extra = (int)(d->line_width + 0.5f) - 1;
  if (extra > 0 && extra < 8) copies = extra + 1;
  float dx = s1.x - s0.x, dy = s1.y - s0.y;
  float len = sqrtf(dx * dx + dy * dy);
  float nx = 0.0f, ny = 0.0f;
  if (len > 1e-6f) {
    nx = -dy / len;
    ny = dx / len;
  }
  for (int copy = 0; copy < copies; copy++) {
    float o = (float)copy - (float)(copies - 1) * 0.5f;
    float x0 = s0.x + nx * o, y0 = s0.y + ny * o;
    float x1 = s1.x + nx * o, y1 = s1.y + ny * o;
    float ldx = x1 - x0, ldy = y1 - y0;
    float stepsf = fmaxf(fabsf(ldx), fabsf(ldy));
    int steps = (int)ceilf(stepsf);
    if (steps < 1) steps = 1;
    float inv_steps = 1.0f / (float)steps;
    for (int i = 0; i <= steps; i++) {
      float t = (float)i * inv_steps;
      int px = (int)floorf(x0 + ldx * t);
      int py = (int)floorf(y0 + ldy * t);
      if (px < d->sx0 || px >= d->sx1 || py < d->sy0 || py >= d->sy1) continue;
      float invw = s0.invw + (s1.invw - s0.invw) * t;
      if (invw <= 1e-12f) continue;
      float inv = 1.0f / invw;
      Frag f;
      f.z = s0.z + (s1.z - s0.z) * t;
      f.r = (s0.r + (s1.r - s0.r) * t) * inv;
      f.g = (s0.g + (s1.g - s0.g) * t) * inv;
      f.b = (s0.b + (s1.b - s0.b) * t) * inv;
      f.a = (s0.a + (s1.a - s0.a) * t) * inv;
      f.u0 = (s0.u0 + (s1.u0 - s0.u0) * t) * inv;
      f.v0 = (s0.v0 + (s1.v0 - s0.v0) * t) * inv;
      f.u1 = (s0.u1 + (s1.u1 - s0.u1) * t) * inv;
      f.v1 = (s0.v1 + (s1.v1 - s0.v1) * t) * inv;
      f.fog = (s0.fog + (s1.fog - s0.fog) * t) * inv;
      frag_shade(d, px, py, &f, level0, lin0, level1, lin1);
    }
  }
}

static void draw_point(DrawCtx *d, const VtxInputs *in, int idx) {
  static RVtx v;
  fetch_vertex(d, in, idx, &v);
  if (v.cw <= 0.0f) return;
  bool inside = true;
  for (int plane = 0; plane < 6; plane++)
    if (plane_distance(&v, plane, false) < 0.0f) { inside = false; break; }
  if (!inside) return;
  for (int plane = 0; plane < SWGL_MAX_CLIP_PLANES; plane++) {
    if (!g_gl.clip_enabled[plane]) continue;
    if (plane_distance(&v, plane, true) < 0.0f) return;
  }
  SVtx s;
  project_vertex(d, &v, &s);
  if (s.invw <= 1e-12f) return;
  int level0 = 0, level1 = 0;
  bool lin0 = true, lin1 = true;
  if (d->tex_on[0] && d->tex[0]) swgl_tex_level_for(d->tex[0], 0.0f, &level0, &lin0);
  if (d->tex_on[1] && d->tex[1]) swgl_tex_level_for(d->tex[1], 0.0f, &level1, &lin1);
  g_gl.stats.triangles++;
  float size = d->point_size;
  if (size < 1.0f) size = 1.0f;
  int isize = (int)(size + 0.5f);
  int half = isize / 2;
  for (int yy = 0; yy < isize; yy++) {
    for (int xx = 0; xx < isize; xx++) {
      int px = (int)floorf(s.x) - half + xx;
      int py = (int)floorf(s.y) - half + yy;
      if (px < d->sx0 || px >= d->sx1 || py < d->sy0 || py >= d->sy1) continue;
      Frag f;
      f.z = s.z;
      f.r = s.r * (1.0f / s.invw);
      f.g = s.g * (1.0f / s.invw);
      f.b = s.b * (1.0f / s.invw);
      f.a = s.a * (1.0f / s.invw);
      f.u0 = s.u0 * (1.0f / s.invw);
      f.v0 = s.v0 * (1.0f / s.invw);
      f.u1 = s.u1 * (1.0f / s.invw);
      f.v1 = s.v1 * (1.0f / s.invw);
      f.fog = s.fog * (1.0f / s.invw);
      frag_shade(d, px, py, &f, level0, lin0, level1, lin1);
    }
  }
}

/* ------------------------------------------------------------ draw context */
static void build_inputs(VtxInputs *in) {
  memset(in, 0, sizeof(*in));
  in->has_vtx = g_gl.vertex_array.enabled && build_view(&g_gl.vertex_array, &in->vtx);
  in->has_nrm = g_gl.normal_array.enabled && build_view(&g_gl.normal_array, &in->nrm);
  in->has_col = g_gl.color_array.enabled && build_view(&g_gl.color_array, &in->col);
  for (int u = 0; u < SWGL_MAX_TEX_UNITS; u++) {
    in->has_uv[u] = g_gl.texcoord_array[u].enabled &&
                    build_view(&g_gl.texcoord_array[u], &in->uv[u]);
  }
  memcpy(in->current_color, g_gl.current_color, sizeof(in->current_color));
  memcpy(in->current_normal, g_gl.current_normal, sizeof(in->current_normal));
  for (int u = 0; u < SWGL_MAX_TEX_UNITS; u++)
    memcpy(in->current_uv[u], g_gl.current_texcoord[u], sizeof(in->current_uv[u]));
}

static void compute_matrices(DrawCtx *d) {
  static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  memcpy(d->mv, g_gl.mv.m[g_gl.mv.top], sizeof(d->mv));
  {
    static int plog, pmod = -1;
    if (pmod < 0) pmod = getenv("ZI_TRACE_GL") ? 1 : 0;
    if (pmod && plog < 2) {
      plog++;
      const float *p = g_gl.proj.m[g_gl.proj.top];
      LOGI("swgl", "proj.top=%d mv.top=%d (stack depth)", g_gl.proj.top, g_gl.mv.top);
      LOGI("swgl", "proj row0: %g %g %g %g", p[0], p[4], p[8], p[12]);
      LOGI("swgl", "proj row1: %g %g %g %g", p[1], p[5], p[9], p[13]);
      LOGI("swgl", "proj row2: %g %g %g %g", p[2], p[6], p[10], p[14]);
      LOGI("swgl", "proj row3: %g %g %g %g", p[3], p[7], p[11], p[15]);
    }
  }
  swgl_mat_multiply(d->mvp, g_gl.proj.m[g_gl.proj.top], d->mv);
  swgl_normal_matrix(d->mv, d->nrm);
  for (int u = 0; u < SWGL_MAX_TEX_UNITS; u++) {
    memcpy(d->texmat[u], g_gl.tex_mat[u].m[g_gl.tex_mat[u].top], sizeof(d->texmat[u]));
    d->texmat_identity[u] = memcmp(d->texmat[u], identity, sizeof(d->texmat[u])) == 0;
  }
}

static void build_draw_ctx(DrawCtx *d) {
  memset(d, 0, sizeof(*d));
  SwglTarget *t = swgl_target();
  d->t = t;

  int vx = g_gl.viewport[0];
  int vw = g_gl.viewport[2];
  int vh = g_gl.viewport[3];
  int vy = t->h - (g_gl.viewport[1] + vh);
  d->vx = vx;
  d->vy = vy;
  d->vw = vw;
  d->vh = vh;

  int sx = 0, sy = 0, ex = t->w, ey = t->h;
  if (g_gl.scissor_test) {
    sx = g_gl.scissor[0];
    sy = t->h - (g_gl.scissor[1] + g_gl.scissor[3]);
    ex = sx + g_gl.scissor[2];
    ey = sy + g_gl.scissor[3];
  }
  if (sx < 0) sx = 0;
  if (sy < 0) sy = 0;
  if (ex > t->w) ex = t->w;
  if (ey > t->h) ey = t->h;
  d->sx0 = sx;
  d->sy0 = sy;
  d->sx1 = ex;
  d->sy1 = ey;

  d->cull = g_gl.cull;
  d->cull_face = g_gl.cull_face;
  d->front_ccw = g_gl.front_face == GL_CCW;

  d->lighting = g_gl.lighting;
  d->two_side = g_gl.two_side;
  d->color_material = g_gl.color_material;
  compute_matrices(d);

  for (int u = 0; u < SWGL_MAX_TEX_UNITS; u++) {
    d->tex_on[u] = g_gl.tex_enabled[u];
    d->tex[u] = swgl_tex_get(g_gl.bound_tex[u]);
    d->env[u] = g_gl.tex_env[u];
  }

  d->flat = g_gl.shade_model == GL_FLAT;
  d->fog = g_gl.fog_enabled;
  d->fog_mode = g_gl.fog_mode;
  d->fog_density = g_gl.fog_density;
  d->fog_start = g_gl.fog_start;
  d->fog_end = g_gl.fog_end;
  memcpy(d->fog_color, g_gl.fog_color, sizeof(d->fog_color));

  d->alpha_test = g_gl.alpha_test;
  d->alpha_func = g_gl.alpha_func;
  d->alpha_ref = g_gl.alpha_ref;

  d->depth_test = SWGL_CAP_ON(SWGL_CAP_DEPTH_TEST);
  /* ZI_NO_DEPTH: diagnostic - disable depth testing entirely (a scene that
   * disappears because of depth would reappear). */
  {
    static int nodepth = -1;
    if (nodepth < 0) nodepth = getenv("ZI_NO_DEPTH") ? 1 : 0;
    if (nodepth) d->depth_test = false;
  }
  d->depth_func = g_gl.depth_func;
  d->depth_write = g_gl.depth_mask;
  d->depth_near = g_gl.depth_range[0];
  d->depth_far = g_gl.depth_range[1];

  d->stencil = g_gl.stencil_test;
  d->stencil_func = g_gl.stencil_func;
  d->stencil_ref = g_gl.stencil_ref;
  d->stencil_mask = g_gl.stencil_value_mask;
  d->stencil_wmask = g_gl.stencil_write_mask;
  d->stencil_fail = g_gl.stencil_fail;
  d->stencil_zfail = g_gl.stencil_zfail;
  d->stencil_zpass = g_gl.stencil_zpass;

  d->blend = g_gl.blend_enabled;
  d->blend_src = g_gl.blend_src;
  d->blend_dst = g_gl.blend_dst;
  memcpy(d->cmask, g_gl.color_mask, sizeof(d->cmask));
  d->line_width = g_gl.line_width;
  d->point_size = g_gl.point_size;

  memcpy(d->lm_ambient, g_gl.light_model_ambient, sizeof(d->lm_ambient));
  d->mat_front = g_gl.material_front;
  d->mat_back = g_gl.material_back;
  for (int i = 0; i < SWGL_MAX_LIGHTS; i++) {
    d->lights_on[i] = g_gl.light[i].enabled;
    d->lights[i] = g_gl.light[i];
  }
}

/* Element index fetch. */
static inline uint32_t fetch_index(const uint8_t *p, int type, int i) {
  switch (type) {
    case GL_UNSIGNED_BYTE: return p[i];
    case GL_UNSIGNED_SHORT: {
      uint16_t v;
      memcpy(&v, p + (size_t)i * 2, 2);
      return v;
    }
    case 0x1405u: { /* GL_UNSIGNED_INT (tolerated) */
      uint32_t v;
      memcpy(&v, p + (size_t)i * 4, 4);
      return v;
    }
    default: return 0;
  }
}

static int index_size(GLenum type) {
  switch (type) {
    case GL_UNSIGNED_BYTE: return 1;
    case GL_UNSIGNED_SHORT: return 2;
    case 0x1405u: return 4;
    default: return 0;
  }
}

static void draw_primitives(DrawCtx *d, const VtxInputs *in, GLenum mode, GLsizei count,
                            const uint8_t *indices, GLenum index_type, GLint first,
                            size_t max_vertex) {
  if (count <= 0) return;
  if (indices && index_size(index_type) == 0) {
    swgl_set_error(GL_INVALID_ENUM);
    return;
  }
#define IDX(i) (indices ? (GLint)fetch_index(indices, index_type, (i)) : (GLint)(first + (i)))
#define OK(i) ((size_t)(i) < max_vertex)
  switch (mode) {
    case GL_TRIANGLES:
      for (GLsizei i = 0; i + 2 < count; i += 3) {
        GLint a = IDX(i), b = IDX(i + 1), c = IDX(i + 2);
        if (OK(a) && OK(b) && OK(c)) draw_triangle(d, in, a, b, c);
      }
      break;
    case GL_TRIANGLE_STRIP:
      for (GLsizei i = 0; i + 2 < count; i++) {
        GLint a = IDX(i), b = IDX(i + 1), c = IDX(i + 2);
        if (!OK(a) || !OK(b) || !OK(c)) continue;
        if (i & 1)
          draw_triangle(d, in, b, a, c);
        else
          draw_triangle(d, in, a, b, c);
      }
      break;
    case GL_TRIANGLE_FAN:
      for (GLsizei i = 1; i + 1 < count; i++) {
        GLint a = IDX(0), b = IDX(i), c = IDX(i + 1);
        if (OK(a) && OK(b) && OK(c)) draw_triangle(d, in, a, b, c);
      }
      break;
    case GL_LINES:
      for (GLsizei i = 0; i + 1 < count; i += 2) {
        GLint a = IDX(i), b = IDX(i + 1);
        if (OK(a) && OK(b)) draw_line_segment(d, in, a, b);
      }
      break;
    case GL_LINE_STRIP:
      for (GLsizei i = 0; i + 1 < count; i++) {
        GLint a = IDX(i), b = IDX(i + 1);
        if (OK(a) && OK(b)) draw_line_segment(d, in, a, b);
      }
      break;
    case GL_LINE_LOOP:
      for (GLsizei i = 0; i + 1 < count; i++) {
        GLint a = IDX(i), b = IDX(i + 1);
        if (OK(a) && OK(b)) draw_line_segment(d, in, a, b);
      }
      if (count > 2) {
        GLint a = IDX(count - 1), b = IDX(0);
        if (OK(a) && OK(b)) draw_line_segment(d, in, a, b);
      }
      break;
    case GL_POINTS:
      for (GLsizei i = 0; i < count; i++) {
        GLint a = IDX(i);
        if (OK(a)) draw_point(d, in, a);
      }
      break;
    default: swgl_set_error(GL_INVALID_ENUM); break;
  }
#undef IDX
#undef OK
}

/* Vertex capacity across every enabled array (host copies and client memory). */
static size_t vertex_capacity(const VtxInputs *in) {
  size_t allowed = (size_t)-1;
  const SwglArray *arrays[3 + SWGL_MAX_TEX_UNITS];
  const ArrayView *views[3 + SWGL_MAX_TEX_UNITS];
  int n = 0;
  if (in->has_vtx) { arrays[n] = &g_gl.vertex_array; views[n] = &in->vtx; n++; }
  if (in->has_nrm) { arrays[n] = &g_gl.normal_array; views[n] = &in->nrm; n++; }
  if (in->has_col) { arrays[n] = &g_gl.color_array; views[n] = &in->col; n++; }
  for (int u = 0; u < SWGL_MAX_TEX_UNITS; u++) {
    if (in->has_uv[u]) {
      arrays[n] = &g_gl.texcoord_array[u];
      views[n] = &in->uv[u];
      n++;
    }
  }
  for (int i = 0; i < n; i++) {
    size_t cap = array_capacity(arrays[i], views[i]);
    if (cap < allowed) allowed = cap;
  }
  return allowed;
}

void swgl_draw_arrays(GLenum mode, GLint first, GLsizei count) {
  if (!g_gl.inited || count <= 0 || first < 0) return;
  VtxInputs in;
  build_inputs(&in);
  if (!in.has_vtx) return;
  size_t maxv = vertex_capacity(&in);
  if ((size_t)first >= maxv) return;
  if ((size_t)count > maxv - (size_t)first) count = (GLsizei)(maxv - (size_t)first);
  if (count <= 0) return;
  DrawCtx d;
  build_draw_ctx(&d);
  g_gl.stats.draws++;
  {
    extern uint64_t g_frame_tex_mask_lo, g_frame_tex_mask_hi;
    uint32_t t = g_gl.bound_tex[g_gl.active_texture < SWGL_MAX_TEX_UNITS ? g_gl.active_texture : 0];
    if (t < 64) g_frame_tex_mask_lo |= 1ull << t;
    else if (t < 128) g_frame_tex_mask_hi |= 1ull << (t - 64);
  }
  draw_primitives(&d, &in, mode, count, NULL, 0, first, maxv);
}

void swgl_draw_elements(GLenum mode, GLsizei count, GLenum type, gaddr indices) {
  if (!g_gl.inited || count <= 0) return;
  VtxInputs in;
  build_inputs(&in);
  if (!in.has_vtx) return;
  int isz = index_size(type);
  if (isz == 0) { swgl_set_error(GL_INVALID_ENUM); return; }
  const uint8_t *idx = NULL;
  size_t avail = 0;
  if (g_gl.bound_element_buffer) {
    SwglBuffer *b = swgl_buffer_get(g_gl.bound_element_buffer);
    if (!b || !b->data || indices > b->size) return;
    idx = b->data + indices;
    avail = b->size - indices;
  } else {
    GuestMem *m = swgl_mem();
    if (!m->arena || indices >= m->size) return;
    idx = m->arena + indices;
    avail = m->size - indices;
  }
  if ((size_t)count * (size_t)isz > avail) count = (GLsizei)(avail / (size_t)isz);
  if (count <= 0) return;
  size_t maxv = vertex_capacity(&in);
  if (maxv == 0) return;
  DrawCtx d;
  build_draw_ctx(&d);
  g_gl.stats.draws++;
  {
    static int logged, mode = -1;
    if (mode < 0) mode = getenv("ZI_TRACE_GL") ? 1 : 0;
    if (mode && logged < 4) {
      logged++;
      int i0 = -1, i1 = -1, i2 = -1;
      if (isz == 2) {
        const uint16_t *p16 = (const uint16_t *)idx;
        if (count > 0) i0 = p16[0];
        if (count > 1) i1 = p16[1];
        if (count > 2) i2 = p16[2];
      } else {
        const uint32_t *p32 = (const uint32_t *)idx;
        if (count > 0) i0 = (int)p32[0];
        if (count > 1) i1 = (int)p32[1];
        if (count > 2) i2 = (int)p32[2];
      }
      LOGI("swgl", "DrawElements mode=%04x count=%d type=%04x maxv=%u idx0=%d idx1=%d idx2=%d",
           mode, count, type, (unsigned)maxv, i0, i1, i2);
    }
  }
  draw_primitives(&d, &in, mode, count, idx, type, 0, maxv);
}
