/**
 * @file swgl_internal.h
 * @brief Internal definitions of the iOSRuntime_nx software OpenGL ES 1.1 stack.
 *
 * This header is private to the swgl_*.c implementation files (and to the host
 * test tools/swgl_test.c). The public surface is iosrt/gles.h.
 *
 * Colour convention: all software-rendered pixels are 32-bit RGBA8888 stored
 * as a little-endian uint32 whose in-memory byte order is R,G,B,A
 * (value = R | G<<8 | B<<16 | A<<24). That is the layout the platform layer
 * expects from plat_present_rgba().
 *
 * The renderer is a fixed-function GLES1 pipeline:
 *   vertex arrays -> modelview/projection -> clipping -> viewport ->
 *   perspective-correct rasterisation -> per-fragment texture env, alpha test,
 *   stencil, depth, fog and blend -> RGBA8888 target.
 */
#ifndef IOSRT_SWGL_INTERNAL_H
#define IOSRT_SWGL_INTERNAL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <math.h>

#include "iosrt/iosrt.h"
#include "iosrt/mem.h"
#include "iosrt/cpu.h"
#include "iosrt/hle.h"
#include "iosrt/gles.h"
#include "iosrt/runtime.h"

/* ------------------------------------------------------------------ limits */
#define SWGL_MAX_MATRIX_STACK 16
#define SWGL_MAX_TEX_UNITS 2
#define SWGL_MAX_LIGHTS 8
#define SWGL_MAX_CLIP_PLANES 6
#define SWGL_MAX_MIP_LEVELS 12
#define SWGL_MAX_TEXTURE_OBJECTS 256
#define SWGL_MAX_BUFFER_OBJECTS 128
#define SWGL_MAX_FRAMEBUFFERS 64
#define SWGL_MAX_RENDERBUFFERS 64
#define SWGL_MAX_TEXTURE_SIZE 2048

/* ------------------------------------------------------------- GL constants
 * Only the subset the runtime needs; the project deliberately has no GL
 * headers. Names match the Khronos registry. */
#define GL_FALSE 0u
#define GL_TRUE 1u
#define GL_NO_ERROR 0u

#define GL_POINTS 0x0000u
#define GL_LINES 0x0001u
#define GL_LINE_LOOP 0x0002u
#define GL_LINE_STRIP 0x0003u
#define GL_TRIANGLES 0x0004u
#define GL_TRIANGLE_STRIP 0x0005u
#define GL_TRIANGLE_FAN 0x0006u

#define GL_DEPTH_BUFFER_BIT 0x00000100u
#define GL_STENCIL_BUFFER_BIT 0x00000400u
#define GL_COLOR_BUFFER_BIT 0x00004000u

#define GL_NEVER 0x0200u
#define GL_LESS 0x0201u
#define GL_EQUAL 0x0202u
#define GL_LEQUAL 0x0203u
#define GL_GREATER 0x0204u
#define GL_NOTEQUAL 0x0205u
#define GL_GEQUAL 0x0206u
#define GL_ALWAYS 0x0207u

#define GL_ZERO 0x0000u
#define GL_ONE 0x0001u
#define GL_SRC_COLOR 0x0300u
#define GL_ONE_MINUS_SRC_COLOR 0x0301u
#define GL_SRC_ALPHA 0x0302u
#define GL_ONE_MINUS_SRC_ALPHA 0x0303u
#define GL_DST_ALPHA 0x0304u
#define GL_ONE_MINUS_DST_ALPHA 0x0305u
#define GL_DST_COLOR 0x0306u
#define GL_ONE_MINUS_DST_COLOR 0x0307u
#define GL_SRC_ALPHA_SATURATE 0x0308u
#define GL_FUNC_ADD 0x8006u
#define GL_FUNC_SUBTRACT 0x800Au
#define GL_FUNC_REVERSE_SUBTRACT 0x800Bu

#define GL_KEEP 0x1E00u
#define GL_REPLACE 0x1E01u
#define GL_INCR 0x1E02u
#define GL_DECR 0x1E03u
#define GL_INVERT 0x150Au
#define GL_INCR_WRAP 0x8507u
#define GL_DECR_WRAP 0x8508u

#define GL_CCW 0x0901u
#define GL_CW 0x0900u
#define GL_FRONT 0x0404u
#define GL_BACK 0x0405u
#define GL_FRONT_AND_BACK 0x0408u

#define GL_CW_FACE GL_CW
#define GL_SMOOTH 0x1D01u
#define GL_FLAT 0x1D00u

#define GL_CULL_FACE 0x0B44u
#define GL_DEPTH_TEST 0x0B71u
#define GL_BLEND 0x0BE2u
#define GL_ALPHA_TEST 0x0BC0u
#define GL_SCISSOR_TEST 0x0C11u
#define GL_STENCIL_TEST 0x0B90u
#define GL_LIGHTING 0x0B50u
#define GL_FOG 0x0B60u
#define GL_COLOR_MATERIAL 0x0B57u
#define GL_NORMALIZE 0x0BA1u
#define GL_RESCALE_NORMAL 0x803Au
#define GL_POLYGON_OFFSET_FILL 0x8037u
#define GL_MULTISAMPLE 0x809Du
#define GL_SAMPLE_ALPHA_TO_COVERAGE 0x809Eu
#define GL_SAMPLE_COVERAGE 0x80A0u
#define GL_LINE_SMOOTH 0x0B20u
#define GL_POINT_SMOOTH 0x0B10u
#define GL_DITHER 0x0BD0u
#define GL_TEXTURE_2D 0x0DE1u
#define GL_LIGHT0 0x4000u
#define GL_LIGHT1 0x4001u
#define GL_LIGHT2 0x4002u
#define GL_LIGHT3 0x4003u
#define GL_LIGHT4 0x4004u
#define GL_LIGHT5 0x4005u
#define GL_LIGHT6 0x4006u
#define GL_LIGHT7 0x4007u
#define GL_CLIP_PLANE0 0x3000u
#define GL_CLIP_PLANE1 0x3001u
#define GL_CLIP_PLANE2 0x3002u
#define GL_CLIP_PLANE3 0x3003u
#define GL_CLIP_PLANE4 0x3004u
#define GL_CLIP_PLANE5 0x3005u

