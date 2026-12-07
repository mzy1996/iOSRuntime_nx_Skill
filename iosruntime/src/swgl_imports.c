/**
 * @file swgl_imports.c
 * @brief HLE import table for OpenGL ES 1.1: 104 entry points.
 *
 * Each wrapper only marshals guest arguments (softfp raw bits in r0..r3, the
 * rest on the guest stack via cpu_arg()) and calls into the state machine,
 * texture manager or rasteriser. Pointers are guest addresses and are
 * translated with g2h()/gmem_valid(). Floats arrive as their IEEE-754 bit
 * pattern because the ARM EABI used by the guest passes them in core
 * registers ("softfp").
 */
#include "iosrt/swgl_internal.h"
#include "iosrt/log.h"
#include <stdlib.h>

#define TAG "swgl"

static inline float fbits(uint32_t u) { return swgl_bits_to_float(u); }
static inline float fx(uint32_t u) { return (float)(int32_t)u * (1.0f / 65536.0f); }
static inline GLint iarg(int v) { return (GLint)v; }

/* Validated guest float pointer (NULL when the range is invalid). */
static const float *fp(uint32_t addr, int count) {
  GuestMem *m = swgl_mem();
  if (!addr || !gmem_valid(m, addr, (size_t)count * sizeof(float))) return NULL;
  return (const float *)(m->arena + addr);
}

#define GLFN(name) \
  static uint32_t name(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)

/* ------------------------------------------------------------ texture state */
GLFN(i_glActiveTexture) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_active_texture((GLenum)a0);
  return 0;
}

GLFN(i_glClientActiveTexture) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_client_active_texture((GLenum)a0);
  return 0;
}

extern Cpu *g_cpu;
GLFN(i_glBindTexture) {
  /* ZI_TRACE_BIND=<id>: log the guest call site that binds one texture, so an
   * unknown overlay texture can be traced back to its sprite/code. */
  {
    static long want = -2;
    if (want == -2) {
      const char *e = getenv("ZI_TRACE_BIND");
      want = e ? strtol(e, NULL, 0) : -1;
    }
    if (want >= 0 && (long)a1 == want && g_cpu) {
      SwglTexture *t = swgl_tex_get((GLuint)a1);
      LOGW("gl", "bind tex %ld from guest lr=%08x size=%dx%d", want,
           (unsigned)g_cpu->r[14], t ? t->level[0].w : -1, t ? t->level[0].h : -1);
    }
  }
  (void)cpu;
  swgl_gl_bind_texture((GLenum)a0, (GLuint)a1);
  return 0;
}

GLFN(i_glGenTextures) {
  (void)cpu;
  swgl_gl_gen_textures((GLsizei)a0, (gaddr)a1);
  return 0;
}

GLFN(i_glDeleteTextures) {
  (void)cpu;
  swgl_gl_delete_textures((GLsizei)a0, (gaddr)a1);
  return 0;
}

GLFN(i_glTexImage2D) {
  swgl_gl_tex_image_2d((GLenum)a0, (GLint)a1, (GLenum)a2, (GLsizei)a3,
                       (GLsizei)cpu_arg(cpu, 4), (GLint)cpu_arg(cpu, 5),
                       (GLenum)cpu_arg(cpu, 6), (GLenum)cpu_arg(cpu, 7),
                       (gaddr)cpu_arg(cpu, 8));
  return 0;
}

GLFN(i_glTexSubImage2D) {
  swgl_gl_tex_sub_image_2d((GLenum)a0, (GLint)a1, (GLint)a2, (GLint)a3,
                           (GLsizei)cpu_arg(cpu, 4), (GLsizei)cpu_arg(cpu, 5),
                           (GLenum)cpu_arg(cpu, 6), (GLenum)cpu_arg(cpu, 7),
                           (gaddr)cpu_arg(cpu, 8));
  return 0;
}

