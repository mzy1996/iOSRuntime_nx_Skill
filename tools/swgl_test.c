/**
 * @file swgl_test.c
 * @brief Standalone host test for the iOSRuntime_nx software OpenGL ES 1.1 stack.
 *
 * The test drives the renderer exclusively through the public HLE import table
 * (swgl_imports()), exactly the way the interpreter does: arguments are passed
 * as raw 32-bit words (softfp floats), with arguments 4..9 placed on a fake
 * guest stack read by cpu_arg().
 *
 * Scene 1: perspective projection, rotating textured cube (client arrays,
 *          per-vertex lighting, specular), fogged multitextured ground,
 *          coloured axis lines and points, mipmapped textures.
 * Scene 2: renders a VBO cube into an FBO (colour texture + depth renderbuffer),
 *          reads a few pixels, then samples that texture in an orthographic
 *          composite with alpha blending, plus a PVRTC-compressed textured quad.
 *
 * Outputs: work/swgl_cube.ppm, work/swgl_fbo.ppm (and work/swgl_test.ppm, the
 * last presented frame) plus statistics and timing on stdout.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <math.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "iosrt/iosrt.h"
#include "iosrt/mem.h"
#include "iosrt/log.h"
#include "iosrt/gles.h"
#include "iosrt/runtime.h"
#include "iosrt/platform.h"
#include "iosrt/swgl_internal.h"

/* The runtime defines this; the test owns its own instance. */
Iosrt g_iosrt;

/* --------------------------------------------------------------- log stubs */
void log_init(IosrtLogLevel level, const char *file_path) {
  (void)level;
  (void)file_path;
}
void log_shutdown(void) {}
void log_set_level(IosrtLogLevel level) { (void)level; }
bool log_enabled(IosrtLogLevel level) {
  (void)level;
  return false;
}
void log_printf(IosrtLogLevel level, const char *tag, const char *fmt, ...) {
  (void)level;
  (void)tag;
  (void)fmt;
}

/* ------------------------------------------------------- interpreter stubs */
static Cpu g_test_cpu;
static gaddr g_arg_stack;

/* cpu_arm.c owns these in the full runtime; the renderer test links only the
 * GL modules, and the debug hooks in swgl_present.c reference them. */
GuestMem *g_guest_mem = NULL;
void pc_history_dump(void) {}

/* cpu.c normally implements this; the test only needs the stack-argument
 * half for the HLE wrappers that take more than four arguments. */
uint32_t cpu_arg(Cpu *cpu, int index) {
  if (index < 4) return cpu->r[index];
  gaddr addr = cpu->r[13] + (gaddr)(index - 4) * 4;
  uint32_t v = 0;
  memcpy(&v, g2h(&g_iosrt.mem, addr), 4);
  return v;
}

/* ----------------------------------------------------------- platform stubs */
static uint64_t g_present_count;
static uint32_t *g_captured;
static int g_captured_w, g_captured_h;

static int save_ppm(const char *path, const uint32_t *pixels, int w, int h) {
  FILE *f = fopen(path, "wb");
  if (!f) {
    fprintf(stderr, "cannot write %s\n", path);
    return 0;
  }
  fprintf(f, "P6\n%d %d\n255\n", w, h);
  uint8_t *row = (uint8_t *)malloc((size_t)w * 3);
  if (!row) {
    fclose(f);
    return 0;
  }
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      uint32_t p = pixels[(size_t)y * w + x];
      row[x * 3 + 0] = (uint8_t)(p & 0xFF);
      row[x * 3 + 1] = (uint8_t)((p >> 8) & 0xFF);
      row[x * 3 + 2] = (uint8_t)((p >> 16) & 0xFF);
    }
    fwrite(row, 1, (size_t)w * 3, f);
  }
  free(row);
  fclose(f);
  return 1;
}

void plat_present_rgba(const uint32_t *pixels, int w, int h) {
  if (!pixels || w <= 0 || h <= 0) return;
  save_ppm("work/swgl_test.ppm", pixels, w, h);
  free(g_captured);
  g_captured = (uint32_t *)malloc((size_t)w * (size_t)h * 4);
  if (g_captured) {
    memcpy(g_captured, pixels, (size_t)w * (size_t)h * 4);
    g_captured_w = w;
    g_captured_h = h;
  }
  g_present_count++;
}

uint64_t plat_time_us(void) {
#ifdef _WIN32
  static LARGE_INTEGER freq;
  static int init;
  if (!init) {
    QueryPerformanceFrequency(&freq);
    init = 1;
  }
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return (uint64_t)((double)c.QuadPart * 1000000.0 / (double)freq.QuadPart);
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)(ts.tv_nsec / 1000);
#endif
}

/* ------------------------------------------------------------ GL call layer */
static HleFn find_import(const char *name) {
  const GlImport *imp = swgl_imports();
  int n = swgl_import_count();
  for (int i = 0; i < n; i++) {
    if (strcmp(imp[i].name, name) == 0) return imp[i].fn;
  }
  fprintf(stderr, "FATAL: import %s is not registered\n", name);
  exit(2);
}

static uint32_t glcall(const char *name, int nargs, ...) {
  uint32_t a[10] = {0};
  va_list ap;
  va_start(ap, nargs);
  for (int i = 0; i < nargs && i < 10; i++) a[i] = (uint32_t)va_arg(ap, int);
  va_end(ap);
  for (int i = 4; i < nargs && i < 10; i++) {
    memcpy(g2h(&g_iosrt.mem, g_arg_stack + (gaddr)(i - 4) * 4), &a[i], 4);
  }
  g_test_cpu.r[13] = g_arg_stack;
  HleFn fn = find_import(name);
  uint32_t r = fn(&g_test_cpu, a[0], a[1], a[2], a[3]);
  static int trace = -1;
  if (trace < 0) trace = getenv("SWGL_TRACE") != NULL ? 1 : 0;
  if (trace && strncmp(name, "glDraw", 6) == 0) {
    SwglStats s;
    swgl_get_stats(&s);
    printf("  %s mode=%u count=%u -> draws=%llu tris=%llu\n", name, a[0], a[1],
           (unsigned long long)s.draws, (unsigned long long)s.triangles);
  }
  return r;
}

static inline uint32_t fb(float f) { return swgl_float_to_bits(f); }

/* --------------------------------------------------------------- guest data */
static void *gp(gaddr a) { return g2h(&g_iosrt.mem, a); }

static gaddr galloc(size_t bytes) {
  gaddr a = gmem_alloc(&g_iosrt.mem, bytes);
  if (!a) {
    fprintf(stderr, "FATAL: guest allocation of %zu bytes failed\n", bytes);
    exit(2);
  }
  memset(gp(a), 0, bytes);
  return a;
}

static gaddr gcopy(const void *src, size_t bytes) {
  gaddr a = galloc(bytes);
  memcpy(gp(a), src, bytes);
  return a;
}