#define GL_TEXTURE_MAG_FILTER 0x2800u
#define GL_TEXTURE_MIN_FILTER 0x2801u
#define GL_TEXTURE_WRAP_S 0x2802u
#define GL_TEXTURE_WRAP_T 0x2803u
#define GL_NEAREST 0x2600u
#define GL_LINEAR 0x2601u
#define GL_NEAREST_MIPMAP_NEAREST 0x2700u
#define GL_LINEAR_MIPMAP_NEAREST 0x2701u
#define GL_NEAREST_MIPMAP_LINEAR 0x2702u
#define GL_LINEAR_MIPMAP_LINEAR 0x2703u
#define GL_REPEAT 0x2901u
#define GL_CLAMP_TO_EDGE 0x812Fu
#define GL_MIRRORED_REPEAT 0x8370u

#define GL_ALPHA 0x1906u
#define GL_RGB 0x1907u
#define GL_RGBA 0x1908u
#define GL_LUMINANCE 0x1909u
#define GL_LUMINANCE_ALPHA 0x190Au
#define GL_RGBA4 0x8056u
#define GL_RGB5_A1 0x8057u
#define GL_RGB565 0x8D62u
#define GL_RGBA8_OES 0x8058u
#define GL_RGB8_OES 0x8051u
#define GL_DEPTH_COMPONENT 0x1902u
#define GL_STENCIL_INDEX 0x1901u

#define GL_UNSIGNED_BYTE 0x1401u
#define GL_UNSIGNED_SHORT 0x1403u
#define GL_UNSIGNED_SHORT_4_4_4_4 0x8033u
#define GL_UNSIGNED_SHORT_5_5_5_1 0x8034u
#define GL_UNSIGNED_SHORT_5_6_5 0x8363u
#define GL_FLOAT 0x1406u
#define GL_FIXED 0x140Cu
#define GL_BYTE 0x1400u
#define GL_SHORT 0x1402u

#define GL_TEXTURE_ENV 0x2300u
#define GL_TEXTURE_ENV_MODE 0x2200u
#define GL_TEXTURE_ENV_COLOR 0x2201u
#define GL_MODULATE 0x2100u
#define GL_DECAL 0x2101u
#define GL_ADD 0x0104u
#define GL_COMBINE 0x8570u
#define GL_COMBINE_RGB 0x8571u
#define GL_COMBINE_ALPHA 0x8572u
#define GL_RGB_SCALE 0x8573u
#define GL_ALPHA_SCALE 0x0D1Cu
#define GL_SRC0_RGB 0x8580u
#define GL_SRC1_RGB 0x8581u
#define GL_SRC2_RGB 0x8582u
#define GL_SRC0_ALPHA 0x8588u
#define GL_SRC1_ALPHA 0x8589u
#define GL_SRC2_ALPHA 0x858Au
#define GL_OPERAND0_RGB 0x8590u
#define GL_OPERAND1_RGB 0x8591u
#define GL_OPERAND2_RGB 0x8592u
#define GL_OPERAND0_ALPHA 0x8598u
#define GL_OPERAND1_ALPHA 0x8599u
#define GL_OPERAND2_ALPHA 0x859Au
#define GL_INTERPOLATE 0x8575u
#define GL_SUBTRACT 0x84E7u
#define GL_ADD_SIGNED 0x8574u
#define GL_DOT3_RGB 0x86AEu
#define GL_DOT3_RGBA 0x86AFu
#define GL_PREVIOUS 0x8578u
#define GL_PRIMARY_COLOR 0x8577u
#define GL_CONSTANT 0x8576u
#define GL_TEXTURE 0x1702u

#define GL_TEXTURE0 0x84C0u
#define GL_TEXTURE1 0x84C1u
#define GL_ACTIVE_TEXTURE 0x84E0u
#define GL_CLIENT_ACTIVE_TEXTURE 0x84E1u
#define GL_MAX_TEXTURE_UNITS 0x84E2u

#define GL_MODELVIEW 0x1700u
#define GL_PROJECTION 0x1701u
#define GL_TEXTURE_MATRIX_MODE GL_TEXTURE
#define GL_MODELVIEW_MATRIX 0x0BA6u
#define GL_PROJECTION_MATRIX 0x0BA7u
#define GL_TEXTURE_MATRIX 0x0BA8u
#define GL_VIEWPORT 0x0BA2u
#define GL_SCISSOR_BOX 0x0C10u

#define GL_MAX_TEXTURE_SIZE 0x0D33u
#define GL_MAX_LIGHTS 0x0D31u
#define GL_MAX_CLIP_PLANES 0x0D32u
#define GL_MAX_VIEWPORT_DIMS 0x0D3Au
#define GL_MAX_ELEMENTS_VERTICES 0x80E8u
#define GL_MAX_ELEMENTS_INDICES 0x80E9u
#define GL_MAX_TEXTURE_ANISOTROPY 0x84FFu
#define GL_MAX_VERTEX_UNITS_OES 0x86A4u
#define GL_NUM_COMPRESSED_TEXTURE_FORMATS 0x86A2u
#define GL_COMPRESSED_TEXTURE_FORMATS 0x86A3u
#define GL_ALIASED_LINE_WIDTH_RANGE 0x846Eu
#define GL_ALIASED_POINT_SIZE_RANGE 0x846Du
#define GL_IMPLEMENTATION_COLOR_READ_FORMAT_OES 0x8B9Bu
#define GL_IMPLEMENTATION_COLOR_READ_TYPE_OES 0x8B9Au