GLFN(i_glCompressedTexImage2D) {
  {
    static int mode = -1;
    if (mode < 0) mode = getenv("ZI_TRACE_TEX") ? 1 : 0;
    if (mode)
      LOGI(TAG, "CompressedTexImage2D level=%u fmt=%04x %dx%d size=%u data=%08x", a1, a2, a3,
           cpu_arg(cpu, 4), cpu_arg(cpu, 6), cpu_arg(cpu, 7));
  }
  swgl_gl_compressed_tex_image_2d((GLenum)a0, (GLint)a1, (GLenum)a2, (GLsizei)a3,
                                  (GLsizei)cpu_arg(cpu, 4), (GLint)cpu_arg(cpu, 5),
                                  (GLsizei)cpu_arg(cpu, 6), (gaddr)cpu_arg(cpu, 7));
  return 0;
}

GLFN(i_glCopyTexImage2D) {
  {
    static int on = -1;
    if (on < 0) on = getenv("ZI_TRACE_COPY") ? 1 : 0;
    if (on) {
      extern unsigned g_swgl_present_count;
      LOGW("gl", "glCopyTexImage2D level=%d fmt=0x%x w=%d at present %u", (int)a1, (unsigned)a2,
           (int)a3, g_swgl_present_count);
    }
  }
  swgl_gl_copy_tex_image_2d((GLenum)a0, (GLint)a1, (GLenum)a2, (GLint)a3,
                            (GLint)cpu_arg(cpu, 4), (GLsizei)cpu_arg(cpu, 5),
                            (GLsizei)cpu_arg(cpu, 6), (GLint)cpu_arg(cpu, 7));
  return 0;
}

GLFN(i_glTexParameterf) {
  (void)cpu;
  swgl_gl_tex_parameter_f((GLenum)a0, (GLenum)a1, fbits(a2));
  return 0;
}

GLFN(i_glTexParameteri) {
  (void)cpu;
  swgl_gl_tex_parameter_i((GLenum)a0, (GLenum)a1, (GLint)a2);
  return 0;
}

GLFN(i_glTexParameterx) {
  (void)cpu;
  swgl_gl_tex_parameter_i((GLenum)a0, (GLenum)a1, (GLint)((int32_t)a2 >> 16));
  return 0;
}

GLFN(i_glTexEnvf) {
  (void)cpu;
  swgl_gl_tex_env_f((GLenum)a0, (GLenum)a1, fbits(a2));
  return 0;
}

GLFN(i_glTexEnvi) {
  (void)cpu;
  swgl_gl_tex_env_i((GLenum)a0, (GLenum)a1, (GLint)a2);
  return 0;
}

GLFN(i_glTexEnvx) {
  (void)cpu;
  swgl_gl_tex_env_x((GLenum)a0, (GLenum)a1, (GLfixed)a2);
  return 0;
}

GLFN(i_glTexEnvfv) {
  (void)cpu;
  swgl_gl_tex_env_fv((GLenum)a0, (GLenum)a1, fp(a2, 4));
  return 0;
}

/* ------------------------------------------------------------ raster state */
GLFN(i_glEnable) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_enable((GLenum)a0);
  return 0;
}

GLFN(i_glDisable) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_disable((GLenum)a0);
  return 0;
}

GLFN(i_glEnableClientState) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_enable_client_state((GLenum)a0);
  return 0;
}

GLFN(i_glDisableClientState) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_disable_client_state((GLenum)a0);
  return 0;
}

GLFN(i_glClear) {
  /* ZI_TRACE_CLEAR: log clears with the current clear colour and the frame. */
  {
    static int on = -1;
    if (on < 0) on = getenv("ZI_TRACE_CLEAR") ? 1 : 0;
    if (on) {
      extern unsigned g_swgl_present_count;
      LOGW("gl", "glClear(0x%x) at present %u colour=(%g %g %g %g)", (unsigned)a0,
           g_swgl_present_count, g_gl.clear_color[0], g_gl.clear_color[1],
           g_gl.clear_color[2], g_gl.clear_color[3]);
    }
  }
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_clear((GLbitfield)a0);
  return 0;
}

GLFN(i_glClearColor) {
  (void)cpu;
  swgl_gl_clear_color(fbits(a0), fbits(a1), fbits(a2), fbits(a3));
  return 0;
}

GLFN(i_glClearDepthf) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_clear_depthf(fbits(a0));
  return 0;
}

GLFN(i_glClearStencil) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_clear_stencil((GLint)a0);
  return 0;
}