static gaddr gfloats(const float *v, int count) { return gcopy(v, (size_t)count * 4); }

/* ------------------------------------------------------------- cube geometry */
static float g_cube_pos[24 * 3], g_cube_nrm[24 * 3], g_cube_uv[24 * 2];
static uint16_t g_cube_idx[36];
static gaddr g_cube_pos_addr, g_cube_nrm_addr, g_cube_uv_addr, g_cube_idx_addr;

static void make_cube(void) {
  static const float face_v[6][4][3] = {
      {{-1, -1, 1}, {1, -1, 1}, {1, 1, 1}, {-1, 1, 1}},
      {{1, -1, -1}, {-1, -1, -1}, {-1, 1, -1}, {1, 1, -1}},
      {{1, -1, 1}, {1, -1, -1}, {1, 1, -1}, {1, 1, 1}},
      {{-1, -1, -1}, {-1, -1, 1}, {-1, 1, 1}, {-1, 1, -1}},
      {{-1, 1, 1}, {1, 1, 1}, {1, 1, -1}, {-1, 1, -1}},
      {{-1, -1, -1}, {1, -1, -1}, {1, -1, 1}, {-1, -1, 1}},
  };
  static const float face_n[6][3] = {{0, 0, 1},  {0, 0, -1}, {1, 0, 0},
                                     {-1, 0, 0}, {0, 1, 0},  {0, -1, 0}};
  static const float face_uv[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
  for (int f = 0; f < 6; f++) {
    for (int c = 0; c < 4; c++) {
      int v = f * 4 + c;
      for (int k = 0; k < 3; k++) {
        g_cube_pos[v * 3 + k] = face_v[f][c][k];
        g_cube_nrm[v * 3 + k] = face_n[f][k];
      }
      g_cube_uv[v * 2 + 0] = face_uv[c][0];
      g_cube_uv[v * 2 + 1] = face_uv[c][1];
    }
    int base = f * 4;
    g_cube_idx[f * 6 + 0] = (uint16_t)(base + 0);
    g_cube_idx[f * 6 + 1] = (uint16_t)(base + 1);
    g_cube_idx[f * 6 + 2] = (uint16_t)(base + 2);
    g_cube_idx[f * 6 + 3] = (uint16_t)(base + 0);
    g_cube_idx[f * 6 + 4] = (uint16_t)(base + 2);
    g_cube_idx[f * 6 + 5] = (uint16_t)(base + 3);
  }
  g_cube_pos_addr = gcopy(g_cube_pos, sizeof(g_cube_pos));
  g_cube_nrm_addr = gcopy(g_cube_nrm, sizeof(g_cube_nrm));
  g_cube_uv_addr = gcopy(g_cube_uv, sizeof(g_cube_uv));
  g_cube_idx_addr = gcopy(g_cube_idx, sizeof(g_cube_idx));
}

/* Ground: big quad in the XZ plane, two sets of UVs (brick + detail). */
static gaddr g_ground_pos_addr, g_ground_nrm_addr, g_ground_uv0_addr, g_ground_uv1_addr;

static void make_ground(void) {
  static const float pos[4][3] = {
      {-8, -1.6f, -8}, {8, -1.6f, -8}, {-8, -1.6f, 8}, {8, -1.6f, 8}};
  static const float uv0[4][2] = {{0, 0}, {5, 0}, {0, 5}, {5, 5}};
  static const float uv1[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
  float nrm[4][3];
  for (int i = 0; i < 4; i++) {
    nrm[i][0] = 0.0f;
    nrm[i][1] = 1.0f;
    nrm[i][2] = 0.0f;
  }
  g_ground_pos_addr = gcopy(pos, sizeof(pos));
  g_ground_nrm_addr = gcopy(nrm, sizeof(nrm));
  g_ground_uv0_addr = gcopy(uv0, sizeof(uv0));
  g_ground_uv1_addr = gcopy(uv1, sizeof(uv1));
}

/* Axis lines and points. */
static gaddr g_line_pos_addr, g_line_col_addr, g_point_pos_addr, g_point_col_addr;

static void make_lines_points(void) {
  /* World-space coordinates that stay inside the 1.5:1 frustum at z=-2.6. */
  static const float lp[4][3] = {
      {-1.30f, -1.24f, -2.6f}, {1.30f, -1.24f, -2.6f},   /* red -> yellow */
      {-1.55f, -1.24f, -2.6f}, {-1.55f, 1.20f, -2.6f}};  /* green -> cyan  */
  static const float lc[4][4] = {{1, 0.25f, 0.2f, 1},
                                 {1, 0.9f, 0.2f, 1},
                                 {0.2f, 1, 0.3f, 1},
                                 {0.2f, 0.9f, 1, 1}};
  static const float pp[4][3] = {{-0.90f, 1.02f, -2.6f},
                                 {-0.30f, 1.12f, -2.6f},
                                 {0.30f, 1.22f, -2.6f},
                                 {0.90f, 1.12f, -2.6f}};
  static const float pc[4][4] = {{1, 1, 0.2f, 1},
                                 {1, 0.5f, 0.2f, 1},
                                 {1, 0.2f, 0.6f, 1},
                                 {0.6f, 0.3f, 1, 1}};
  g_line_pos_addr = gcopy(lp, sizeof(lp));
  g_line_col_addr = gcopy(lc, sizeof(lc));
  g_point_pos_addr = gcopy(pp, sizeof(pp));
  g_point_col_addr = gcopy(pc, sizeof(pc));
}

/* -------------------------------------------------------------- textures */
static gaddr g_brick_addr, g_detail_addr, g_brick_mip1, g_brick_mip2;

static void make_textures(void) {
  enum { TW = 64, TH = 64 };
  uint8_t *img = (uint8_t *)malloc(TW * TH * 4);
  for (int y = 0; y < TH; y++) {
    for (int x = 0; x < TW; x++) {
      int bx = (x / 16) & 1;
      int by = (y / 16) & 1;
      int mortar = (x % 16 < 2) || (y % 16 < 2);
      int r, g, b;
      if (mortar) {
        r = 180;
        g = 175;
        b = 160;
      } else {
        r = bx ? 190 : 120;
        g = by ? 70 : 45;
        b = 40;
      }
      if (x == y) { /* white diagonal makes orientation obvious */
        r = g = b = 255;
      }
      uint8_t *p = img + ((size_t)y * TW + x) * 4;
      p[0] = (uint8_t)r;
      p[1] = (uint8_t)g;
      p[2] = (uint8_t)b;
      p[3] = 255;
    }
  }
  g_brick_addr = gcopy(img, (size_t)TW * TH * 4);
  /* mip levels (simple box filter) */
  for (int level = 1; level <= 2; level++) {
    int w = TW >> level, h = TH >> level;
    uint8_t *dst = (uint8_t *)malloc((size_t)w * h * 4);
    for (int y = 0; y < h; y++) {
      for (int x = 0; x < w; x++) {
        int acc[4] = {0, 0, 0, 0};
        for (int dy = 0; dy < 2; dy++)
          for (int dx = 0; dx < 2; dx++) {
            uint8_t *s = img + (((size_t)(y * 2 + dy) * TW) + (x * 2 + dx)) * 4;
            for (int k = 0; k < 4; k++) acc[k] += s[k];
          }
        uint8_t *d = dst + ((size_t)y * w + x) * 4;
        for (int k = 0; k < 4; k++) d[k] = (uint8_t)(acc[k] / 4);
      }
    }
    gaddr ga = gcopy(dst, (size_t)w * h * 4);
    if (level == 1)
      g_brick_mip1 = ga;
    else
      g_brick_mip2 = ga;
    free(dst);
  }
  free(img);

  /* Detail texture: bright procedural lightmap-like pattern so the modulated
   * ground stays visible. */
  enum { DW = 64, DH = 64 };
  uint8_t *det = (uint8_t *)malloc(DW * DH * 4);
  for (int y = 0; y < DH; y++) {
    for (int x = 0; x < DW; x++) {
      int v = 170 + ((((x / 8) ^ (y / 8)) & 1) ? 70 : 0);
      uint8_t *p = det + ((size_t)y * DW + x) * 4;
      p[0] = (uint8_t)v;
      p[1] = (uint8_t)(v - 10);
      p[2] = (uint8_t)(v - 20);
      p[3] = 255;
    }
  }
  g_detail_addr = gcopy(det, (size_t)DW * DH * 4);
  free(det);
}

static gaddr g_pvrtc_addr;
static GLsizei g_pvrtc_size;

/* Morton index of a word in a blocks_x x blocks_y grid (PVRTC storage order). */
static uint32_t pvrtc_word_index(int blocks_x, int blocks_y, int bx, int by) {
  int min_dim = blocks_x < blocks_y ? blocks_x : blocks_y;
  int max_value = blocks_x < blocks_y ? by : bx;
  uint32_t tw = 0, src = 1, dst = 1;
  int shift = 0;
  while (src < (uint32_t)min_dim) {
    if ((uint32_t)by & src) tw |= dst;
    if ((uint32_t)bx & src) tw |= dst << 1;
    src <<= 1;
    dst <<= 2;
    shift++;
  }
  return tw | ((uint32_t)(max_value >> shift) << (2 * shift));
}

/* Synthesise a PVRTC 4bpp image: a smooth red/green gradient across the 8x8
 * words with a fine checkerboard modulation, so both the block-colour
 * interpolation and the modulation path are visible.  Words are written in
 * Morton order, colour A is 5:5:4 in bits 1..14, colour B 5:5:5 in bits
 * 16..30 and both opaque flags sit at bit 15 of their half. */
static void make_pvrtc(void) {
  enum { W = 32, H = 32 };
  int bw = W / 4, bh = H / 4, blocks = bw * bh;
  uint8_t *data = (uint8_t *)calloc((size_t)blocks * 8, 1);
  for (int by = 0; by < bh; by++) {
    for (int bx = 0; bx < bw; bx++) {
      uint32_t idx = pvrtc_word_index(bw, bh, bx, by);
      uint8_t *p = data + (size_t)idx * 8;
      int r = 2 + bx * 26 / (bw - 1);
      int g = 2 + by * 26 / (bh - 1);
      int b4 = 4;
      uint32_t ca14 = ((uint32_t)r << 9) | ((uint32_t)g << 4) | (uint32_t)b4;
      uint32_t cb15 = ((uint32_t)((r + 5) & 31) << 10) |
                      ((uint32_t)((g + 6) & 31) << 5) | (uint32_t)((b4 * 2 + 14) & 31);
      uint32_t word1 = (ca14 << 1) | 0x8000u | (cb15 << 16) | 0x80000000u;
      uint32_t mod = 0;
      for (int i = 0; i < 16; i++) {
        uint32_t code = ((i / 4 + i % 4) & 1) ? 3u : 0u;
        mod |= code << (2 * i);
      }
      memcpy(p, &mod, 4);
      memcpy(p + 4, &word1, 4);
    }
  }
  g_pvrtc_addr = gcopy(data, (size_t)blocks * 8);
  g_pvrtc_size = (GLsizei)(blocks * 8);
  free(data);
}

/* -------------------------------------------------------------- FBO test */
static GLuint g_fbo_tex, g_fbo, g_depth_rb;
static GLuint g_vbo_pos, g_vbo_nrm, g_vbo_uv, g_vbo_idx;

static void make_fbo(void) {
  GLuint name = 0;
  gaddr p = galloc(4);
  glcall("glGenTextures", 2, 1, (uint32_t)p);
  memcpy(&name, gp(p), 4);
  g_fbo_tex = name;
  glcall("glBindTexture", 2, GL_TEXTURE_2D, g_fbo_tex);
  glcall("glTexImage2D", 9, GL_TEXTURE_2D, 0, GL_RGBA, 128, 128, 0, GL_RGBA,
         GL_UNSIGNED_BYTE, 0);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

  glcall("glGenRenderbuffersOES", 2, 1, (uint32_t)p);
  memcpy(&name, gp(p), 4);
  g_depth_rb = name;
  glcall("glBindRenderbufferOES", 2, GL_RENDERBUFFER_OES, g_depth_rb);
  glcall("glRenderbufferStorageOES", 4, GL_RENDERBUFFER_OES, GL_DEPTH_COMPONENT16_OES,
         128, 128);

  glcall("glGenFramebuffersOES", 2, 1, (uint32_t)p);
  memcpy(&name, gp(p), 4);
  g_fbo = name;
  glcall("glBindFramebufferOES", 2, GL_FRAMEBUFFER_OES, g_fbo);
  glcall("glFramebufferTexture2DOES", 5, GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES,
         GL_TEXTURE_2D, g_fbo_tex, 0);
  glcall("glFramebufferRenderbufferOES", 4, GL_FRAMEBUFFER_OES, GL_DEPTH_ATTACHMENT_OES,
         GL_RENDERBUFFER_OES, g_depth_rb);
  GLenum status = (GLenum)glcall("glCheckFramebufferStatusOES", 1, GL_FRAMEBUFFER_OES);
  printf("FBO status = 0x%04x (%s)\n", (unsigned)status,
         status == GL_FRAMEBUFFER_COMPLETE_OES ? "complete" : "INCOMPLETE");
  glcall("glBindFramebufferOES", 2, GL_FRAMEBUFFER_OES, 0);
}

static void make_vbo_cube(void) {
  GLuint names[4];
  gaddr p = galloc(16);
  glcall("glGenBuffers", 2, 4, (uint32_t)p);
  memcpy(names, gp(p), 16);
  g_vbo_pos = names[0];
  g_vbo_nrm = names[1];
  g_vbo_uv = names[2];
  g_vbo_idx = names[3];

  glcall("glBindBuffer", 2, GL_ARRAY_BUFFER, g_vbo_pos);
  glcall("glBufferData", 4, GL_ARRAY_BUFFER, (uint32_t)sizeof(g_cube_pos), g_cube_pos_addr,
         GL_STATIC_DRAW);
  glcall("glBindBuffer", 2, GL_ARRAY_BUFFER, g_vbo_nrm);
  glcall("glBufferData", 4, GL_ARRAY_BUFFER, (uint32_t)sizeof(g_cube_nrm), g_cube_nrm_addr,
         GL_STATIC_DRAW);
  glcall("glBindBuffer", 2, GL_ARRAY_BUFFER, g_vbo_uv);
  glcall("glBufferData", 4, GL_ARRAY_BUFFER, (uint32_t)sizeof(g_cube_uv), g_cube_uv_addr,
         GL_STATIC_DRAW);
  glcall("glBindBuffer", 2, GL_ELEMENT_ARRAY_BUFFER, g_vbo_idx);
  glcall("glBufferData", 4, GL_ELEMENT_ARRAY_BUFFER, (uint32_t)sizeof(g_cube_idx),
         g_cube_idx_addr, GL_STATIC_DRAW);
  glcall("glBindBuffer", 2, GL_ELEMENT_ARRAY_BUFFER, 0);
}

static void draw_vbo_cube(void) {
  glcall("glBindBuffer", 2, GL_ARRAY_BUFFER, g_vbo_pos);
  glcall("glVertexPointer", 4, 3, GL_FLOAT, 0, 0);
  glcall("glBindBuffer", 2, GL_ARRAY_BUFFER, g_vbo_nrm);
  glcall("glNormalPointer", 3, GL_FLOAT, 0, 0);
  glcall("glBindBuffer", 2, GL_ARRAY_BUFFER, g_vbo_uv);
  glcall("glTexCoordPointer", 4, 2, GL_FLOAT, 0, 0);
  glcall("glBindBuffer", 2, GL_ARRAY_BUFFER, 0);
  glcall("glBindBuffer", 2, GL_ELEMENT_ARRAY_BUFFER, g_vbo_idx);
  glcall("glDrawElements", 4, GL_TRIANGLES, 36, GL_UNSIGNED_SHORT, 0);
  glcall("glBindBuffer", 2, GL_ELEMENT_ARRAY_BUFFER, 0);
}

/* --------------------------------------------------------------- 2D helper */
static void draw_quad(float x0, float y0, float x1, float y1, float u0, float v0,
                      float u1, float v1) {
  static gaddr pos_addr, uv_addr;
  float pos[8] = {x0, y0, x1, y0, x0, y1, x1, y1};
  float uv[8] = {u0, v0, u1, v0, u0, v1, u1, v1};
  if (!pos_addr) {
    pos_addr = galloc(sizeof(pos));
    uv_addr = galloc(sizeof(uv));
  }
  memcpy(gp(pos_addr), pos, sizeof(pos));
  memcpy(gp(uv_addr), uv, sizeof(uv));
  glcall("glBindBuffer", 2, GL_ARRAY_BUFFER, 0);
  glcall("glVertexPointer", 4, 2, GL_FLOAT, 0, pos_addr);
  glcall("glTexCoordPointer", 4, 2, GL_FLOAT, 0, uv_addr);
  glcall("glDrawArrays", 3, GL_TRIANGLE_STRIP, 0, 4);
}

/* ------------------------------------------------------------ self checks
 * Pixel-exact checks for the state that the visual scene only exercises
 * indirectly: scissor, alpha test, blending, stencil, glCopyTexImage2D and
 * glGetError. Reads back through a real glReadPixels from the drawable. */
static int g_checks_run, g_checks_failed;

static uint32_t read_px(int x, int y_top) {
  gaddr tmp = galloc(4);
  glcall("glReadPixels", 7, x, 320 - 1 - y_top, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
  uint8_t p[4] = {0, 0, 0, 0};
  memcpy(p, gp(tmp), 4);
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static void check_px(const char *name, int x, int y, uint32_t want, int tol) {
  uint32_t got = read_px(x, y);
  int dr = abs((int)(got & 0xFF) - (int)(want & 0xFF));
  int dg = abs((int)((got >> 8) & 0xFF) - (int)((want >> 8) & 0xFF));
  int db = abs((int)((got >> 16) & 0xFF) - (int)((want >> 16) & 0xFF));
  int da = abs((int)((got >> 24) & 0xFF) - (int)((want >> 24) & 0xFF));
  bool ok = dr <= tol && dg <= tol && db <= tol && da <= tol;
  g_checks_run++;
  if (!ok) g_checks_failed++;
  printf("check %-26s %s  got=%08x want=%08x\n", name, ok ? "PASS" : "FAIL", got, want);
}

static void begin_2d(void) {
  glcall("glBindFramebufferOES", 2, GL_FRAMEBUFFER_OES, 0);
  glcall("glViewport", 4, 0, 0, 480, 320);
  glcall("glDisable", 1, GL_SCISSOR_TEST);
  glcall("glDisable", 1, GL_DEPTH_TEST);
  glcall("glDisable", 1, GL_LIGHTING);
  glcall("glDisable", 1, GL_FOG);
  glcall("glDisable", 1, GL_BLEND);
  glcall("glDisable", 1, GL_ALPHA_TEST);
  glcall("glDisable", 1, GL_STENCIL_TEST);
  glcall("glDisable", 1, GL_TEXTURE_2D);
  glcall("glMatrixMode", 1, GL_PROJECTION);
  glcall("glLoadIdentity", 0);
  glcall("glOrthof", 6, fb(0.0f), fb(480.0f), fb(0.0f), fb(320.0f), fb(-1.0f), fb(1.0f));
  glcall("glMatrixMode", 1, GL_MODELVIEW);
  glcall("glLoadIdentity", 0);
  glcall("glColor4f", 4, fb(1.0f), fb(1.0f), fb(1.0f), fb(1.0f));
  glcall("glEnableClientState", 1, GL_VERTEX_ARRAY);
  glcall("glDisableClientState", 1, GL_TEXTURE_COORD_ARRAY);
  glcall("glDisableClientState", 1, GL_NORMAL_ARRAY);
  glcall("glDisableClientState", 1, GL_COLOR_ARRAY);
  glcall("glBindBuffer", 2, GL_ARRAY_BUFFER, 0);
}

static void run_self_checks(void) {
  printf("--- state self checks ---\n");
  begin_2d();

  /* clear colour */
  glcall("glClearColor", 4, fb(1.0f), fb(0.0f), fb(0.0f), fb(1.0f));
  glcall("glClear", 1, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
  check_px("clear red", 240, 160, 0xFF0000FFu, 0);

  /* scissor */
  glcall("glEnable", 1, GL_SCISSOR_TEST);
  glcall("glScissor", 4, 0, 0, 240, 320);
  glcall("glClearColor", 4, fb(0.0f), fb(0.0f), fb(1.0f), fb(1.0f));
  glcall("glClear", 1, GL_COLOR_BUFFER_BIT);
  check_px("scissor inside blue", 100, 160, 0xFFFF0000u, 0);
  check_px("scissor outside red", 400, 160, 0xFF0000FFu, 0);
  glcall("glDisable", 1, GL_SCISSOR_TEST);

  /* alpha test */
  glcall("glClearColor", 4, fb(0.0f), fb(0.0f), fb(0.0f), fb(1.0f));
  glcall("glClear", 1, GL_COLOR_BUFFER_BIT);
  glcall("glEnable", 1, GL_ALPHA_TEST);
  glcall("glAlphaFunc", 2, GL_GREATER, fb(0.5f));
  glcall("glColor4f", 4, fb(0.0f), fb(1.0f), fb(0.0f), fb(0.25f));
  draw_quad(0, 0, 480, 320, 0, 0, 1, 1);
  check_px("alpha 0.25 discarded", 240, 160, 0xFF000000u, 0);
  glcall("glColor4f", 4, fb(0.0f), fb(1.0f), fb(0.0f), fb(0.9f));
  draw_quad(0, 0, 480, 320, 0, 0, 1, 1);
  check_px("alpha 0.9 kept", 240, 160, 0xE600FF00u, 0);
  glcall("glDisable", 1, GL_ALPHA_TEST);

  /* blending: 50% white over black = 50% grey */
  glcall("glClearColor", 4, fb(0.0f), fb(0.0f), fb(0.0f), fb(1.0f));
  glcall("glClear", 1, GL_COLOR_BUFFER_BIT);
  glcall("glEnable", 1, GL_BLEND);
  glcall("glBlendFunc", 2, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
  glcall("glColor4f", 4, fb(1.0f), fb(1.0f), fb(1.0f), fb(0.5f));
  draw_quad(0, 0, 480, 320, 0, 0, 1, 1);
  check_px("blend 50% white", 240, 160, 0xBF808080u, 1);
  glcall("glDisable", 1, GL_BLEND);

  /* stencil: mark left half, then draw red only where stencil == 1 */
  glcall("glClearStencil", 1, 0);
  glcall("glClearColor", 4, fb(0.0f), fb(0.0f), fb(0.0f), fb(1.0f));
  glcall("glClear", 1, GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
  glcall("glEnable", 1, GL_STENCIL_TEST);
  glcall("glStencilMask", 1, 0xFF);
  glcall("glStencilFunc", 3, GL_ALWAYS, 1, 0xFF);
  glcall("glStencilOp", 3, GL_KEEP, GL_KEEP, GL_REPLACE);
  glcall("glColor4f", 4, fb(0.0f), fb(0.0f), fb(1.0f), fb(1.0f));
  draw_quad(0, 0, 240, 320, 0, 0, 1, 1);
  glcall("glStencilFunc", 3, GL_EQUAL, 1, 0xFF);
  glcall("glStencilOp", 3, GL_KEEP, GL_KEEP, GL_KEEP);
  glcall("glColor4f", 4, fb(1.0f), fb(0.0f), fb(0.0f), fb(1.0f));
  draw_quad(0, 0, 480, 320, 0, 0, 1, 1);
  check_px("stencil masked red", 100, 160, 0xFF0000FFu, 0);
  check_px("stencil rejected black", 400, 160, 0xFF000000u, 0);
  glcall("glDisable", 1, GL_STENCIL_TEST);
  glcall("glStencilMask", 1, 0xFF);

  /* glCopyTexImage2D + sampling the copied texture */
  glcall("glClearColor", 4, fb(0.0f), fb(0.0f), fb(1.0f), fb(1.0f));
  glcall("glClear", 1, GL_COLOR_BUFFER_BIT);
  GLuint cpname = 0;
  gaddr cpaddr = galloc(4);
  glcall("glGenTextures", 2, 1, cpaddr);
  memcpy(&cpname, gp(cpaddr), 4);
  glcall("glBindTexture", 2, GL_TEXTURE_2D, cpname);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glcall("glCopyTexImage2D", 8, GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, 64, 64, 0);
  glcall("glEnable", 1, GL_TEXTURE_2D);
  glcall("glTexEnvi", 3, GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
  glcall("glColor4f", 4, fb(1.0f), fb(1.0f), fb(1.0f), fb(1.0f));
  glcall("glEnableClientState", 1, GL_TEXTURE_COORD_ARRAY);
  /* GL ortho y=40..120 maps to window rows 240..280 (top-down). */
  draw_quad(300, 40, 380, 120, 0, 0, 1, 1);
  check_px("copyteximage sample blue", 340, 260, 0xFFFF0000u, 0);

  GLenum err = (GLenum)glcall("glGetError", 0);
  g_checks_run++;
  if (err != GL_NO_ERROR) g_checks_failed++;
  printf("check %-26s %s  (0x%04x)\n", "glGetError clean", err == GL_NO_ERROR ? "PASS" : "FAIL",
         (unsigned)err);
  printf("--- %d checks, %d failed ---\n", g_checks_run, g_checks_failed);
}

/* --------------------------------------------------------------- 3D scene */static void set_perspective(void) {
  glcall("glMatrixMode", 1, GL_PROJECTION);
  glcall("glLoadIdentity", 0);
  glcall("glFrustumf", 6, fb(-0.75f), fb(0.75f), fb(-0.5f), fb(0.5f), fb(1.0f), fb(60.0f));
  glcall("glMatrixMode", 1, GL_MODELVIEW);
  glcall("glLoadIdentity", 0);
}

static void set_lighting(void) {
  float lp[4] = {1.0f, 5.0f, 1.0f, 1.0f};
  float amb[4] = {0.25f, 0.24f, 0.24f, 1.0f};
  float diff[4] = {0.95f, 0.9f, 0.82f, 1.0f};
  float spec[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  glcall("glMatrixMode", 1, GL_MODELVIEW);
  glcall("glLoadIdentity", 0);
  glcall("glLightfv", 3, GL_LIGHT0, GL_POSITION, gfloats(lp, 4));
  glcall("glLightfv", 3, GL_LIGHT0, GL_AMBIENT, gfloats(amb, 4));
  glcall("glLightfv", 3, GL_LIGHT0, GL_DIFFUSE, gfloats(diff, 4));
  glcall("glLightfv", 3, GL_LIGHT0, GL_SPECULAR, gfloats(spec, 4));
  glcall("glEnable", 1, GL_LIGHTING);
  glcall("glEnable", 1, GL_LIGHT0);
  glcall("glEnable", 1, GL_NORMALIZE);

  float m_amb[4] = {0.25f, 0.24f, 0.22f, 1.0f};
  float m_diff[4] = {0.85f, 0.82f, 0.78f, 1.0f};
  float m_spec[4] = {0.9f, 0.9f, 0.9f, 1.0f};
  glcall("glMaterialfv", 3, GL_FRONT_AND_BACK, GL_AMBIENT, gfloats(m_amb, 4));
  glcall("glMaterialfv", 3, GL_FRONT_AND_BACK, GL_DIFFUSE, gfloats(m_diff, 4));
  glcall("glMaterialfv", 3, GL_FRONT_AND_BACK, GL_SPECULAR, gfloats(m_spec, 4));
  glcall("glMaterialf", 3, GL_FRONT_AND_BACK, GL_SHININESS, fb(28.0f));
}

static void set_fog(void) {
  float fcol[4] = {0.05f, 0.07f, 0.12f, 1.0f};
  glcall("glEnable", 1, GL_FOG);
  glcall("glFogf", 2, GL_FOG_MODE, fb((float)GL_LINEAR));
  glcall("glFogfv", 2, GL_FOG_COLOR, gfloats(fcol, 4));
  glcall("glFogf", 2, GL_FOG_START, fb(4.0f));
  glcall("glFogf", 2, GL_FOG_END, fb(16.0f));
}

static void draw_world_client(float angle) {
  glcall("glEnable", 1, GL_DEPTH_TEST);
  glcall("glDepthFunc", 1, GL_LEQUAL);
  glcall("glEnable", 1, GL_CULL_FACE);
  glcall("glCullFace", 1, GL_BACK);
  glcall("glFrontFace", 1, GL_CCW);

  /* --- cube, two texture units disabled on unit 1 --- */
  glcall("glActiveTexture", 1, GL_TEXTURE0);
  glcall("glEnable", 1, GL_TEXTURE_2D);
  glcall("glBindTexture", 2, GL_TEXTURE_2D, 1);
  glcall("glActiveTexture", 1, GL_TEXTURE1);
  glcall("glDisable", 1, GL_TEXTURE_2D);
  glcall("glActiveTexture", 1, GL_TEXTURE0);

  glcall("glEnableClientState", 1, GL_VERTEX_ARRAY);
  glcall("glEnableClientState", 1, GL_NORMAL_ARRAY);
  glcall("glEnableClientState", 1, GL_TEXTURE_COORD_ARRAY);
  glcall("glDisableClientState", 1, GL_COLOR_ARRAY);
  glcall("glClientActiveTexture", 1, GL_TEXTURE0);
  glcall("glBindBuffer", 2, GL_ARRAY_BUFFER, 0);
  glcall("glVertexPointer", 4, 3, GL_FLOAT, 0, g_cube_pos_addr);
  glcall("glNormalPointer", 3, GL_FLOAT, 0, g_cube_nrm_addr);
  glcall("glTexCoordPointer", 4, 2, GL_FLOAT, 0, g_cube_uv_addr);
  glcall("glEnableClientState", 1, GL_TEXTURE_COORD_ARRAY);

  glcall("glPushMatrix", 0);
  glcall("glTranslatef", 3, fb(0.0f), fb(0.0f), fb(-4.3f));
  glcall("glRotatef", 4, fb(angle), fb(1.0f), fb(0.75f), fb(0.2f));
  glcall("glDrawElements", 4, GL_TRIANGLES, 36, GL_UNSIGNED_SHORT, g_cube_idx_addr);
  glcall("glPopMatrix", 0);

  /* --- fogged ground with two texture units --- */
  glcall("glDisable", 1, GL_CULL_FACE);
  glcall("glActiveTexture", 1, GL_TEXTURE1);
  glcall("glEnable", 1, GL_TEXTURE_2D);
  glcall("glBindTexture", 2, GL_TEXTURE_2D, 2);
  glcall("glTexEnvi", 3, GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
  glcall("glActiveTexture", 1, GL_TEXTURE0);

  glcall("glVertexPointer", 4, 3, GL_FLOAT, 0, g_ground_pos_addr);
  glcall("glNormalPointer", 3, GL_FLOAT, 0, g_ground_nrm_addr);
  glcall("glClientActiveTexture", 1, GL_TEXTURE0);
  glcall("glTexCoordPointer", 4, 2, GL_FLOAT, 0, g_ground_uv0_addr);
  glcall("glClientActiveTexture", 1, GL_TEXTURE1);
  glcall("glTexCoordPointer", 4, 2, GL_FLOAT, 0, g_ground_uv1_addr);
  glcall("glClientActiveTexture", 1, GL_TEXTURE0);
  glcall("glDrawArrays", 3, GL_TRIANGLE_STRIP, 0, 4);
  glcall("glActiveTexture", 1, GL_TEXTURE1);
  glcall("glDisable", 1, GL_TEXTURE_2D);
  glcall("glActiveTexture", 1, GL_TEXTURE0);

  /* --- coloured lines and points (no lighting/texture) --- */
  glcall("glDisable", 1, GL_LIGHTING);
  glcall("glDisable", 1, GL_TEXTURE_2D);
  glcall("glDisableClientState", 1, GL_NORMAL_ARRAY);
  glcall("glDisableClientState", 1, GL_TEXTURE_COORD_ARRAY);
  glcall("glEnableClientState", 1, GL_COLOR_ARRAY);
  glcall("glColorPointer", 4, 4, GL_FLOAT, 0, g_line_col_addr);
  glcall("glVertexPointer", 4, 3, GL_FLOAT, 0, g_line_pos_addr);
  glcall("glLineWidth", 1, fb(3.0f));
  glcall("glDrawArrays", 3, GL_LINES, 0, 4);

  glcall("glColorPointer", 4, 4, GL_FLOAT, 0, g_point_col_addr);
  glcall("glVertexPointer", 4, 3, GL_FLOAT, 0, g_point_pos_addr);
  glcall("glPointSize", 1, fb(9.0f));
  glcall("glDrawArrays", 3, GL_POINTS, 0, 4);
  glcall("glDisableClientState", 1, GL_COLOR_ARRAY);
  glcall("glEnable", 1, GL_LIGHTING);
}

/* -------------------------------------------------------- frame rendering */
static void render_frame1(float angle) {
  glcall("glViewport", 4, 0, 0, 480, 320);
  glcall("glDisable", 1, GL_SCISSOR_TEST);
  glcall("glClearColor", 4, fb(0.05f), fb(0.07f), fb(0.12f), fb(1.0f));
  glcall("glClearDepthf", 1, fb(1.0f));
  glcall("glClear", 1, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  set_perspective();
  set_lighting();
  set_fog();
  draw_world_client(angle);
}

static void render_fbo_scene(float angle) {
  glcall("glBindFramebufferOES", 2, GL_FRAMEBUFFER_OES, g_fbo);
  glcall("glViewport", 4, 0, 0, 128, 128);
  glcall("glDisable", 1, GL_SCISSOR_TEST);
  glcall("glClearColor", 4, fb(0.22f), fb(0.05f), fb(0.08f), fb(1.0f));
  glcall("glClearDepthf", 1, fb(1.0f));
  glcall("glClear", 1, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

  glcall("glMatrixMode", 1, GL_PROJECTION);
  glcall("glLoadIdentity", 0);
  glcall("glFrustumf", 6, fb(-1.0f), fb(1.0f), fb(-1.0f), fb(1.0f), fb(1.0f), fb(40.0f));
  glcall("glMatrixMode", 1, GL_MODELVIEW);
  glcall("glLoadIdentity", 0);
  glcall("glTranslatef", 3, fb(0.0f), fb(0.0f), fb(-3.6f));
  glcall("glRotatef", 4, fb(angle), fb(0.2f), fb(1.0f), fb(0.1f));

  glcall("glEnable", 1, GL_DEPTH_TEST);
  glcall("glEnable", 1, GL_CULL_FACE);
  glcall("glDisable", 1, GL_LIGHTING);
  glcall("glDisable", 1, GL_FOG);
  glcall("glEnable", 1, GL_TEXTURE_2D);
  glcall("glBindTexture", 2, GL_TEXTURE_2D, 1);
  glcall("glTexEnvi", 3, GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
  glcall("glColor4f", 4, fb(1.0f), fb(1.0f), fb(1.0f), fb(1.0f));

  glcall("glEnableClientState", 1, GL_VERTEX_ARRAY);
  glcall("glEnableClientState", 1, GL_NORMAL_ARRAY);
  glcall("glEnableClientState", 1, GL_TEXTURE_COORD_ARRAY);
  draw_vbo_cube();
  glcall("glDisableClientState", 1, GL_NORMAL_ARRAY);
  glcall("glDisableClientState", 1, GL_TEXTURE_COORD_ARRAY);

  /* Check that the FBO really received pixels. */
  gaddr readback = galloc(4 * 4 * 4);
  glcall("glPixelStorei", 2, GL_PACK_ALIGNMENT, 1);
  glcall("glReadPixels", 7, 8, 8, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, readback);
  uint8_t px[16];
  memcpy(px, gp(readback), 16);
  printf("FBO readback (8,8) = %u,%u,%u,%u\n", px[0], px[1], px[2], px[3]);
}

static void render_frame2(float angle) {
  render_fbo_scene(angle);

  glcall("glBindFramebufferOES", 2, GL_FRAMEBUFFER_OES, 0);
  glcall("glViewport", 4, 0, 0, 480, 320);
  glcall("glClearColor", 4, fb(0.05f), fb(0.07f), fb(0.12f), fb(1.0f));
  glcall("glClearDepthf", 1, fb(1.0f));
  glcall("glClear", 1, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

  glcall("glMatrixMode", 1, GL_PROJECTION);
  glcall("glLoadIdentity", 0);
  glcall("glOrthof", 6, fb(0.0f), fb(480.0f), fb(0.0f), fb(320.0f), fb(-1.0f), fb(1.0f));
  glcall("glMatrixMode", 1, GL_MODELVIEW);
  glcall("glLoadIdentity", 0);

  glcall("glDisable", 1, GL_DEPTH_TEST);
  glcall("glDisable", 1, GL_CULL_FACE);
  glcall("glDisable", 1, GL_LIGHTING);
  glcall("glDisable", 1, GL_FOG);
  glcall("glEnable", 1, GL_TEXTURE_2D);
  glcall("glEnable", 1, GL_BLEND);
  glcall("glBlendFunc", 2, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
  glcall("glEnableClientState", 1, GL_VERTEX_ARRAY);
  glcall("glEnableClientState", 1, GL_TEXTURE_COORD_ARRAY);
  glcall("glDisableClientState", 1, GL_COLOR_ARRAY);
  glcall("glDisableClientState", 1, GL_NORMAL_ARRAY);

  /* FBO colour texture, stretched to a square. */
  glcall("glBindTexture", 2, GL_TEXTURE_2D, g_fbo_tex);
  glcall("glTexEnvi", 3, GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
  glcall("glColor4f", 4, fb(1.0f), fb(1.0f), fb(1.0f), fb(1.0f));
  draw_quad(120, 40, 360, 280, 0, 0, 1, 1);

  /* Same texture again, blended at 50% alpha. */
  glcall("glColor4f", 4, fb(1.0f), fb(0.6f), fb(0.6f), fb(0.5f));
  draw_quad(20, 20, 146, 146, 0, 0, 1, 1);

  /* PVRTC compressed texture in the other corner. */
  glcall("glBindTexture", 2, GL_TEXTURE_2D, 3);
  glcall("glTexEnvi", 3, GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
  draw_quad(20, 180, 100, 260, 0, 0, 1, 1);

  glcall("glDisable", 1, GL_BLEND);
}

/* -------------------------------------------------------------------- main */
int main(void) {
  printf("iOSRuntime_nx software GLES1 test\n");

  if (!gmem_init(&g_iosrt.mem, 64u * 1024u * 1024u)) {
    fprintf(stderr, "guest memory init failed\n");
    return 1;
  }
  g_arg_stack = galloc(128);
  memset(&g_test_cpu, 0, sizeof(g_test_cpu));

  if (!swgl_init(480, 320)) {
    fprintf(stderr, "swgl_init failed\n");
    return 1;
  }

  printf("GL_VERSION   = %s\n",
         (const char *)gp((gaddr)glcall("glGetString", 1, GL_VERSION)));
  printf("GL_RENDERER  = %s\n",
         (const char *)gp((gaddr)glcall("glGetString", 1, GL_RENDERER)));
  printf("GL_EXTENSIONS= %s\n",
         (const char *)gp((gaddr)glcall("glGetString", 1, GL_EXTENSIONS)));

  gaddr q = galloc(64);
  glcall("glGetIntegerv", 2, GL_MAX_TEXTURE_SIZE, q);
  printf("GL_MAX_TEXTURE_SIZE = %d\n", *(int *)gp(q));
  glcall("glGetIntegerv", 2, GL_MAX_TEXTURE_UNITS, q);
  printf("GL_MAX_TEXTURE_UNITS = %d\n", *(int *)gp(q));
  glcall("glGetIntegerv", 2, GL_MAX_LIGHTS, q);
  printf("GL_MAX_LIGHTS = %d\n", *(int *)gp(q));

  make_cube();
  make_ground();
  make_lines_points();
  make_textures();
  make_pvrtc();

  /* texture 1: brick with 3 mip levels */
  glcall("glGenTextures", 2, 3, (uint32_t)q);
  GLuint tex[3];
  memcpy(tex, gp(q), 12);
  printf("textures = %u %u %u\n", tex[0], tex[1], tex[2]);

  glcall("glBindTexture", 2, GL_TEXTURE_2D, tex[0]);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
         GL_LINEAR_MIPMAP_LINEAR);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
  glcall("glTexImage2D", 9, GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA,
         GL_UNSIGNED_BYTE, g_brick_addr);
  glcall("glTexImage2D", 9, GL_TEXTURE_2D, 1, GL_RGBA, 32, 32, 0, GL_RGBA,
         GL_UNSIGNED_BYTE, g_brick_mip1);
  glcall("glTexImage2D", 9, GL_TEXTURE_2D, 2, GL_RGBA, 16, 16, 0, GL_RGBA,
         GL_UNSIGNED_BYTE, g_brick_mip2);

  /* texture 2: detail gradient */
  glcall("glBindTexture", 2, GL_TEXTURE_2D, tex[1]);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glcall("glTexImage2D", 9, GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA,
         GL_UNSIGNED_BYTE, g_detail_addr);

  /* texture 3: PVRTC 4bpp */
  glcall("glBindTexture", 2, GL_TEXTURE_2D, tex[2]);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glcall("glCompressedTexImage2D", 8, GL_TEXTURE_2D, 0,
         GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG, 32, 32, 0, (uint32_t)g_pvrtc_size,
         g_pvrtc_addr);
  glcall("glBindTexture", 2, GL_TEXTURE_2D, 0);

  make_fbo();
  make_vbo_cube();

  /* ---------------- frame 1 ---------------- */
  render_frame1(28.0f);
  if (!swgl_present()) {
    fprintf(stderr, "present failed\n");
    return 1;
  }
  if (g_captured) {
    save_ppm("work/swgl_cube.ppm", g_captured, g_captured_w, g_captured_h);
    printf("wrote work/swgl_cube.ppm (%dx%d)\n", g_captured_w, g_captured_h);
  }

  /* ---------------- frame 2 ---------------- */
  render_frame2(-35.0f);
  if (!swgl_present()) {
    fprintf(stderr, "present failed\n");
    return 1;
  }
  if (g_captured) {
    save_ppm("work/swgl_fbo.ppm", g_captured, g_captured_w, g_captured_h);
    printf("wrote work/swgl_fbo.ppm (%dx%d)\n", g_captured_w, g_captured_h);
  }

  /* ---------------- statistics / timing ---------------- */
  SwglStats stats;
  swgl_get_stats(&stats);
  printf("draws=%llu triangles=%llu texture_uploads=%llu fbo_switches=%llu\n",
         (unsigned long long)stats.draws, (unsigned long long)stats.triangles,
         (unsigned long long)stats.texture_uploads,
         (unsigned long long)stats.fbo_switches);
  printf("last_frame_ms=%.3f presents=%llu\n", stats.last_frame_ms,
         (unsigned long long)g_present_count);

  const int iters = 30;
  double t0 = (double)plat_time_us();
  for (int i = 0; i < iters; i++) {
    render_frame1(28.0f + (float)i);
    glcall("glClear", 1, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
  }
  double t1 = (double)plat_time_us();
  printf("timing: %.3f ms/frame (%.1f fps) over %d frames\n",
         (t1 - t0) / 1000.0 / (double)iters, (double)iters * 1e6 / (t1 - t0), iters);

  /* Fill-rate micro benchmarks: a full-screen quad in several states shows
   * where the fragment pipeline spends its time. */
  {
    glcall("glViewport", 4, 0, 0, 480, 320);
    glcall("glMatrixMode", 1, GL_PROJECTION);
    glcall("glLoadIdentity", 0);
    glcall("glOrthof", 6, fb(0.0f), fb(480.0f), fb(0.0f), fb(320.0f), fb(-1.0f),
           fb(1.0f));
    glcall("glMatrixMode", 1, GL_MODELVIEW);
    glcall("glLoadIdentity", 0);
    glcall("glDisable", 1, GL_DEPTH_TEST);
    glcall("glDisable", 1, GL_LIGHTING);
    glcall("glDisable", 1, GL_FOG);
    glcall("glDisable", 1, GL_BLEND);
    glcall("glDisable", 1, GL_ALPHA_TEST);
    glcall("glEnable", 1, GL_TEXTURE_2D);
    glcall("glBindTexture", 2, GL_TEXTURE_2D, tex[0]);
    glcall("glTexEnvi", 3, GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glcall("glColor4f", 4, fb(1.0f), fb(1.0f), fb(1.0f), fb(1.0f));
    glcall("glEnableClientState", 1, GL_VERTEX_ARRAY);
    glcall("glEnableClientState", 1, GL_TEXTURE_COORD_ARRAY);
    glcall("glDisableClientState", 1, GL_NORMAL_ARRAY);
    glcall("glBindBuffer", 2, GL_ARRAY_BUFFER, 0);
    const int fill_iters = 60;
    const double mpx = 480.0 * 320.0 / 1.0e6;
#define BENCH(label, setup)                                              \
    do {                                                                 \
      setup;                                                             \
      double f0 = (double)plat_time_us();                                \
      for (int i = 0; i < fill_iters; i++) draw_quad(0, 0, 480, 320, 0, 0, 4, 4); \
      double f1 = (double)plat_time_us();                                \
      double ms = (f1 - f0) / 1000.0 / (double)fill_iters;               \
      printf("fill %-22s %6.3f ms  (%.1f Mpx/s)\n", label, ms, mpx / ms * 1000.0); \
    } while (0)
    BENCH("textured linear", glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
          glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
    BENCH("textured nearest", glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
          glcall("glTexParameteri", 3, GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
    BENCH("untextured", glcall("glDisable", 1, GL_TEXTURE_2D));
    BENCH("textured + depth", glcall("glEnable", 1, GL_TEXTURE_2D);
          glcall("glEnable", 1, GL_DEPTH_TEST));
    BENCH("textured + fog", glcall("glDisable", 1, GL_DEPTH_TEST);
          glcall("glEnable", 1, GL_FOG);
          glcall("glFogf", 2, GL_FOG_MODE, fb((float)GL_LINEAR));
          glcall("glFogf", 2, GL_FOG_START, fb(1.0f));
          glcall("glFogf", 2, GL_FOG_END, fb(3.0f)));
#undef BENCH
  }

  run_self_checks();

  swgl_get_stats(&stats);
  printf("draw calls after timing: %llu triangles: %llu\n",
         (unsigned long long)stats.draws, (unsigned long long)stats.triangles);

  swgl_shutdown();
  gmem_shutdown(&g_iosrt.mem);
  printf("done\n");
  return 0;
}