#define GL_DEPTH_BITS 0x0D56u
#define GL_STENCIL_BITS 0x0D57u
#define GL_RED_BITS 0x0D52u
#define GL_GREEN_BITS 0x0D53u
#define GL_BLUE_BITS 0x0D54u
#define GL_ALPHA_BITS 0x0D55u
#define GL_SUBPIXEL_BITS 0x0D50u
#define GL_SAMPLES 0x80A9u
#define GL_SAMPLE_BUFFERS 0x80A8u

#define GL_DEPTH_RANGE 0x0B70u
#define GL_DEPTH_FUNC 0x0B74u
#define GL_DEPTH_WRITEMASK 0x0B72u
#define GL_DEPTH_CLEAR_VALUE 0x0B73u
#define GL_COLOR_CLEAR_VALUE 0x0C22u
#define GL_COLOR_WRITEMASK 0x0C23u
#define GL_CURRENT_COLOR 0x0B00u
#define GL_CURRENT_NORMAL 0x0B02u
#define GL_CURRENT_TEXTURE_COORDS 0x0B03u
#define GL_LINE_WIDTH 0x0B21u
#define GL_POINT_SIZE 0x0B11u
#define GL_POINT_SIZE_MIN 0x8126u
#define GL_POINT_SIZE_MAX 0x8127u
#define GL_POINT_DISTANCE_ATTENUATION 0x8129u
#define GL_LINE_SMOOTH_HINT 0x0C52u
#define GL_POLYGON_OFFSET_FACTOR 0x8038u
#define GL_POLYGON_OFFSET_UNITS 0x2A00u
#define GL_SHADE_MODEL 0x0B54u
#define GL_ALPHA_TEST_FUNC 0x0BC1u
#define GL_ALPHA_TEST_REF 0x0BC2u
#define GL_BLEND_SRC 0x0BE1u
#define GL_BLEND_DST 0x0BE0u
#define GL_STENCIL_FUNC 0x0B92u
#define GL_STENCIL_REF 0x0B97u
#define GL_STENCIL_VALUE_MASK 0x0B93u
#define GL_STENCIL_WRITEMASK 0x0B98u
#define GL_STENCIL_FAIL 0x0B94u
#define GL_STENCIL_PASS_DEPTH_FAIL 0x0B95u
#define GL_STENCIL_PASS_DEPTH_PASS 0x0B96u
#define GL_STENCIL_CLEAR_VALUE 0x0B91u
#define GL_FRONT_FACE 0x0B46u
#define GL_CULL_FACE_MODE 0x0B45u
#define GL_MATRIX_MODE 0x0BA0u

#define GL_FOG_MODE 0x0B65u
#define GL_FOG_DENSITY 0x0B62u
#define GL_FOG_START 0x0B63u
#define GL_FOG_END 0x0B64u
#define GL_FOG_COLOR 0x0B66u
#define GL_FOG_HINT 0x0C54u
#define GL_EXP 0x0800u
#define GL_EXP2 0x0801u

#define GL_LIGHT_MODEL_AMBIENT 0x0B53u
#define GL_LIGHT_MODEL_TWO_SIDE 0x0B52u
#define GL_AMBIENT 0x1200u
#define GL_DIFFUSE 0x1201u
#define GL_SPECULAR 0x1202u
#define GL_POSITION 0x1203u
#define GL_SPOT_DIRECTION 0x1204u
#define GL_SPOT_EXPONENT 0x1205u
#define GL_SPOT_CUTOFF 0x1206u
#define GL_CONSTANT_ATTENUATION 0x1207u
#define GL_LINEAR_ATTENUATION 0x1208u
#define GL_QUADRATIC_ATTENUATION 0x1209u
#define GL_EMISSION 0x1600u
#define GL_SHININESS 0x1601u
#define GL_AMBIENT_AND_DIFFUSE 0x1602u

#define GL_PACK_ALIGNMENT 0x0D05u
#define GL_UNPACK_ALIGNMENT 0x0CF5u

#define GL_VENDOR 0x1F00u
#define GL_RENDERER 0x1F01u
#define GL_VERSION 0x1F02u
#define GL_EXTENSIONS 0x1F03u

#define GL_INVALID_ENUM 0x0500u
#define GL_INVALID_VALUE 0x0501u
#define GL_INVALID_OPERATION 0x0502u
#define GL_OUT_OF_MEMORY 0x0505u
#define GL_INVALID_FRAMEBUFFER_OPERATION_OES 0x0506u

#define GL_VERTEX_ARRAY 0x8074u
#define GL_NORMAL_ARRAY 0x8075u
#define GL_COLOR_ARRAY 0x8076u
#define GL_TEXTURE_COORD_ARRAY 0x8078u
#define GL_VERTEX_ARRAY_SIZE 0x807Au
#define GL_VERTEX_ARRAY_TYPE 0x807Bu
#define GL_VERTEX_ARRAY_STRIDE 0x807Cu
#define GL_VERTEX_ARRAY_POINTER 0x808Eu
#define GL_NORMAL_ARRAY_TYPE 0x807Eu
#define GL_NORMAL_ARRAY_STRIDE 0x807Fu
#define GL_NORMAL_ARRAY_POINTER 0x808Fu
#define GL_COLOR_ARRAY_SIZE 0x8081u
#define GL_COLOR_ARRAY_TYPE 0x8082u
#define GL_COLOR_ARRAY_STRIDE 0x8083u
#define GL_COLOR_ARRAY_POINTER 0x8090u
#define GL_TEXTURE_COORD_ARRAY_SIZE 0x8088u
#define GL_TEXTURE_COORD_ARRAY_TYPE 0x8089u
#define GL_TEXTURE_COORD_ARRAY_STRIDE 0x808Au
#define GL_TEXTURE_COORD_ARRAY_POINTER 0x8092u