GLFN(i_glColorMask) {
  (void)cpu;
  swgl_gl_color_mask((GLboolean)a0, (GLboolean)a1, (GLboolean)a2, (GLboolean)a3);
  return 0;
}

GLFN(i_glDepthMask) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_depth_mask((GLboolean)a0);
  return 0;
}

GLFN(i_glDepthFunc) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_depth_func((GLenum)a0);
  return 0;
}

GLFN(i_glDepthRangef) {
  (void)cpu;
  swgl_gl_depth_range(fbits(a0), fbits(a1));
  return 0;
}

GLFN(i_glBlendFunc) {
  (void)cpu; (void)a2; (void)a3;
  swgl_gl_blend_func((GLenum)a0, (GLenum)a1);
  return 0;
}

GLFN(i_glAlphaFunc) {
  (void)cpu; (void)a2; (void)a3;
  swgl_gl_alpha_func((GLenum)a0, fbits(a1));
  return 0;
}

GLFN(i_glCullFace) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_cull_face((GLenum)a0);
  return 0;
}

GLFN(i_glFrontFace) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_front_face((GLenum)a0);
  return 0;
}

GLFN(i_glShadeModel) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_shade_model((GLenum)a0);
  return 0;
}

GLFN(i_glViewport) {
  /* ZI_TRACE_VIEWPORT: viewport changes (a shrunken viewport would render the
   * world into a corner while the HUD still covers the screen). */
  {
    static int on = -1;
    if (on < 0) on = getenv("ZI_TRACE_VIEWPORT") ? 1 : 0;
    if (on) {
      extern unsigned g_swgl_present_count;
      LOGW("gl", "glViewport(%d,%d,%d,%d) at present %u", (int)a0, (int)a1, (int)a2, (int)a3,
           g_swgl_present_count);
    }
  }
  static int trace = -1;
  if (trace < 0) trace = getenv("ZI_TRACE_GL") ? 1 : 0;
  if (trace)
    LOGI(TAG, "glViewport(%d,%d,%d,%d) lr=%08x", (int)a0, (int)a1, (int)a2, (int)a3, cpu->r[14]);
  swgl_gl_viewport((GLint)a0, (GLint)a1, (GLsizei)a2, (GLsizei)a3);
  return 0;
}

GLFN(i_glScissor) {
  (void)cpu;
  swgl_gl_scissor((GLint)a0, (GLint)a1, (GLsizei)a2, (GLsizei)a3);
  return 0;
}

GLFN(i_glPixelStorei) {
  (void)cpu; (void)a2; (void)a3;
  swgl_gl_pixel_storei((GLenum)a0, (GLint)a1);
  return 0;
}

GLFN(i_glHint) {
  (void)cpu; (void)a2; (void)a3;
  swgl_gl_hint((GLenum)a0, (GLenum)a1);
  return 0;
}

GLFN(i_glLineWidth) {
  (void)cpu;
  swgl_gl_line_width(fbits(a0));
  return 0;
}

GLFN(i_glPointSize) {
  (void)cpu;
  swgl_gl_point_size(fbits(a0));
  return 0;
}

GLFN(i_glPointParameterf) {
  (void)cpu; (void)a2; (void)a3;
  swgl_gl_point_parameterf((GLenum)a0, fbits(a1));
  return 0;
}

GLFN(i_glPolygonOffset) {
  (void)cpu;
  swgl_gl_polygon_offset(fbits(a0), fbits(a1));
  return 0;
}

GLFN(i_glStencilFunc) {
  (void)cpu;
  swgl_gl_stencil_func((GLenum)a0, (GLint)a1, (GLuint)a2);
  return 0;
}

GLFN(i_glStencilMask) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_stencil_mask((GLuint)a0);
  return 0;
}

GLFN(i_glStencilOp) {
  (void)cpu;
  swgl_gl_stencil_op((GLenum)a0, (GLenum)a1, (GLenum)a2);
  return 0;
}

GLFN(i_glClipPlanef) {
  (void)cpu;
  swgl_gl_clip_planef((GLenum)a0, fp(a1, 4));
  return 0;
}

/* ------------------------------------------------------------------ matrices */
GLFN(i_glMatrixMode) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  swgl_gl_matrix_mode((GLenum)a0);
  return 0;
}

