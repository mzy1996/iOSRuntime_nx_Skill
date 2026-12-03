/**
 * @file gles.h
 * @brief OpenGL ES 1.x implementation used by the guest application.
 *
 * The iOS app renders with fixed-function OpenGL ES 1.1 (EAGLView + CAEAGLLayer).
 * There is no GPU driver usable from stock Switch homebrew, so this module is a
 * complete software implementation: matrix stack, lighting, texturing, fog,
 * alpha blending, depth/stencil, vertex arrays, VBOs and OES framebuffer
 * objects. It renders into an RGBA8888 buffer that the platform layer presents.
 */
#ifndef IOSRT_GLES_H
#define IOSRT_GLES_H

#include <stdint.h>
#include <stdbool.h>
#include "iosrt/cpu.h"
#include "iosrt/hle.h"

typedef uint32_t GLenum;
typedef uint32_t GLbitfield;
typedef uint32_t GLuint;
typedef int32_t GLint;
typedef int32_t GLsizei;
typedef uint8_t GLboolean;
typedef uint8_t GLubyte;
typedef int16_t GLshort;
typedef uint16_t GLushort;
typedef float GLfloat;
typedef int32_t GLfixed;
typedef uint32_t GLsizeiptr;

/** One GL entry point, name without the "gl" prefix ("Clear" -> "glClear"). */
typedef struct GlImport {
  const char *name; /**< Full import name, e.g. "glClearColor". */
  HleFn fn;
} GlImport;

/** Create the software GL context with a default framebuffer of w*h. */
bool swgl_init(int width, int height);
void swgl_shutdown(void);

/** All OpenGLES imports; registered by the runtime at startup. */
const GlImport *swgl_imports(void);
int swgl_import_count(void);

/** Present the current drawable (called by -[EAGLContext presentRenderbuffer:]).
 *  Returns true when a frame was handed to the platform. */
bool swgl_present(void);

/** Default framebuffer pixels, RGBA8888, w*h. */
const uint32_t *swgl_color_buffer(void);
int swgl_width(void);
int swgl_height(void);

/** Statistics for logs. */
typedef struct SwglStats {
  uint64_t draws, triangles, texture_uploads, fbo_switches;
  double last_frame_ms;
} SwglStats;
void swgl_get_stats(SwglStats *out);

#endif /* IOSRT_GLES_H */