#define GL_ARRAY_BUFFER 0x8892u
#define GL_ELEMENT_ARRAY_BUFFER 0x8893u
#define GL_ARRAY_BUFFER_BINDING 0x8894u
#define GL_ELEMENT_ARRAY_BUFFER_BINDING 0x8895u
#define GL_STATIC_DRAW 0x88E4u
#define GL_DYNAMIC_DRAW 0x88E8u
#define GL_STREAM_DRAW 0x88E0u

#define GL_TEXTURE_BINDING_2D 0x8069u

#define GL_FRAMEBUFFER_OES 0x8D40u
#define GL_RENDERBUFFER_OES 0x8D41u
#define GL_COLOR_ATTACHMENT0_OES 0x8CE0u
#define GL_DEPTH_ATTACHMENT_OES 0x8D00u
#define GL_STENCIL_ATTACHMENT_OES 0x8D20u
#define GL_FRAMEBUFFER_COMPLETE_OES 0x8CD5u
#define GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_OES 0x8CD6u
#define GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT_OES 0x8CD7u
#define GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS_OES 0x8CD9u
#define GL_FRAMEBUFFER_UNSUPPORTED_OES 0x8CDDu
#define GL_FRAMEBUFFER_BINDING_OES 0x8CA6u
#define GL_RENDERBUFFER_BINDING_OES 0x8CA7u
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_OES 0x8CD0u
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_OES 0x8CD1u
#define GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL_OES 0x8CD2u
#define GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE_OES 0x8CD3u
#define GL_RENDERBUFFER_WIDTH_OES 0x8D42u
#define GL_RENDERBUFFER_HEIGHT_OES 0x8D43u
#define GL_RENDERBUFFER_INTERNAL_FORMAT_OES 0x8D44u
#define GL_RENDERBUFFER_RED_SIZE_OES 0x8D50u
#define GL_RENDERBUFFER_GREEN_SIZE_OES 0x8D51u
#define GL_RENDERBUFFER_BLUE_SIZE_OES 0x8D52u
#define GL_RENDERBUFFER_ALPHA_SIZE_OES 0x8D53u
#define GL_RENDERBUFFER_DEPTH_SIZE_OES 0x8D54u
#define GL_RENDERBUFFER_STENCIL_SIZE_OES 0x8D55u
#define GL_RENDERBUFFER_SIZE_MAX 0x8D56u
#define GL_DEPTH_COMPONENT16_OES 0x81A5u
#define GL_DEPTH_COMPONENT24_OES 0x81A6u
#define GL_DEPTH_COMPONENT32_OES 0x81A7u
#define GL_STENCIL_INDEX8_OES 0x8D48u
#define GL_DEPTH24_STENCIL8_OES 0x88F0u

#define GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG 0x8C00u
#define GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG 0x8C01u
#define GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG 0x8C02u
#define GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG 0x8C03u
#define GL_COMPRESSED_RGBA_PVRTC_2BPPV2_IMG 0x9137u
#define GL_COMPRESSED_RGBA_PVRTC_4BPPV2_IMG 0x9138u

/* --------------------------------------------------------------- utilities */
static inline float swgl_bits_to_float(uint32_t u) {
  float f;
  memcpy(&f, &u, sizeof(f));
  return f;
}
static inline uint32_t swgl_float_to_bits(float f) {
  uint32_t u;
  memcpy(&u, &f, sizeof(u));
  return u;
}
static inline uint32_t swgl_pack_rgba(int r, int g, int b, int a) {
  return (uint32_t)(r & 0xFF) | ((uint32_t)(g & 0xFF) << 8) |
         ((uint32_t)(b & 0xFF) << 16) | ((uint32_t)(a & 0xFF) << 24);
}
static inline int swgl_clamp255(float v) {
  int i = (int)(v + 0.5f);
  return i < 0 ? 0 : (i > 255 ? 255 : i);
}
static inline float swgl_clampf(float v, float lo, float hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}
static inline GuestMem *swgl_mem(void) { return &g_iosrt.mem; }

/* ------------------------------------------------------------- state types */
typedef struct SwglMatStack {
  float m[SWGL_MAX_MATRIX_STACK][16];
  int top;
} SwglMatStack;

typedef struct SwglLight {
  bool enabled;
  float position[4];   /* eye space (transformed when glLightfv(POSITION) ran) */
  float ambient[4];
  float diffuse[4];
  float specular[4];
  float spot_dir[3];   /* eye space */
  float spot_exponent;
  float spot_cutoff;   /* degrees, 180 = no spot */
  float atten[3];      /* constant, linear, quadratic */
} SwglLight;

typedef struct SwglMaterial {
  float ambient[4], diffuse[4], specular[4], emissive[4];
  float shininess;
} SwglMaterial;

typedef struct SwglTexEnv {
  GLenum mode;
  float color[4];
  GLenum combine_rgb, combine_alpha;
  GLenum rgb_src[3], alpha_src[3];
  GLenum rgb_op[3], alpha_op[3];
  float rgb_scale, alpha_scale;
} SwglTexEnv;

typedef struct SwglTexLevel {
  int w, h;
  uint32_t *pixels;
} SwglTexLevel;