GLFN(i_glLoadIdentity) {
  (void)cpu; (void)a0; (void)a1; (void)a2; (void)a3;
  swgl_gl_load_identity();
  return 0;
}

GLFN(i_glLoadMatrixf) {
  (void)cpu;
  {
    const float *mm = fp(a0, 16);
    if (mm) {
      int bad = 0;
      for (int i = 0; i < 16; i++) {
        float v = mm[i];
        if (!(v == v) || v > 1e30f || v < -1e30f) bad = 1;
      }
      static int dumped;
      if (bad && dumped < 2 && getenv("ZI_NAN_WATCH")) {
        dumped++;
        {
          const float *mm = fp(a0, 16);
          LOGW(TAG, "glLoadMatrixf got a non-finite matrix from %08x (lr=%08x) mode=%04x", a0,
               cpu->r[14], g_gl.matrix_mode);
          for (int r = 0; r < 4; r++)
            LOGW(TAG, "  row%d: %.6g %.6g %.6g %.6g", r, mm[r * 4], mm[r * 4 + 1], mm[r * 4 + 2],
                 mm[r * 4 + 3]);
        }
        extern void pc_history_dump(void);
        pc_history_dump();
      }
    }
  }
  {
    /* ZI_SKIP_NAN_PROJ: keep the previous projection when the guest hands us a
     * non-finite one (its camera maths degenerates). */
    static int skipmode = -1;
    const float *m = fp(a0, 16);
    int bad = 0;
    for (int i = 0; i < 16; i++) {
      float v = m[i];
      if (!(v == v) || v > 1e30f || v < -1e30f) { bad = 1; break; }
    }
    if (skipmode < 0) skipmode = getenv("ZI_SKIP_NAN_PROJ") ? 1 : 0;
    if (skipmode && bad && g_gl.matrix_mode == GL_PROJECTION) {
      LOGW(TAG, "skipping non-finite projection (keeping the previous one)");
      return 0;
    }
    swgl_gl_load_matrixf(m);
  }
  return 0;
}

GLFN(i_glMultMatrixf) {
  (void)cpu;
  swgl_gl_mult_matrixf(fp(a0, 16));
  return 0;
}

GLFN(i_glPushMatrix) {
  (void)cpu; (void)a0; (void)a1; (void)a2; (void)a3;
  swgl_gl_push_matrix();
  return 0;
}

GLFN(i_glPopMatrix) {
  (void)cpu; (void)a0; (void)a1; (void)a2; (void)a3;
  swgl_gl_pop_matrix();
  return 0;
}

GLFN(i_glTranslatef) {
  (void)cpu;
  swgl_gl_translatef(fbits(a0), fbits(a1), fbits(a2));
  return 0;
}

GLFN(i_glTranslatex) {
  swgl_gl_translatef(fx(a0), fx(a1), fx(a2));
  return 0;
}

GLFN(i_glScalef) {
  (void)cpu;
  swgl_gl_scalef(fbits(a0), fbits(a1), fbits(a2));
  return 0;
}

GLFN(i_glScalex) {
  swgl_gl_scalef(fx(a0), fx(a1), fx(a2));
  return 0;
}

GLFN(i_glRotatef) {
  swgl_gl_rotatef(fbits(a0), fbits(a1), fbits(a2), fbits(a3));
  return 0;
}

GLFN(i_glRotatex) {
  swgl_gl_rotatef(fx(a0), fx(a1), fx(a2), fx(a3));
  return 0;
}

GLFN(i_glFrustumf) {
  swgl_gl_frustumf(fbits(a0), fbits(a1), fbits(a2), fbits(a3),
                   fbits(cpu_arg(cpu, 4)), fbits(cpu_arg(cpu, 5)));
  return 0;
}

GLFN(i_glFrustumx) {
  swgl_gl_frustumf(fx(a0), fx(a1), fx(a2), fx(a3), fx(cpu_arg(cpu, 4)),
                   fx(cpu_arg(cpu, 5)));
  return 0;
}

GLFN(i_glOrthof) {
  swgl_gl_orthof(fbits(a0), fbits(a1), fbits(a2), fbits(a3),
                 fbits(cpu_arg(cpu, 4)), fbits(cpu_arg(cpu, 5)));
  return 0;
}

GLFN(i_glOrthox) {
  swgl_gl_orthof(fx(a0), fx(a1), fx(a2), fx(a3), fx(cpu_arg(cpu, 4)),
                 fx(cpu_arg(cpu, 5)));
  return 0;
}

/* ------------------------------------------------------------------ lighting */
GLFN(i_glColor4f) {
  (void)cpu;
  swgl_gl_color4f(fbits(a0), fbits(a1), fbits(a2), fbits(a3));
  return 0;
}

GLFN(i_glColor4ub) {
  (void)cpu;
  swgl_gl_color4ub((GLubyte)a0, (GLubyte)a1, (GLubyte)a2, (GLubyte)a3);
  return 0;
}

GLFN(i_glColor4x) {
  swgl_gl_color4f(fx(a0), fx(a1), fx(a2), fx(a3));
  return 0;
}

GLFN(i_glNormal3f) {
  (void)cpu;
  swgl_gl_normal3f(fbits(a0), fbits(a1), fbits(a2));
  return 0;
}

GLFN(i_glLightf) {
  (void)cpu;
  swgl_gl_lightf((GLenum)a0, (GLenum)a1, fbits(a2));
  return 0;
}

GLFN(i_glLightfv) {
  (void)cpu;
  swgl_gl_lightfv((GLenum)a0, (GLenum)a1, fp(a2, 4));
  return 0;
}

GLFN(i_glLightModelf) {
  (void)cpu;
  if (a0 == GL_LIGHT_MODEL_TWO_SIDE) {
    float v = fbits(a1);
    swgl_gl_light_modelfv((GLenum)a0, &v);
  } else if (a0 == GL_LIGHT_MODEL_AMBIENT) {
    float v[4] = {fbits(a1), fbits(a1), fbits(a1), 1.0f};
    swgl_gl_light_modelfv((GLenum)a0, v);
  } else {
    swgl_set_error(GL_INVALID_ENUM);
  }
  return 0;
}

GLFN(i_glLightModelfv) {
  (void)cpu;
  swgl_gl_light_modelfv((GLenum)a0, fp(a1, 4));
  return 0;
}

GLFN(i_glMaterialf) {
  (void)cpu;
  swgl_gl_materialf((GLenum)a0, (GLenum)a1, fbits(a2));
  return 0;
}

GLFN(i_glMaterialfv) {
  (void)cpu;
  swgl_gl_materialfv((GLenum)a0, (GLenum)a1, fp(a2, 4));
  return 0;
}

GLFN(i_glFogf) {
  (void)cpu; (void)a2; (void)a3;
  if (a0 == GL_FOG_MODE) {
    swgl_gl_fogf((GLenum)a0, (float)(GLenum)fbits(a1));
  } else {
    swgl_gl_fogf((GLenum)a0, fbits(a1));
  }
  return 0;
}

GLFN(i_glFogfv) {
  (void)cpu;
  swgl_gl_fogfv((GLenum)a0, fp(a1, 4));
  return 0;
}

/* ------------------------------------------------------------- vertex arrays */
GLFN(i_glVertexPointer) {
  (void)cpu;
  swgl_gl_vertex_pointer((GLint)a0, (GLenum)a1, (GLsizei)a2, (gaddr)a3);
  return 0;
}

GLFN(i_glNormalPointer) {
  (void)cpu;
  swgl_gl_normal_pointer((GLenum)a0, (GLsizei)a1, (gaddr)a2);
  return 0;
}

GLFN(i_glColorPointer) {
  (void)cpu;
  swgl_gl_color_pointer((GLint)a0, (GLenum)a1, (GLsizei)a2, (gaddr)a3);
  return 0;
}

GLFN(i_glTexCoordPointer) {
  (void)cpu;
  swgl_gl_texcoord_pointer((GLint)a0, (GLenum)a1, (GLsizei)a2, (gaddr)a3);
  return 0;
}

GLFN(i_glDrawArrays) {
  (void)cpu;
  swgl_draw_arrays((GLenum)a0, (GLint)a1, (GLsizei)a2);
  return 0;
}