typedef struct SwglTexture {
  bool used;
  GLuint id;
  int level_count;                         /* highest uploaded level + 1 */
  SwglTexLevel level[SWGL_MAX_MIP_LEVELS];
  GLenum min_filter, mag_filter;
  GLenum wrap_s, wrap_t;
  GLenum internal_format;
  int width, height;                       /* level 0 size, 0 if undefined */
  bool flip_v;                             /* rendered into as a texture target */
} SwglTexture;

typedef struct SwglBuffer {
  bool used;
  GLuint id;
  uint8_t *data;
  size_t size;
  GLenum usage;
} SwglBuffer;

typedef struct SwglRbo {
  bool used;
  GLuint id;
  int w, h;
  GLenum format;
  uint32_t *color;
  float *depth;
  uint8_t *stencil;
} SwglRbo;

typedef struct SwglAttachment {
  GLenum type; /* 0 none, 1 texture object, 2 renderbuffer object */
  GLuint name;
  GLint level;
} SwglAttachment;

typedef struct SwglFbo {
  bool used;
  GLuint id;
  SwglAttachment color, depth, stencil;
  float *owned_depth;   /* used when no real depth attachment exists */
  uint8_t *owned_stencil;
  int owned_w, owned_h;
} SwglFbo;

typedef struct SwglArray {
  bool enabled;
  GLint size;
  GLenum type;
  GLsizei stride;
  gaddr ptr;
  GLuint buffer;
} SwglArray;

typedef struct SwglTarget {
  uint32_t *color;
  float *depth;
  uint8_t *stencil;
  int w, h;
} SwglTarget;

typedef struct SwglCtx {
  bool inited;
  int width, height;              /* default framebuffer size */

  uint32_t *default_color;
  float *default_depth;
  uint8_t *default_stencil;

  SwglTarget target;              /* where rasterisation currently goes */
  GLuint cur_fbo;
  GLuint cur_rbo;

  /* matrices */
  SwglMatStack mv, proj;
  SwglMatStack tex_mat[SWGL_MAX_TEX_UNITS];
  GLenum matrix_mode;

  /* fixed function state */
  int active_texture, client_active_texture;
  bool tex_enabled[SWGL_MAX_TEX_UNITS];
  GLuint bound_tex[SWGL_MAX_TEX_UNITS];

  float current_color[4];
  float current_normal[3];
  float current_texcoord[SWGL_MAX_TEX_UNITS][4];

  float clear_color[4];
  float clear_depth;
  int clear_stencil;
  bool color_mask[4];
  bool depth_mask;
  GLenum depth_func;
  float depth_range[2];

  bool blend_enabled;
  GLenum blend_src, blend_dst;

  bool alpha_test;
  GLenum alpha_func;
  float alpha_ref;

  bool cull;
  GLenum cull_face;
  GLenum front_face;

  bool scissor_test;
  GLint scissor[4];
  GLint viewport[4];

  GLenum shade_model;

  bool fog_enabled;
  GLenum fog_mode;
  float fog_density, fog_start, fog_end;
  float fog_color[4];

  bool lighting;
  bool two_side;
  bool color_material;
  float light_model_ambient[4];
  SwglLight light[SWGL_MAX_LIGHTS];
  SwglMaterial material_front, material_back;

  bool stencil_test;
  GLenum stencil_func;
  GLint stencil_ref;
  GLuint stencil_value_mask;
  GLuint stencil_write_mask;
  GLenum stencil_fail, stencil_zfail, stencil_zpass;

  float line_width, point_size;
  float point_size_min, point_size_max;
  float point_atten[3];
  float polygon_offset_factor, polygon_offset_units;

  bool clip_enabled[SWGL_MAX_CLIP_PLANES];
  float clip_plane[SWGL_MAX_CLIP_PLANES][4];

  SwglArray vertex_array, normal_array, color_array;
  SwglArray texcoord_array[SWGL_MAX_TEX_UNITS];

  SwglTexEnv tex_env[SWGL_MAX_TEX_UNITS];

  int unpack_alignment, pack_alignment;

  GLuint bound_array_buffer, bound_element_buffer;

  uint32_t caps;                  /* SWGL_CAP_* bits */
  GLenum error;

  gaddr str_vendor, str_renderer, str_version, str_extensions;

  SwglStats stats;
  uint64_t frame_start_us;
  double last_frame_ms;
} SwglCtx;

extern SwglCtx g_gl;

/* Capability bits (global caps; GL_TEXTURE_2D is per texture unit). */
enum {
  SWGL_CAP_ALPHA_TEST = 0,
  SWGL_CAP_BLEND,
  SWGL_CAP_COLOR_MATERIAL,
  SWGL_CAP_CULL_FACE,
  SWGL_CAP_DEPTH_TEST,
  SWGL_CAP_DITHER,
  SWGL_CAP_FOG,
  SWGL_CAP_LIGHTING,
  SWGL_CAP_NORMALIZE,
  SWGL_CAP_POLYGON_OFFSET_FILL,
  SWGL_CAP_RESCALE_NORMAL,
  SWGL_CAP_SCISSOR_TEST,
  SWGL_CAP_STENCIL_TEST,
  SWGL_CAP_LINE_SMOOTH,
  SWGL_CAP_POINT_SMOOTH,
  SWGL_CAP_MULTISAMPLE,
  SWGL_CAP_SAMPLE_ALPHA_TO_COVERAGE,
  SWGL_CAP_SAMPLE_COVERAGE,
  SWGL_CAP_CLIP_PLANE0,
  SWGL_CAP_CLIP_PLANE1 = SWGL_CAP_CLIP_PLANE0 + 1,
  SWGL_CAP_CLIP_PLANE2 = SWGL_CAP_CLIP_PLANE0 + 2,
  SWGL_CAP_CLIP_PLANE3 = SWGL_CAP_CLIP_PLANE0 + 3,
  SWGL_CAP_CLIP_PLANE4 = SWGL_CAP_CLIP_PLANE0 + 4,
  SWGL_CAP_CLIP_PLANE5 = SWGL_CAP_CLIP_PLANE0 + 5,
  SWGL_CAP_LIGHT0 = SWGL_CAP_CLIP_PLANE0 + 6,
  SWGL_CAP_LIGHT7 = SWGL_CAP_LIGHT0 + 7,
  SWGL_CAP_COUNT = 32
};