GLFN(i_glDrawElements) {
  {
    /* Diagnostic: is texturing actually on when the guest draws? */
    static int mode = -1, n;
    if (mode < 0) mode = getenv("ZI_TRACE_DRAW") ? 1 : 0;
    if (mode && n++ < 8)
      LOGI(TAG, "draw mode=%04x count=%u tex2d=%d bound=%u", a0, a1,
           (int)g_gl.tex_enabled[0], (unsigned)g_gl.bound_tex[0]);
  }
  (void)cpu;
  swgl_draw_elements((GLenum)a0, (GLsizei)a1, (GLenum)a2, (gaddr)a3);
  return 0;
}

/* -------------------------------------------------------------------- VBOs */
GLFN(i_glGenBuffers) {
  (void)cpu;
  swgl_gl_gen_buffers((GLsizei)a0, (gaddr)a1);
  return 0;
}

GLFN(i_glDeleteBuffers) {
  (void)cpu;
  swgl_gl_delete_buffers((GLsizei)a0, (gaddr)a1);
  return 0;
}

GLFN(i_glBindBuffer) {
  (void)cpu;
  swgl_gl_bind_buffer((GLenum)a0, (GLuint)a1);
  return 0;
}

GLFN(i_glBufferData) {
  (void)cpu;
  swgl_gl_buffer_data((GLenum)a0, (size_t)a1, (gaddr)a2, (GLenum)a3);
  return 0;
}

GLFN(i_glBufferSubData) {
  (void)cpu;
  swgl_gl_buffer_subdata((GLenum)a0, (size_t)a1, (size_t)a2, (gaddr)a3);
  return 0;
}

/* ------------------------------------------------------------------- FBOs */
GLFN(i_glGenFramebuffersOES) {
  (void)cpu;
  swgl_gl_gen_framebuffers((GLsizei)a0, (gaddr)a1);
  return 0;
}

GLFN(i_glDeleteFramebuffersOES) {
  (void)cpu;
  swgl_gl_delete_framebuffers((GLsizei)a0, (gaddr)a1);
  return 0;
}

GLFN(i_glBindFramebufferOES) {
  {
    static int on = -1;
    if (on < 0) on = getenv("ZI_TRACE_FBO") ? 1 : 0;
    if (on) {
      extern unsigned g_swgl_present_count;
      LOGW("gl", "glBindFramebufferOES(0x%x, %u) at present %u", (unsigned)a0, (unsigned)a1,
           g_swgl_present_count);
    }
  }
  (void)cpu;
  swgl_gl_bind_framebuffer((GLenum)a0, (GLuint)a1);
  return 0;
}

GLFN(i_glFramebufferTexture2DOES) {
  (void)cpu;
  swgl_gl_framebuffer_texture_2d((GLenum)a0, (GLenum)a1, (GLenum)a2, (GLuint)a3,
                                 (GLint)cpu_arg(cpu, 4));
  return 0;
}

GLFN(i_glFramebufferRenderbufferOES) {
  (void)cpu;
  swgl_gl_framebuffer_renderbuffer((GLenum)a0, (GLenum)a1, (GLenum)a2, (GLuint)a3);
  return 0;
}

GLFN(i_glCheckFramebufferStatusOES) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  return (uint32_t)swgl_gl_check_framebuffer_status((GLenum)a0);
}

GLFN(i_glGetFramebufferAttachmentParameterivOES) {
  (void)cpu;
  swgl_gl_get_framebuffer_attachment_parameteriv((GLenum)a0, (GLenum)a1, (GLenum)a2,
                                                 (gaddr)a3);
  return 0;
}

GLFN(i_glGenRenderbuffersOES) {
  (void)cpu;
  swgl_gl_gen_renderbuffers((GLsizei)a0, (gaddr)a1);
  return 0;
}

GLFN(i_glDeleteRenderbuffersOES) {
  (void)cpu;
  swgl_gl_delete_renderbuffers((GLsizei)a0, (gaddr)a1);
  return 0;
}

GLFN(i_glBindRenderbufferOES) {
  (void)cpu;
  swgl_gl_bind_renderbuffer((GLenum)a0, (GLuint)a1);
  return 0;
}