#define SWGL_CAP_BIT(c) (1u << (c))
#define SWGL_CAP_ON(c) ((g_gl.caps & SWGL_CAP_BIT(c)) != 0)
#define SWGL_CAP_SET(c, on) \
  do { if (on) g_gl.caps |= SWGL_CAP_BIT(c); else g_gl.caps &= ~SWGL_CAP_BIT(c); } while (0)

/* ------------------------------------------------------------ matrix helpers
 * Implemented in swgl_state.c. Matrices are column-major like GL. */
void swgl_mat_identity(float m[16]);
void swgl_mat_multiply(float out[16], const float a[16], const float b[16]);
void swgl_mat_load(float dst[16], const float src[16]);
void swgl_mat_translate(float m[16], float x, float y, float z);
void swgl_mat_scale(float m[16], float x, float y, float z);
void swgl_mat_rotate(float m[16], float angle_deg, float x, float y, float z);
void swgl_mat_frustum(float m[16], float l, float r, float b, float t, float n, float f);
void swgl_mat_ortho(float m[16], float l, float r, float b, float t, float n, float f);
void swgl_normal_matrix(const float mv[16], float out[9]);
void swgl_transform_point(const float m[16], const float p[4], float out[4]);

/* ------------------------------------------------------------ state (state.c) */
void swgl_state_defaults(void);
void swgl_set_error(GLenum err);

void swgl_gl_enable(GLenum cap);
void swgl_gl_disable(GLenum cap);
GLboolean swgl_gl_is_enabled(GLenum cap);
void swgl_gl_enable_client_state(GLenum array);
void swgl_gl_disable_client_state(GLenum array);

void swgl_gl_matrix_mode(GLenum mode);
void swgl_gl_load_identity(void);
void swgl_gl_load_matrixf(const float *m);
void swgl_gl_mult_matrixf(const float *m);
void swgl_gl_push_matrix(void);
void swgl_gl_pop_matrix(void);
void swgl_gl_translatef(float x, float y, float z);
void swgl_gl_scalef(float x, float y, float z);
void swgl_gl_rotatef(float angle, float x, float y, float z);
void swgl_gl_frustumf(float l, float r, float b, float t, float n, float f);
void swgl_gl_orthof(float l, float r, float b, float t, float n, float f);

void swgl_gl_viewport(GLint x, GLint y, GLsizei w, GLsizei h);
void swgl_gl_scissor(GLint x, GLint y, GLsizei w, GLsizei h);
void swgl_gl_clear_color(float r, float g, float b, float a);
void swgl_gl_clear_depthf(float d);
void swgl_gl_clear(GLbitfield mask);
void swgl_gl_clear_stencil(GLint s);

void swgl_gl_blend_func(GLenum src, GLenum dst);
void swgl_gl_depth_func(GLenum func);
void swgl_gl_depth_mask(GLboolean flag);
void swgl_gl_depth_range(float n, float f);
void swgl_gl_alpha_func(GLenum func, float ref);
void swgl_gl_cull_face(GLenum mode);
void swgl_gl_front_face(GLenum mode);
void swgl_gl_shade_model(GLenum mode);
void swgl_gl_color_mask(GLboolean r, GLboolean g, GLboolean b, GLboolean a);
void swgl_gl_color4f(float r, float g, float b, float a);
void swgl_gl_color4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a);
void swgl_gl_normal3f(float x, float y, float z);

void swgl_gl_fogf(GLenum pname, float param);
void swgl_gl_fogfv(GLenum pname, const float *params);
void swgl_gl_light_modelfv(GLenum pname, const float *params);
void swgl_gl_lightf(GLenum light, GLenum pname, float param);
void swgl_gl_lightfv(GLenum light, GLenum pname, const float *params);
void swgl_gl_materialf(GLenum face, GLenum pname, float param);
void swgl_gl_materialfv(GLenum face, GLenum pname, const float *params);
void swgl_gl_clip_planef(GLenum plane, const float *eqn);
void swgl_gl_pixel_storei(GLenum pname, GLint param);
void swgl_gl_point_parameterf(GLenum pname, float param);
void swgl_gl_point_size(float size);
void swgl_gl_line_width(float width);
void swgl_gl_polygon_offset(float factor, float units);
void swgl_gl_stencil_func(GLenum func, GLint ref, GLuint mask);
void swgl_gl_stencil_mask(GLuint mask);
void swgl_gl_stencil_op(GLenum sfail, GLenum zfail, GLenum zpass);
void swgl_gl_hint(GLenum target, GLenum mode);

void swgl_gl_active_texture(GLenum texture);
void swgl_gl_client_active_texture(GLenum texture);
void swgl_gl_vertex_pointer(GLint size, GLenum type, GLsizei stride, gaddr ptr);
void swgl_gl_normal_pointer(GLenum type, GLsizei stride, gaddr ptr);
void swgl_gl_color_pointer(GLint size, GLenum type, GLsizei stride, gaddr ptr);
void swgl_gl_texcoord_pointer(GLint size, GLenum type, GLsizei stride, gaddr ptr);

void swgl_gl_gen_buffers(GLsizei n, gaddr out);
void swgl_gl_delete_buffers(GLsizei n, gaddr names);
void swgl_gl_bind_buffer(GLenum target, GLuint buffer);
void swgl_gl_buffer_data(GLenum target, size_t size, gaddr data, GLenum usage);
void swgl_gl_buffer_subdata(GLenum target, size_t offset, size_t size, gaddr data);
SwglBuffer *swgl_buffer_get(GLuint id);

GLenum swgl_gl_get_error(void);
gaddr swgl_gl_get_string(GLenum name);
void swgl_gl_get_booleanv(GLenum pname, gaddr out);
void swgl_gl_get_floatv(GLenum pname, gaddr out);
void swgl_gl_get_integerv(GLenum pname, gaddr out);
void swgl_gl_get_pointerv(GLenum pname, gaddr out);

/* --------------------------------------------------------- textures (texture.c) */
void swgl_tex_init(void);
void swgl_tex_shutdown(void);
SwglTexture *swgl_tex_get(GLuint id);
SwglTexture *swgl_tex_default(void);
void swgl_gl_gen_textures(GLsizei n, gaddr out);
void swgl_gl_delete_textures(GLsizei n, gaddr names);
void swgl_gl_bind_texture(GLenum target, GLuint id);
void swgl_gl_tex_image_2d(GLenum target, GLint level, GLenum internalformat,
                          GLsizei width, GLsizei height, GLint border,
                          GLenum format, GLenum type, gaddr pixels);
void swgl_gl_tex_sub_image_2d(GLenum target, GLint level, GLint x, GLint y,
                              GLsizei width, GLsizei height, GLenum format,
                              GLenum type, gaddr pixels);
void swgl_gl_compressed_tex_image_2d(GLenum target, GLint level, GLenum format,
                                     GLsizei width, GLsizei height, GLint border,
                                     GLsizei image_size, gaddr data);
void swgl_gl_copy_tex_image_2d(GLenum target, GLint level, GLenum internalformat,
                               GLint x, GLint y, GLsizei width, GLsizei height,
                               GLint border);
void swgl_gl_tex_parameter_i(GLenum target, GLenum pname, GLint param);
void swgl_gl_tex_parameter_f(GLenum target, GLenum pname, GLfloat param);
void swgl_gl_tex_env_f(GLenum target, GLenum pname, float param);
void swgl_gl_tex_env_fv(GLenum target, GLenum pname, const float *params);
void swgl_gl_tex_env_i(GLenum target, GLenum pname, GLint param);
void swgl_gl_tex_env_x(GLenum target, GLenum pname, GLfixed param);
bool swgl_tex_level_for(const SwglTexture *t, float lod, int *level, bool *linear);

/* ------------------------------------------------------- texture sampling
 * Inline so the rasteriser's inner loop does not pay a call per fragment.
 * `level` is selected once per triangle by swgl_tex_level_for(). */
static inline int swgl_wrap_coord(GLenum mode, int i, int size) {
  if (size <= 1) return 0;
  switch (mode) {
    case GL_REPEAT: {
      int m = i % size;
      return m < 0 ? m + size : m;
    }
    case GL_MIRRORED_REPEAT: {
      int period = size * 2;
      int m = i % period;
      if (m < 0) m += period;
      return m < size ? m : period - 1 - m;
    }
    case GL_CLAMP_TO_EDGE:
    default:
      return i < 0 ? 0 : (i >= size ? size - 1 : i);
  }
}

static inline int swgl_fast_floor(float v) {
  int i = (int)v;
  if ((float)i > v) i--;
  return i;
}

static inline float swgl_repeat_frac(float t) {
  if (!(t > -1.0e7f && t < 1.0e7f)) return 0.0f;
  int i = (int)t;
  if ((float)i > t) i--;
  return t - (float)i;
}

static inline float swgl_wrap_texcoord(GLenum mode, float t) {
  switch (mode) {
    case GL_REPEAT:
      return swgl_repeat_frac(t);
    case GL_MIRRORED_REPEAT: {
      if (!(t >= -1e9f && t <= 1e9f)) return 0.0f;
      float f = t - 2.0f * floorf(t * 0.5f);
      if (f < 0.0f) f += 2.0f;
      return f >= 1.0f ? 2.0f - f : f;
    }
    case GL_CLAMP_TO_EDGE:
    default:
      return t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
  }
}

static inline int swgl_texel_int(uint32_t c, int shift) { return (int)((c >> shift) & 0xFF); }
static inline void swgl_tap_indices(GLenum mode, int i, int size, int *a, int *b) {
  int i1 = i + 1;
  switch (mode) {
    case GL_REPEAT:
      *a = (i < 0) ? size - 1 : (i >= size ? 0 : i);
      *b = (i1 >= size) ? 0 : (i1 < 0 ? size - 1 : i1);
      return;
    case GL_CLAMP_TO_EDGE:
      *a = i < 0 ? 0 : (i >= size ? size - 1 : i);
      *b = i1 < 0 ? 0 : (i1 >= size ? size - 1 : i1);
      return;
    default:
      *a = swgl_wrap_coord(mode, i, size);
      *b = swgl_wrap_coord(mode, i1, size);
      return;
  }
}