GLFN(i_glRenderbufferStorageOES) {
  (void)cpu;
  swgl_gl_renderbuffer_storage((GLenum)a0, (GLenum)a1, (GLsizei)a2, (GLsizei)a3);
  return 0;
}

GLFN(i_glGetRenderbufferParameterivOES) {
  (void)cpu;
  swgl_gl_get_renderbuffer_parameteriv((GLenum)a0, (GLenum)a1, (gaddr)a2);
  return 0;
}

/* ------------------------------------------------------------------ queries */
GLFN(i_glGetError) {
  (void)cpu; (void)a0; (void)a1; (void)a2; (void)a3;
  return (uint32_t)swgl_gl_get_error();
}

GLFN(i_glGetString) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  return (uint32_t)swgl_gl_get_string((GLenum)a0);
}

GLFN(i_glGetBooleanv) {
  (void)cpu;
  swgl_gl_get_booleanv((GLenum)a0, (gaddr)a1);
  return 0;
}

GLFN(i_glGetFloatv) {
  (void)cpu;
  swgl_gl_get_floatv((GLenum)a0, (gaddr)a1);
}

GLFN(i_glGetIntegerv) {
  (void)cpu;
  swgl_gl_get_integerv((GLenum)a0, (gaddr)a1);
  { static int n; if (n++ < 12) { GuestMem *m = swgl_mem(); int32_t v[4] = {0,0,0,0}; if (gmem_valid(m, a1, 16)) memcpy(v, m->arena + a1, 16);
      LOGI(TAG, "glGetIntegerv(%04x) -> %d %d %d %d lr=%08x", a0, v[0], v[1], v[2], v[3], cpu->r[14]); } }
  return 0;
}

GLFN(i_glGetPointerv) {
  (void)cpu;
  swgl_gl_get_pointerv((GLenum)a0, (gaddr)a1);
  return 0;
}

GLFN(i_glIsEnabled) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  return (uint32_t)swgl_gl_is_enabled((GLenum)a0);
}

GLFN(i_glReadPixels) {
  swgl_gl_read_pixels((GLint)a0, (GLint)a1, (GLsizei)a2, (GLsizei)a3,
                      (GLenum)cpu_arg(cpu, 4), (GLenum)cpu_arg(cpu, 5),
                      (gaddr)cpu_arg(cpu, 6));
  return 0;
}

/* ------------------------------------------------------------------- table */
static const GlImport g_imports[] = {
    {"glActiveTexture", i_glActiveTexture},
    {"glAlphaFunc", i_glAlphaFunc},
    {"glBindBuffer", i_glBindBuffer},
    {"glBindFramebufferOES", i_glBindFramebufferOES},
    {"glBindRenderbufferOES", i_glBindRenderbufferOES},
    {"glBindTexture", i_glBindTexture},
    {"glBlendFunc", i_glBlendFunc},
    {"glBufferData", i_glBufferData},
    {"glBufferSubData", i_glBufferSubData},
    {"glCheckFramebufferStatusOES", i_glCheckFramebufferStatusOES},
    {"glClear", i_glClear},
    {"glClearColor", i_glClearColor},
    {"glClearDepthf", i_glClearDepthf},
    {"glClientActiveTexture", i_glClientActiveTexture},
    {"glClipPlanef", i_glClipPlanef},
    {"glColor4f", i_glColor4f},
    {"glColor4ub", i_glColor4ub},
    {"glColor4x", i_glColor4x},
    {"glColorMask", i_glColorMask},
    {"glColorPointer", i_glColorPointer},
    {"glCompressedTexImage2D", i_glCompressedTexImage2D},
    {"glCopyTexImage2D", i_glCopyTexImage2D},
    {"glCullFace", i_glCullFace},
    {"glDeleteBuffers", i_glDeleteBuffers},
    {"glDeleteFramebuffersOES", i_glDeleteFramebuffersOES},
    {"glDeleteRenderbuffersOES", i_glDeleteRenderbuffersOES},
    {"glDeleteTextures", i_glDeleteTextures},
    {"glDepthFunc", i_glDepthFunc},
    {"glDepthMask", i_glDepthMask},
    {"glDepthRangef", i_glDepthRangef},
    {"glDisable", i_glDisable},
    {"glDisableClientState", i_glDisableClientState},
    {"glDrawArrays", i_glDrawArrays},
    {"glDrawElements", i_glDrawElements},
    {"glEnable", i_glEnable},
    {"glEnableClientState", i_glEnableClientState},
    {"glFogf", i_glFogf},
    {"glFogfv", i_glFogfv},
    {"glFramebufferRenderbufferOES", i_glFramebufferRenderbufferOES},
    {"glFramebufferTexture2DOES", i_glFramebufferTexture2DOES},
    {"glFrontFace", i_glFrontFace},
    {"glFrustumf", i_glFrustumf},
    {"glGenBuffers", i_glGenBuffers},
    {"glGenFramebuffersOES", i_glGenFramebuffersOES},
    {"glGenRenderbuffersOES", i_glGenRenderbuffersOES},
    {"glGenTextures", i_glGenTextures},
    {"glGetBooleanv", i_glGetBooleanv},
    {"glGetError", i_glGetError},
    {"glGetFloatv", i_glGetFloatv},
    {"glGetFramebufferAttachmentParameterivOES", i_glGetFramebufferAttachmentParameterivOES},
    {"glGetIntegerv", i_glGetIntegerv},
    {"glGetPointerv", i_glGetPointerv},
    {"glGetRenderbufferParameterivOES", i_glGetRenderbufferParameterivOES},
    {"glGetString", i_glGetString},
    {"glHint", i_glHint},
    {"glIsEnabled", i_glIsEnabled},
    {"glLightModelfv", i_glLightModelfv},
    {"glLightf", i_glLightf},
    {"glLightfv", i_glLightfv},
    {"glLineWidth", i_glLineWidth},
    {"glLoadIdentity", i_glLoadIdentity},
    {"glLoadMatrixf", i_glLoadMatrixf},
    {"glMaterialf", i_glMaterialf},
    {"glMaterialfv", i_glMaterialfv},
    {"glMatrixMode", i_glMatrixMode},
    {"glMultMatrixf", i_glMultMatrixf},
    {"glNormal3f", i_glNormal3f},
    {"glNormalPointer", i_glNormalPointer},
    {"glOrthof", i_glOrthof},
    {"glOrthox", i_glOrthox},
    {"glPixelStorei", i_glPixelStorei},
    {"glPointParameterf", i_glPointParameterf},
    {"glPointSize", i_glPointSize},
    {"glPolygonOffset", i_glPolygonOffset},
    {"glPopMatrix", i_glPopMatrix},
    {"glPushMatrix", i_glPushMatrix},
    {"glReadPixels", i_glReadPixels},
    {"glRenderbufferStorageOES", i_glRenderbufferStorageOES},
    {"glRotatef", i_glRotatef},
    {"glRotatex", i_glRotatex},
    {"glScalef", i_glScalef},
    {"glScalex", i_glScalex},
    {"glScissor", i_glScissor},
    {"glShadeModel", i_glShadeModel},
    {"glStencilFunc", i_glStencilFunc},
    {"glStencilMask", i_glStencilMask},
    {"glStencilOp", i_glStencilOp},
    {"glTexCoordPointer", i_glTexCoordPointer},
    {"glTexEnvf", i_glTexEnvf},
    {"glTexEnvfv", i_glTexEnvfv},
    {"glTexEnvi", i_glTexEnvi},
    {"glTexEnvx", i_glTexEnvx},
    {"glTexImage2D", i_glTexImage2D},
    {"glTexParameterf", i_glTexParameterf},
    {"glTexParameteri", i_glTexParameteri},
    {"glTexSubImage2D", i_glTexSubImage2D},
    {"glTranslatef", i_glTranslatef},
    {"glTranslatex", i_glTranslatex},
    {"glVertexPointer", i_glVertexPointer},
    {"glViewport", i_glViewport},
    /* Additional entry points beyond the game's import list. */
    {"glClearStencil", i_glClearStencil},
    {"glFrustumx", i_glFrustumx},
    {"glLightModelf", i_glLightModelf},
    {"glTexParameterx", i_glTexParameterx},
};

const GlImport *swgl_imports(void) { return g_imports; }

int swgl_import_count(void) { return (int)(sizeof(g_imports) / sizeof(g_imports[0])); }