static inline uint32_t swgl_sample_texture(const SwglTexture *t, int level, float u,
                                           float v, bool linear) {
  if (!t) return 0xFFFFFFFFu;
  if (level < 0) level = 0;
  if (level >= SWGL_MAX_MIP_LEVELS) level = SWGL_MAX_MIP_LEVELS - 1;
  while (level > 0 && !t->level[level].pixels) level--;
  const SwglTexLevel *lv = &t->level[level];
  if (!lv->pixels || lv->w <= 0 || lv->h <= 0) {
    /* Incomplete texture: GL samples white. */
    return 0xFFFFFFFFu;
  }
  const int w = lv->w, h = lv->h;
  float uu = swgl_wrap_texcoord(t->wrap_s, u);
  float vv = swgl_wrap_texcoord(t->wrap_t, v);
  if (t->flip_v) vv = 1.0f - vv;

  if (!linear) {
    int ix = (int)(uu * (float)w);
    int iy = (int)(vv * (float)h);
    if (ix >= w) ix = w - 1;
    if (iy >= h) iy = h - 1;
    return lv->pixels[(size_t)iy * w + ix];
  }

  float fx = uu * (float)w - 0.5f;
  float fy = vv * (float)h - 0.5f;
  int x0 = swgl_fast_floor(fx);
  int y0 = swgl_fast_floor(fy);
  float tx = fx - (float)x0;
  float ty = fy - (float)y0;
  int xa, xb, ya, yb;
  swgl_tap_indices(t->wrap_s, x0, w, &xa, &xb);
  swgl_tap_indices(t->wrap_t, y0, h, &ya, &yb);
  const uint32_t *row0 = lv->pixels + (size_t)ya * w;
  const uint32_t *row1 = lv->pixels + (size_t)yb * w;
  uint32_t c00 = row0[xa];
  uint32_t c10 = row0[xb];
  uint32_t c01 = row1[xa];
  uint32_t c11 = row1[xb];
  int iw00 = (int)((1.0f - tx) * (1.0f - ty) * 256.0f + 0.5f);
  int iw10 = (int)(tx * (1.0f - ty) * 256.0f + 0.5f);
  int iw01 = (int)((1.0f - tx) * ty * 256.0f + 0.5f);
  int iw11 = 256 - iw00 - iw10 - iw01;
  /* Two-lane SWAR: lane 0 holds R (or G), lane 1 holds B (or A). Values are
   * <=255 and the weights sum to 256, so each lane fits in 16 bits. */
  uint32_t x00 = c00 & 0x00FF00FFu, y00 = (c00 >> 8) & 0x00FF00FFu;
  uint32_t x10 = c10 & 0x00FF00FFu, y10 = (c10 >> 8) & 0x00FF00FFu;
  uint32_t x01 = c01 & 0x00FF00FFu, y01 = (c01 >> 8) & 0x00FF00FFu;
  uint32_t x11 = c11 & 0x00FF00FFu, y11 = (c11 >> 8) & 0x00FF00FFu;
  uint32_t xs = x00 * (uint32_t)iw00 + x10 * (uint32_t)iw10 +
                x01 * (uint32_t)iw01 + x11 * (uint32_t)iw11;
  uint32_t ys = y00 * (uint32_t)iw00 + y10 * (uint32_t)iw10 +
                y01 * (uint32_t)iw01 + y11 * (uint32_t)iw11;
  return ((xs >> 8) & 0xFFu) | (((ys >> 8) & 0xFFu) << 8) |
         (((xs >> 24) & 0xFFu) << 16) | (((ys >> 24) & 0xFFu) << 24);
}

/* --------------------------------------------------------- draw (raster.c) */
void swgl_draw_arrays(GLenum mode, GLint first, GLsizei count);
void swgl_draw_elements(GLenum mode, GLsizei count, GLenum type, gaddr indices);

/* -------------------------------------------------- target/FBO (present.c) */
bool swgl_init(int width, int height);
void swgl_shutdown(void);
bool swgl_present(void);
const uint32_t *swgl_color_buffer(void);
int swgl_width(void);
int swgl_height(void);
void swgl_get_stats(SwglStats *out);

void swgl_target_refresh(void);
SwglTarget *swgl_target(void);
SwglFbo *swgl_fbo_get(GLuint id);
SwglRbo *swgl_rbo_get(GLuint id);
void swgl_gl_gen_framebuffers(GLsizei n, gaddr out);
void swgl_gl_delete_framebuffers(GLsizei n, gaddr names);
void swgl_gl_bind_framebuffer(GLenum target, GLuint id);
void swgl_gl_framebuffer_texture_2d(GLenum target, GLenum attachment,
                                    GLenum textarget, GLuint texture, GLint level);
void swgl_gl_framebuffer_renderbuffer(GLenum target, GLenum attachment,
                                      GLenum rbtarget, GLuint rb);
GLenum swgl_gl_check_framebuffer_status(GLenum target);
void swgl_gl_get_framebuffer_attachment_parameteriv(GLenum target, GLenum attachment,
                                                    GLenum pname, gaddr out);
void swgl_gl_gen_renderbuffers(GLsizei n, gaddr out);
void swgl_gl_delete_renderbuffers(GLsizei n, gaddr names);
void swgl_gl_bind_renderbuffer(GLenum target, GLuint id);
void swgl_gl_renderbuffer_storage(GLenum target, GLenum internalformat,
                                  GLsizei width, GLsizei height);
void swgl_gl_get_renderbuffer_parameteriv(GLenum target, GLenum pname, gaddr out);
void swgl_gl_read_pixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format,
                         GLenum type, gaddr pixels);
void swgl_fbo_texture_deleted(GLuint id);
void swgl_fbo_renderbuffer_deleted(GLuint id);
bool swgl_fbo_uses_texture(GLuint fbo_id, GLuint tex_id);

/* ------------------------------------------------------- imports (imports.c) */
const GlImport *swgl_imports(void);
int swgl_import_count(void);

#endif /* IOSRT_SWGL_INTERNAL_H */
