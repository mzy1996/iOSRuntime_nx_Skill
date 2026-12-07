/**
 * @file uikit.c
 * @brief UIKit, QuartzCore (EAGL) and the application run loop.
 *
 * UIApplicationMain is the entry point of the application after main(): it
 * creates the UIApplication singleton, loads the main window nib (emulated in
 * code: the nib only contains a UIWindow, an EAGLView and the app delegate
 * object with their outlet connections), sends
 * -applicationDidFinishLaunching: and then runs the run loop, which fires
 * NSTimers (the game's frame timer) and pumps input.
 *
 * UIView state is kept in a side table because the application subclasses
 * UIView with instanceStart = 0x24; writing past that would overwrite EAGLView's
 * own ivars.
 */
#include "iosrt/host.h"
#include "iosrt/runtime.h"
#include "iosrt/log.h"
#include "iosrt/platform.h"
#include "iosrt/gles.h"

/* Defined in swgl_present.c; uikit.c only needs the drawable allocation. */
extern void swgl_gl_renderbuffer_storage(GLenum target, GLenum internalformat, GLsizei width,
                                         GLsizei height);

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "uikit"
static gaddr g_sel_menu;

extern GuestMem *g_guest_mem;
extern Cpu *g_cpu;

static gaddr g_cls_uiapplication, g_cls_uiwindow, g_cls_uiview, g_cls_uiviewcontroller;
static gaddr g_cls_uiscreen, g_cls_uidevice, g_cls_uicolor, g_cls_uifont, g_cls_uiimage;
static gaddr g_cls_uilabel, g_cls_uibutton, g_cls_uiimageview, g_cls_uiactivityindicator;
static gaddr g_cls_uialertview, g_cls_uiaccelerometer, g_cls_nscoder, g_cls_eaglcontext;
static gaddr g_cls_eagllayer;

static gaddr g_app, g_window, g_glview, g_delegate, g_screen;

typedef struct ViewExtra {
  gaddr obj;
  gaddr superview;
  gaddr subviews; /* HostArray* */
  uint32_t background;
  float alpha;
  uint8_t hidden, user_interaction, multiple_touch, opaque, clips;
  uint32_t autoresize;
  uint32_t tag;
  float cx, cy; /* center override */
} ViewExtra;

#define MAX_VIEWS 1024
static ViewExtra g_views[MAX_VIEWS];
static int g_nviews;

typedef struct ControllerExtra {
  gaddr obj;
  gaddr view;
  gaddr title;
  bool loaded;    /* viewDidLoad already delivered */
  bool appeared;  /* viewWillAppear/viewDidAppear already delivered */
} ControllerExtra;
#define MAX_CONTROLLERS 128
static ControllerExtra g_controllers[MAX_CONTROLLERS];
static int g_ncontrollers;

static ViewExtra *view_extra(gaddr obj, bool create) {
  for (int i = 0; i < g_nviews; i++)
    if (g_views[i].obj == obj) return &g_views[i];
  if (!create || g_nviews >= MAX_VIEWS) return NULL;
  ViewExtra *v = &g_views[g_nviews++];
  memset(v, 0, sizeof(*v));
  v->obj = obj;
  v->alpha = 1.0f;
  v->user_interaction = 1;
  v->autoresize = 2; /* flexible width */
  return v;
}

static ControllerExtra *controller_extra(gaddr obj, bool create) {
  for (int i = 0; i < g_ncontrollers; i++)
    if (g_controllers[i].obj == obj) return &g_controllers[i];
  if (!create || g_ncontrollers >= MAX_CONTROLLERS) return NULL;
  ControllerExtra *c = &g_controllers[g_ncontrollers++];
  memset(c, 0, sizeof(*c));
  c->obj = obj;
  return c;
}

#define VIEW(obj) ((HostView *)g2h(g_guest_mem, (gaddr)(obj)))
#define STR(obj) ((HostString *)g2h(g_guest_mem, (gaddr)(obj)))

static HostRect screen_rect(void) {
  HostRect r;
  r.x = 0;
  r.y = 0;
  r.w = (float)(swgl_width() ? swgl_width() : 1024);
  r.h = (float)(swgl_height() ? swgl_height() : 768);
  return r;
}

static uint32_t rect_bits(float v) {
  uint32_t b;
  memcpy(&b, &v, 4);
  return b;
}

/* Guests pass CGRect by value: in registers r2..r3 + stack for 4 floats. */
static HostRect arg_rect(Cpu *cpu, int first) {
  /* CGRect is {x, y, w, h}: the first two words go in registers, the size on
   * the stack.  (Getting this order wrong shifts every frame the guest sets.) */
  uint32_t w0 = cpu_arg(cpu, first), w1 = cpu_arg(cpu, first + 1);
  uint32_t w2 = cpu_arg(cpu, first + 2), w3 = cpu_arg(cpu, first + 3);
  HostRect r;
  memcpy(&r.x, &w0, 4);
  memcpy(&r.y, &w1, 4);
  memcpy(&r.w, &w2, 4);
  memcpy(&r.h, &w3, 4);
  return r;
}

/* CGRect returns go through objc_msgSend_stret: write to the hidden buffer
 * when the caller used that convention, otherwise fill r0..r3. */
extern bool g_objc_stret_call;
static uint32_t return_rect(Cpu *c, HostRect r) {
  {
    static int trace = -1;
    if (trace < 0) trace = getenv("ZI_TRACE_GL") ? 1 : 0;
    if (trace) LOGI("uikit", "return_rect(%g,%g,%g,%g) stret=%d", r.x, r.y, r.w, r.h,
                    g_objc_stret_call ? 1 : 0);
  }
  if (g_objc_stret_call) {
    gaddr buf = c->r[0];
    if (buf && gmem_valid(g_guest_mem, buf, 16)) {
      memcpy(g2h(g_guest_mem, buf), &r, 16);
    }
    c->r[0] = buf;
    return buf;
  }
  c->r[0] = rect_bits(r.x);
  c->r[1] = rect_bits(r.y);
  c->r[2] = rect_bits(r.w);
  c->r[3] = rect_bits(r.h);
  return rect_bits(r.x);
}

static HostPoint arg_point(Cpu *cpu, int first) {
  HostPoint p;
  uint32_t a = cpu_arg(cpu, first), b = cpu_arg(cpu, first + 1);
  memcpy(&p.x, &a, 4);
  memcpy(&p.y, &b, 4);
  return p;
}

static uint32_t noop(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 0;
}
static uint32_t ret_self(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self;
}
static uint32_t ret_true(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 1;
}
static uint32_t ret_zero(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* UIView                                                                     */
/* ------------------------------------------------------------------------- */

static uint32_t view_alloc(Cpu *c, uint32_t cls, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)s; (void)a2; (void)a3;
  uint32_t obj = objc_new_object(cls, 0);
  if (obj) {
    ViewExtra *e = view_extra(obj, true);
    if (e) {
      HostRect r = screen_rect();
      ((HostView *)g2h(g_guest_mem, obj))->frame = r;
    }
  }
  (void)c;
  return obj;
}
static uint32_t view_init_frame(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)s; (void)a2; (void)a3;
  HostRect r = arg_rect(c, 2);
  VIEW(self)->frame = r;
  ViewExtra *e = view_extra(self, true);
  if (e) {
    e->cx = r.x + r.w * 0.5f;
    e->cy = r.y + r.h * 0.5f;
  }
  return self;
}
static uint32_t view_init_coder(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  ViewExtra *e = view_extra(self, true);
  if (e) {
    HostRect r = screen_rect();
    VIEW(self)->frame = r;
    e->cx = r.w * 0.5f;
    e->cy = r.h * 0.5f;
  }
  return self;
}
static uint32_t view_frame(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)s; (void)a2; (void)a3;
  return return_rect(c, VIEW(self)->frame);
}
static uint32_t view_set_frame(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)s; (void)a2; (void)a3;
  HostRect r = arg_rect(c, 2);
  VIEW(self)->frame = r;
  return 0;
}
static uint32_t view_bounds(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  HostRect r = VIEW(self)->frame;
  r.x = 0;
  r.y = 0;
  (void)s; (void)a2; (void)a3;
  return return_rect(c, r);
}
static uint32_t view_set_bounds(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  HostRect r = arg_rect(c, 2);
  {
    static int trace = -1;
    if (trace < 0) trace = getenv("ZI_TRACE_GL") ? 1 : 0;
    if (trace) LOGI("uikit", "setBounds(%g,%g,%g,%g)", r.x, r.y, r.w, r.h);
  }
  VIEW(self)->frame = r;
  return 0;
}
static uint32_t view_center(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  ViewExtra *e = view_extra(self, false);
  HostView *v = VIEW(self);
  float cx = e ? e->cx : v->frame.x + v->frame.w * 0.5f;
  float cy = e ? e->cy : v->frame.y + v->frame.h * 0.5f;
  c->r[0] = rect_bits(cx);
  c->r[1] = rect_bits(cy);
  (void)s; (void)a2; (void)a3;
  return rect_bits(cx);
}
static uint32_t view_set_center(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  HostPoint p = arg_point(c, 2);
  ViewExtra *e = view_extra(self, true);
  if (e) {
    e->cx = p.x;
    e->cy = p.y;
  }
  (void)s; (void)a3;
  return 0;
}
static uint32_t view_add_subview(Cpu *c, uint32_t self, uint32_t s, uint32_t child, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (!self || !child) return 0;
  ViewExtra *ce = view_extra(child, true);
  if (ce->superview) return 0;
  ce->superview = self;
  ViewExtra *pe = view_extra(self, true);
  if (!pe->subviews) {
    HostArray *a = host_array_new(objc_class_named("NSArray"), 4, true);
    pe->subviews = a ? h2g(g_guest_mem, a) : 0;
  }
  if (pe->subviews) host_array_add(pe->subviews, child);
  return 0;
}
static uint32_t view_remove_from_super(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  ViewExtra *e = view_extra(self, false);
  if (e) e->superview = 0;
  return 0;
}
static uint32_t view_superview(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  ViewExtra *e = view_extra(self, false);
  return e ? e->superview : 0;
}
static uint32_t view_subviews(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  ViewExtra *e = view_extra(self, true);
  if (!e->subviews) {
    HostArray *a = host_array_new(objc_class_named("NSArray"), 4, true);
    e->subviews = a ? h2g(g_guest_mem, a) : 0;
  }
  return e->subviews;
}
static uint32_t view_set_bg(Cpu *c, uint32_t self, uint32_t s, uint32_t color, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  ViewExtra *e = view_extra(self, true);
  if (e && color) {
    gaddr isa = *(uint32_t *)g2h(g_guest_mem, color);
    if (isa == g_cls_uicolor) {
      HostColor *col = (HostColor *)g2h(g_guest_mem, color);
      uint32_t r = (uint32_t)(col->r * 255.0f), g = (uint32_t)(col->g * 255.0f);
      uint32_t b = (uint32_t)(col->b * 255.0f), a = (uint32_t)(col->a * 255.0f);
      e->background = (a << 24) | (b << 16) | (g << 8) | r;
    }
  }
  return 0;
}
static uint32_t view_bg(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 0;
}
static uint32_t view_set_alpha(Cpu *c, uint32_t self, uint32_t s, uint32_t bits, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  ViewExtra *e = view_extra(self, true);
  if (e) memcpy(&e->alpha, &bits, 4);
  return 0;
}
static uint32_t view_alpha(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  ViewExtra *e = view_extra(self, false);
  float a = e ? e->alpha : 1.0f;
  (void)c; (void)s; (void)a2; (void)a3;
  return rect_bits(a);
}
static uint32_t view_set_hidden(Cpu *c, uint32_t self, uint32_t s, uint32_t v, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  ViewExtra *e = view_extra(self, true);
  if (e) e->hidden = v ? 1 : 0;
  return 0;
}
static uint32_t view_hidden(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  ViewExtra *e = view_extra(self, false);
  (void)c; (void)s; (void)a2; (void)a3;
  return e ? e->hidden : 0;
}
static uint32_t view_set_flag(Cpu *c, uint32_t self, uint32_t s, uint32_t v, uint32_t a3) {
  (void)c; (void)s; (void)v; (void)a3;
  (void)self;
  return 0;
}
/* Shared CALayer stand-in.  Exposed so the ObjC dispatch can answer `layer`
 * for guest UIView subclasses that do not implement it themselves (the iPhone
 * build's EAGLView asks for one and would otherwise get nil). */
gaddr uikit_shared_layer(void) {
  static gaddr s_layer;
  if (!s_layer) s_layer = objc_new_object(g_cls_eagllayer, 0);
  return s_layer;
}

static uint32_t view_layer(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  (void)self;
  return uikit_shared_layer();
}
static uint32_t view_set_tag(Cpu *c, uint32_t self, uint32_t s, uint32_t v, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  ViewExtra *e = view_extra(self, true);
  if (e) e->tag = v;
  return 0;
}
static uint32_t view_tag(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  ViewExtra *e = view_extra(self, false);
  (void)c; (void)s; (void)a2; (void)a3;
  return e ? e->tag : 0;
}
static uint32_t view_layout_subviews(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 0;
}

static const ObjcMethod m_uiview[] = {
    {"alloc", view_alloc},
    {"init", ret_self},
    {"initWithFrame:", view_init_frame},
    {"initWithCoder:", view_init_coder},
    {"frame", view_frame},
    {"setFrame:", view_set_frame},
    {"bounds", view_bounds},
    {"setBounds:", view_set_bounds},
    {"center", view_center},
    {"setCenter:", view_set_center},
    {"addSubview:", view_add_subview},
    {"removeFromSuperview", view_remove_from_super},
    {"superview", view_superview},
    {"subviews", view_subviews},
    {"setBackgroundColor:", view_set_bg},
    {"backgroundColor", view_bg},
    {"setAlpha:", view_set_alpha},
    {"alpha", view_alpha},
    {"setHidden:", view_set_hidden},
    {"isHidden", view_hidden},
    {"hidden", view_hidden},
    {"setUserInteractionEnabled:", view_set_flag},
    {"setMultipleTouchEnabled:", view_set_flag},
    {"setOpaque:", view_set_flag},
    {"setClearsContextBeforeDrawing:", view_set_flag},
    {"setAutoresizesSubviews:", view_set_flag},
    {"setAutoresizingMask:", view_set_flag},
    {"setContentMode:", view_set_flag},
    {"setClipsToBounds:", view_set_flag},
    {"setNeedsDisplay", noop},
    {"setNeedsLayout", noop},
    {"layoutSubviews", view_layout_subviews},
    {"layoutIfNeeded", noop},
    {"drawRect:", noop},
    {"layer", view_layer},
    {"setTag:", view_set_tag},
    {"tag", view_tag},
    {"bringSubviewToFront:", noop},
    {"sendSubviewToBack:", noop},
    {"setTransform:", noop},
    {"sizeToFit", noop},
    {"description", ret_self},
};

/* ------------------------------------------------------------------------- */
/* UIWindow                                                                   */
/* ------------------------------------------------------------------------- */

static uint32_t window_init_frame(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  view_init_frame(c, self, s, a2, a3);
  return self;
}
static uint32_t window_make_key(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  ((HostWindow *)g2h(g_guest_mem, self))->key = true;
  ((HostWindow *)g2h(g_guest_mem, self))->visible = true;
  g_window = self;
  return 0;
}
static uint32_t window_is_key(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self == g_window ? 1 : 0;
}
static const ObjcMethod m_uiwindow[] = {
    {"initWithFrame:", window_init_frame},
    {"initWithCoder:", view_init_coder},
    {"makeKeyAndVisible", window_make_key},
    {"makeKeyWindow", window_make_key},
    {"isKeyWindow", window_is_key},
};
static const ObjcMethod m_uiwindow_class[] = {{"alloc", view_alloc}, {"new", view_alloc}};

/* ------------------------------------------------------------------------- */
/* UIApplication                                                              */
/* ------------------------------------------------------------------------- */

static uint32_t app_shared(Cpu *c, uint32_t cls, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)s; (void)a2; (void)a3;
  if (!g_app) g_app = objc_new_object(g_cls_uiapplication, 0);
  return g_app;
}
static uint32_t app_delegate(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return g_delegate;
}
static uint32_t app_set_delegate(Cpu *c, uint32_t self, uint32_t s, uint32_t value, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a3;
  g_delegate = value;
  objc_retain(value);
  return 0;
}
static uint32_t app_key_window(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return g_window;
}
static uint32_t app_set_statusbar(Cpu *c, uint32_t self, uint32_t s, uint32_t hidden, uint32_t anim) {
  (void)c; (void)self; (void)s; (void)anim;
  ((HostApplication *)g2h(g_guest_mem, self ? self : g_app))->status_bar_hidden = hidden ? true : false;
  return 0;
}

/* The app's current interface orientation.  Info.plist allows only
 * UIInterfaceOrientationLandscapeLeft (3) and LandscapeRight (4), and the
 * initial orientation is landscape-left.  Returning 0 (unknown) made the
 * splash-screen maths rotate the title art by 90 degrees. */
static uint32_t g_interface_orientation = 3;

static uint32_t app_get_orientation(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return g_interface_orientation;
}
static uint32_t app_set_orientation(Cpu *c, uint32_t self, uint32_t s, uint32_t orientation,
                                    uint32_t anim) {
  (void)c; (void)self; (void)s; (void)anim;
  {
    static int trace = -1;
    if (trace < 0) trace = getenv("ZI_TRACE_GL") ? 1 : 0;
    if (trace) LOGI("uikit", "setStatusBarOrientation(%u)", orientation);
  }
  /* Info.plist allows only the two landscape orientations; UIKit coerces a
   * portrait request to landscape instead of honouring it. */
  if (orientation == 3 || orientation == 4) g_interface_orientation = orientation;
  return 0;
}
static const ObjcMethod m_uiapplication[] = {
    {"delegate", app_delegate},
    {"setDelegate:", app_set_delegate},
    {"keyWindow", app_key_window},
    {"window", app_key_window},
    {"setStatusBarHidden:animated:", app_set_statusbar},
    {"setStatusBarHidden:", app_set_statusbar},
    {"setStatusBarOrientation:animated:", app_set_orientation},
    {"setStatusBarOrientation:", app_set_orientation},
    {"statusBarOrientation", app_get_orientation},
    {"setStatusBarStyle:animated:", noop},
    {"openURL:", ret_true},
    {"canOpenURL:", ret_true},
    {"setIdleTimerDisabled:", noop},
    {"beginIgnoringInteractionEvents", noop},
    {"endIgnoringInteractionEvents", noop},
    {"applicationFrame", view_frame},
};
static const ObjcMethod m_uiapplication_class[] = {
    {"sharedApplication", app_shared},
};

/* ------------------------------------------------------------------------- */
/* UIViewController                                                           */
/* ------------------------------------------------------------------------- */

static uint32_t vc_alloc(Cpu *c, uint32_t cls, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return objc_new_object(cls, 0);
}
static uint32_t vc_init(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  controller_extra(self, true);
  return self;
}
static uint32_t vc_init_nib(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  controller_extra(self, true);
  return self;
}
static uint32_t vc_view(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)s; (void)a2; (void)a3;
  ControllerExtra *e = controller_extra(self, true);
  if (!e->view) {
    gaddr v = objc_new_object(g_cls_uiview, 0);
    VIEW(v)->frame = screen_rect();
    e->view = v;
  }
  /* Loading a view controller's view runs its lifecycle callbacks. Games that
   * start their cutscene/movie playback in -viewDidLoad never advance without
   * this, so dispatch to the guest's overrides. */
  if (!e->loaded) {
    e->loaded = true;
    gaddr sel = objc_selector("viewDidLoad");
    if (sel && objc_responds(self, sel)) objc_call(c, self, sel, 0, NULL);
  }
  if (!e->appeared) {
    e->appeared = true;
    uint32_t args[1] = {3u}; /* landscape right */
    gaddr sel = objc_selector("viewWillAppear:");
    if (sel && objc_responds(self, sel)) objc_call(c, self, sel, 1, args);
    sel = objc_selector("viewDidAppear:");
    if (sel && objc_responds(self, sel)) objc_call(c, self, sel, 1, args);
  }
  return e->view;
}
static uint32_t vc_set_view(Cpu *c, uint32_t self, uint32_t s, uint32_t view, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  ControllerExtra *e = controller_extra(self, true);
  e->view = view;
  return 0;
}
static uint32_t vc_should_rotate(Cpu *c, uint32_t self, uint32_t s, uint32_t orientation, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a3;
  return (orientation == 3 || orientation == 4) ? 1 : 0; /* landscape only */
}
/* Dismissing the cutscene view is what lets the game continue; also deliver the
 * playback-finished notification in case the movie was skipped. */
static uint32_t vc_dismiss_movie(Cpu *c, uint32_t self, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)sel; (void)a2; (void)a3;
  return 0;
}

static const ObjcMethod m_uiviewcontroller[] = {
    {"init", vc_init},
    {"initWithNibName:bundle:", vc_init_nib},
    {"view", vc_view},
    {"setView:", vc_set_view},
    {"viewDidLoad", noop},
    {"viewDidUnload", noop},
    {"viewWillAppear:", noop},
    {"viewDidAppear:", noop},
    {"viewWillDisappear:", noop},
    {"viewDidDisappear:", noop},
    {"didReceiveMemoryWarning", noop},
    {"shouldAutorotateToInterfaceOrientation:", vc_should_rotate},
    {"presentModalViewController:animated:", noop},
    {"dismissModalViewControllerAnimated:", noop},
    /* The cutscene flow is: present the movie view controller, then dismiss it
     * when playback finishes.  Without these two the movie view is never torn
     * down and the game sits on an empty (black) view afterwards. */
    {"presentMoviePlayerViewControllerAnimated:", noop},
    {"dismissMoviePlayerViewControllerAnimated", vc_dismiss_movie},
    {"setWantsFullScreenLayout:", noop},
    {"setTitle:", noop},
    {"title", ret_zero},
    {"navigationController", ret_zero},
    {"tabBarController", ret_zero},
    {"interfaceOrientation", app_get_orientation},
    {"setHidesBottomBarWhenPushed:", noop},
};
static const ObjcMethod m_uiviewcontroller_class[] = {{"alloc", vc_alloc}};

/* ------------------------------------------------------------------------- */
/* UIScreen / UIDevice                                                        */
/* ------------------------------------------------------------------------- */

static uint32_t screen_main(Cpu *c, uint32_t cls, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)s; (void)a2; (void)a3;
  if (!g_screen) g_screen = objc_new_object(g_cls_uiscreen, 0);
  return g_screen;
}
static uint32_t screen_bounds(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)self; (void)s; (void)a2; (void)a3;
  return return_rect(c, screen_rect());
}
static uint32_t screen_scale(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return rect_bits(1.0f);
}
static const ObjcMethod m_uiscreen[] = {
    {"bounds", screen_bounds}, {"applicationFrame", screen_bounds}, {"scale", screen_scale},
};
static const ObjcMethod m_uiscreen_class[] = {{"mainScreen", screen_main}};

static gaddr g_device;
static uint32_t device_current(Cpu *c, uint32_t cls, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)s; (void)a2; (void)a3;
  if (!g_device) g_device = objc_new_object(g_cls_uidevice, 0);
  return g_device;
}
static uint32_t device_string(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)a2; (void)a3;
  const char *sel = objc_selector_name(s);
  if (strcmp(sel, "systemVersion") == 0) return host_nsstring("3.2");
  if (strcmp(sel, "model") == 0) return host_nsstring("iPad");
  if (strcmp(sel, "name") == 0) return host_nsstring("iPad");
  if (strcmp(sel, "uniqueIdentifier") == 0) return host_nsstring("00000000-0000-0000-0000-000000000000");
  if (strcmp(sel, "localizedModel") == 0) return host_nsstring("iPad");
  return host_nsstring("");
}
static uint32_t device_int(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)a2; (void)a3;
  const char *sel = objc_selector_name(s);
  /* UIUserInterfaceIdiomPad */
  if (strcmp(sel, "userInterfaceIdiom") == 0) return 1;
  /* UIDeviceOrientation shares 3/4 with the landscape interface orientations. */
  if (strcmp(sel, "orientation") == 0) return g_interface_orientation;
  return 0;
}
static const ObjcMethod m_uidevice[] = {
    {"systemVersion", device_string}, {"model", device_string}, {"name", device_string},
    {"uniqueIdentifier", device_string}, {"localizedModel", device_string},
    {"userInterfaceIdiom", device_int}, {"orientation", device_int},
    {"beginGeneratingDeviceOrientationNotifications", noop},
    {"endGeneratingDeviceOrientationNotifications", noop},
    {"setBatteryMonitoringEnabled:", noop}, {"batteryLevel", device_int},
    {"batteryState", device_int}, {"setProximityMonitoringEnabled:", noop},
    {"playInputClick", noop},
};
static const ObjcMethod m_uidevice_class[] = {{"currentDevice", device_current}};

/* ------------------------------------------------------------------------- */
/* UIColor / UIFont / UIImage                                                 */
/* ------------------------------------------------------------------------- */

static uint32_t color_make(Cpu *c, uint32_t cls, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s;
  gaddr obj = objc_new_object(g_cls_uicolor, sizeof(HostColor) - sizeof(HostObj));
  if (!obj) return 0;
  HostColor *col = (HostColor *)g2h(g_guest_mem, obj);
  const char *sel = objc_selector_name(s);
  if (strstr(sel, "White")) {
    float w;
    memcpy(&w, &a2, 4);
    float a;
    memcpy(&a, &a3, 4);
    col->r = col->g = col->b = w;
    col->a = a;
  } else if (strcmp(sel, "colorWithRed:green:blue:alpha:") == 0) {
    memcpy(&col->r, &a2, 4);
    memcpy(&col->g, &a3, 4);
    col->b = 0;
    col->a = 1;
  } else {
    col->r = col->g = col->b = 0;
    col->a = 1;
  }
  return obj;
}
static uint32_t color_black(Cpu *c, uint32_t cls, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)s; (void)a2; (void)a3;
  gaddr obj = objc_new_object(g_cls_uicolor, sizeof(HostColor) - sizeof(HostObj));
  HostColor *col = (HostColor *)g2h(g_guest_mem, obj);
  col->r = col->g = col->b = 0;
  col->a = 1;
  return obj;
}
static uint32_t color_white(Cpu *c, uint32_t cls, uint32_t s, uint32_t a2, uint32_t a3) {
  gaddr obj = color_black(c, cls, s, a2, a3);
  HostColor *col = (HostColor *)g2h(g_guest_mem, obj);
  col->r = col->g = col->b = 1;
  return obj;
}
static uint32_t color_clear(Cpu *c, uint32_t cls, uint32_t s, uint32_t a2, uint32_t a3) {
  gaddr obj = color_black(c, cls, s, a2, a3);
  ((HostColor *)g2h(g_guest_mem, obj))->a = 0;
  return obj;
}
static const ObjcMethod m_uicolor_class[] = {
    {"colorWithRed:green:blue:alpha:", color_make},
    {"colorWithWhite:alpha:", color_make},
    {"blackColor", color_black},
    {"whiteColor", color_white},
    {"clearColor", color_clear},
    {"redColor", color_black},
    {"greenColor", color_black},
    {"blueColor", color_black},
    {"grayColor", color_black},
    {"yellowColor", color_black},
};

static uint32_t font_make(Cpu *c, uint32_t cls, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)s;
  gaddr obj = objc_new_object(g_cls_uifont, sizeof(HostFont) - sizeof(HostObj));
  if (!obj) return 0;
  HostFont *f = (HostFont *)g2h(g_guest_mem, obj);
  memcpy(&f->size, &a2, 4);
  if (f->size <= 0 || f->size > 200) f->size = 12;
  f->bold = strstr(objc_selector_name(s), "bold") != NULL;
  return obj;
}
static uint32_t font_size(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return rect_bits(((HostFont *)g2h(g_guest_mem, self))->size);
}
static uint32_t font_metric(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)s; (void)a2; (void)a3;
  HostFont *f = (HostFont *)g2h(g_guest_mem, self);
  const char *sel = objc_selector_name(s);
  float v = f->size;
  if (strcmp(sel, "ascender") == 0) v = f->size * 0.8f;
  else if (strcmp(sel, "descender") == 0) v = -f->size * 0.2f;
  else if (strcmp(sel, "lineHeight") == 0) v = f->size * 1.2f;
  (void)c;
  return rect_bits(v);
}
static const ObjcMethod m_uifont[] = {
    {"pointSize", font_size}, {"size", font_size}, {"ascender", font_metric},
    {"descender", font_metric}, {"lineHeight", font_metric}, {"leading", font_metric},
};
static const ObjcMethod m_uifont_class[] = {
    {"systemFontOfSize:", font_make},
    {"boldSystemFontOfSize:", font_make},
    {"fontWithName:size:", font_make},
    {"familyNames", noop},
};

static uint32_t image_make(Cpu *c, uint32_t cls, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  gaddr obj = objc_new_object(g_cls_uiimage, sizeof(HostImage) - sizeof(HostObj));
  if (!obj) return 0;
  HostImage *img = (HostImage *)g2h(g_guest_mem, obj);
  img->width = 1;
  img->height = 1;
  img->pixels = gmem_calloc(g_guest_mem, 1, 4);
  if (a2 && strcmp(objc_selector_name(s), "imageNamed:") == 0) img->name = a2;
  return obj;
}
static uint32_t image_size(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)s; (void)a2; (void)a3;
  HostImage *img = (HostImage *)g2h(g_guest_mem, self);
  c->r[0] = rect_bits((float)img->width);
  c->r[1] = rect_bits((float)img->height);
  return rect_bits((float)img->width);
}
static uint32_t image_cgimage(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 0;
}
static const ObjcMethod m_uiimage[] = {
    {"size", image_size}, {"CGImage", image_cgimage}, {"drawAtPoint:", noop},
    {"drawInRect:", noop}, {"scale", font_size},
};
static const ObjcMethod m_uiimage_class[] = {
    {"imageNamed:", image_make},
    {"imageWithContentsOfFile:", image_make},
    {"imageWithData:", image_make},
};

/* ------------------------------------------------------------------------- */
/* UILabel / UIButton / UIImageView / UIActivityIndicatorView                 */
/* ------------------------------------------------------------------------- */

static uint32_t label_init(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  view_init_frame(c, self, s, a2, a3);
  return self;
}
static uint32_t label_set_text(Cpu *c, uint32_t self, uint32_t s, uint32_t text, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  {
    static int mode = -1;
    if (mode < 0) mode = getenv("ZI_TRACE_UI") ? 1 : 0;
    if (mode && text) {
      char buf[256];
      host_cstr(text, buf, sizeof buf);
      LOGI("ui", "label/button text: \"%s\"", buf);
    }
  }
  ViewExtra *e = view_extra(self, true);
  if (e) e->tag = text; /* reuse tag as text storage for labels */
  return 0;
}
static uint32_t label_text(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  ViewExtra *e = view_extra(self, false);
  (void)c; (void)s; (void)a2; (void)a3;
  return e ? e->tag : 0;
}
static const ObjcMethod m_uilabel[] = {
    {"initWithFrame:", label_init}, {"initWithCoder:", view_init_coder},
    {"setText:", label_set_text},   {"text", label_text},
    {"setFont:", noop},             {"setTextColor:", noop},
    {"setTextAlignment:", noop},    {"setBackgroundColor:", view_set_bg},
    {"setNumberOfLines:", noop},    {"setAdjustsFontSizeToFitWidth:", noop},
    {"setBaselineAdjustment:", noop}, {"setShadowColor:", noop}, {"setShadowOffset:", noop},
};
static const ObjcMethod m_uilabel_class[] = {{"alloc", view_alloc}};

static gaddr g_button_target;
static uint32_t g_button_action;
static uint32_t button_class(Cpu *c, uint32_t cls, uint32_t s, uint32_t type, uint32_t a3) {
  (void)c; (void)cls; (void)s; (void)type; (void)a3;
  return view_alloc(c, g_cls_uibutton, 0, 0, 0);
}
static uint32_t button_add_target(Cpu *c, uint32_t self, uint32_t s, uint32_t target, uint32_t action) {
  (void)c; (void)s;
  (void)self;
  g_button_target = target;
  g_button_action = action;
  return 0;
}
static const ObjcMethod m_uibutton[] = {
    {"initWithFrame:", label_init}, {"initWithCoder:", view_init_coder},
    {"setTitle:forState:", label_set_text}, {"titleForState:", label_text},
    {"setBackgroundImage:forState:", noop}, {"setImage:forState:", noop},
    {"addTarget:action:forControlEvents:", button_add_target},
    {"setEnabled:", noop}, {"titleLabel", ret_zero}, {"imageView", ret_zero},
};
static const ObjcMethod m_uibutton_class[] = {{"buttonWithType:", button_class}};

static uint32_t imageview_init_image(Cpu *c, uint32_t self, uint32_t s, uint32_t image, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  ViewExtra *e = view_extra(self, true);
  if (e) e->tag = image;
  return self;
}
static uint32_t imageview_image(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  ViewExtra *e = view_extra(self, false);
  (void)c; (void)s; (void)a2; (void)a3;
  return e ? e->tag : 0;
}
static const ObjcMethod m_uiimageview[] = {
    {"initWithImage:", imageview_init_image},
    {"initWithFrame:", label_init},
    {"initWithCoder:", view_init_coder},
    {"setImage:", label_set_text},
    {"image", imageview_image},
    {"setContentMode:", noop},
};
static const ObjcMethod m_uiimageview_class[] = {{"alloc", view_alloc}};

static uint32_t indicator_init(Cpu *c, uint32_t self, uint32_t s, uint32_t style, uint32_t a3) {
  (void)c; (void)s; (void)style; (void)a3;
  view_extra(self, true);
  return self;
}
static const ObjcMethod m_uiindicator[] = {
    {"initWithActivityIndicatorStyle:", indicator_init},
    {"initWithFrame:", label_init},
    {"startAnimating", noop}, {"stopAnimating", noop},
    {"setHidden:", view_set_hidden}, {"setHidesWhenStopped:", noop},
};
static const ObjcMethod m_uiindicator_class[] = {{"alloc", view_alloc}};

static uint32_t alert_init(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self;
}
static const ObjcMethod m_uialert[] = {
    {"initWithTitle:message:delegate:cancelButtonTitle:otherButtonTitles:", alert_init},
    {"show", noop}, {"dismissWithClickedButtonIndex:animated:", noop},
    {"addButtonWithTitle:", noop}, {"setTitle:", noop}, {"setMessage:", noop},
};
static const ObjcMethod m_uialert_class[] = {{"alloc", vc_alloc}};

static uint32_t accel_shared(Cpu *c, uint32_t cls, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)s; (void)a2; (void)a3;
  static gaddr s_accel;
  if (!s_accel) s_accel = objc_new_object(g_cls_uiaccelerometer, 0);
  return s_accel;
}
static const ObjcMethod m_uiaccelerometer[] = {{"setUpdateInterval:", noop}, {"setDelegate:", noop}};
static const ObjcMethod m_uiaccelerometer_class[] = {{"sharedAccelerometer", accel_shared}};

/* ------------------------------------------------------------------------- */
/* NSCoder (nib decoding)                                                     */
/* ------------------------------------------------------------------------- */

static uint32_t coder_rect(Cpu *c, uint32_t self, uint32_t s, uint32_t key, uint32_t a3) {
  (void)self; (void)s; (void)key; (void)a3;
  /* Struct return: the destination buffer is r0 on entry. */
  HostRect r = screen_rect();
  gaddr buf = c->r[0];
  if (buf && gmem_valid(g_guest_mem, buf, 16)) {
    memcpy(g2h(g_guest_mem, buf), &r, 16);
  }
  return buf;
}
static uint32_t coder_point(Cpu *c, uint32_t self, uint32_t s, uint32_t key, uint32_t a3) {
  (void)self; (void)s; (void)key; (void)a3;
  gaddr buf = c->r[0];
  HostPoint p = {0, 0};
  if (buf && gmem_valid(g_guest_mem, buf, 8)) memcpy(g2h(g_guest_mem, buf), &p, 8);
  return buf;
}
static uint32_t coder_no(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 0;
}
static uint32_t coder_nil(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 0;
}
static uint32_t coder_float(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return rect_bits(0.0f);
}
static const ObjcMethod m_nscoder[] = {
    {"decodeRectForKey:", coder_rect},
    {"decodeCGRectForKey:", coder_rect},
    {"decodePointForKey:", coder_point},
    {"decodeCGPointForKey:", coder_point},
    {"decodeObjectForKey:", coder_nil},
    {"decodeIntegerForKey:", coder_no},
    {"decodeIntForKey:", coder_no},
    {"decodeInt32ForKey:", coder_no},
    {"decodeBoolForKey:", coder_no},
    {"decodeFloatForKey:", coder_float},
    {"decodeDoubleForKey:", coder_float},
    {"containsValueForKey:", coder_no},
    {"allowsKeyedCoding", ret_true},
    {"decodeBytesForKey:returnedLength:", coder_nil},
};
static const ObjcMethod m_nscoder_class[] = {{"alloc", vc_alloc}};

/* ------------------------------------------------------------------------- */
/* EAGLContext / CAEAGLLayer                                                  */
/* ------------------------------------------------------------------------- */

static gaddr g_current_context;
static uint32_t eagl_init(Cpu *c, uint32_t self, uint32_t s, uint32_t api, uint32_t a3) {
  (void)c; (void)s; (void)api; (void)a3;
  ((HostEaglContext *)g2h(g_guest_mem, self))->api = api;
  return self;
}
static uint32_t eagl_set_current(Cpu *c, uint32_t cls, uint32_t s, uint32_t ctx, uint32_t a3) {
  (void)c; (void)cls; (void)s; (void)a3;
  g_current_context = ctx;
  return 1;
}
static uint32_t eagl_current(Cpu *c, uint32_t cls, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)s; (void)a2; (void)a3;
  return g_current_context;
}
static uint32_t eagl_renderbuffer_storage(Cpu *c, uint32_t self, uint32_t s, uint32_t target,
                                          uint32_t drawable) {
  (void)c; (void)self; (void)s;
  /* The real implementation gives the bound renderbuffer the drawable's
   * backing size.  Without it GL_RENDERBUFFER_WIDTH/HEIGHT stay 0 and the
   * guest builds its projection from a zero-sized viewport. */
  uint32_t w = (uint32_t)swgl_width(), h = (uint32_t)swgl_height();
  {
    static int trace = -1;
    if (trace < 0) trace = getenv("ZI_TRACE_GL") ? 1 : 0;
    if (trace) LOGI(TAG, "renderbufferStorage: target=%04x drawable=%08x -> %ux%u", target, drawable, w, h);
  }
  if (w && h) swgl_gl_renderbuffer_storage((GLenum)target, 0x8058u /* GL_RGBA8_OES */, (GLsizei)w,
                               (GLsizei)h);
  return 1;
}
static uint32_t eagl_present(Cpu *c, uint32_t self, uint32_t s, uint32_t renderbuffer, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)renderbuffer; (void)a3;
  swgl_present();
  return 1;
}
static const ObjcMethod m_eaglcontext[] = {
    {"initWithAPI:", eagl_init},
    {"presentRenderbuffer:", eagl_present},
    {"renderbufferStorage:fromDrawable:", eagl_renderbuffer_storage},
    {"setDebugLabel:", noop},
};
static const ObjcMethod m_eaglcontext_class[] = {
    {"setCurrentContext:", eagl_set_current},
    {"currentContext", eagl_current},
    {"alloc", vc_alloc},
};
static const ObjcMethod m_eagllayer[] = {
    {"setDrawableProperties:", noop},
    {"setOpaque:", noop},
};
static const ObjcMethod m_eagllayer_class[] = {{"alloc", vc_alloc}};

/* ------------------------------------------------------------------------- */
/* Generic UIKit stubs (classes the game imports but does not drive)          */
/* ------------------------------------------------------------------------- */

static const ObjcMethod m_generic_view[] = {
    {"initWithFrame:", label_init}, {"initWithCoder:", view_init_coder},
    {"setText:", label_set_text}, {"text", label_text}, {"setImage:", label_set_text},
    {"setDataSource:", noop}, {"setDelegate:", noop}, {"reloadData", noop},
    {"setEditing:animated:", noop}, {"deselectRowAtIndexPath:animated:", noop},
    {"setSeparatorStyle:", noop}, {"setRowHeight:", noop},
};


/* ------------------------------------------------------------------------- */
/* Touch input (UITouch / UIEvent / NSSet)                                    */
/* ------------------------------------------------------------------------- */

/* The guest expects UIKit to deliver touches; without them games that wait for
 * a tap (splash screens, menus) never advance. The platform layer already
 * polls the Switch touch screen / host mouse, so all that is missing is the
 * UIKit side: a UITouch object carrying the position and the responder calls. */
typedef struct {
  HostObj h;
  float x, y, px, py;
  int phase;
} HostTouch;

typedef struct {
  HostObj h;
  gaddr item;
} HostSet;

static gaddr g_cls_uitouch, g_cls_uievent, g_cls_nsset;
static gaddr g_touch_obj, g_touch_set, g_touch_event;

static HostTouch *touch_of(gaddr obj) {
  return obj ? (HostTouch *)g2h(g_guest_mem, obj) : NULL;
}

/* CGPoint (8 bytes) is returned through the stret buffer as well. */
static uint32_t return_point(Cpu *c, float x, float y) {
  if (g_objc_stret_call) {
    gaddr buf = c->r[0];
    if (buf && gmem_valid(g_guest_mem, buf, 8)) {
      float pt[2] = {x, y};
      memcpy(g2h(g_guest_mem, buf), pt, sizeof pt);
    }
    c->r[0] = buf;
    return buf;
  }
  c->r[0] = rect_bits(x);
  c->r[1] = rect_bits(y);
  return 0;
}
static uint32_t touch_location(Cpu *c, uint32_t self, uint32_t sel, uint32_t view, uint32_t a3) {
  HostTouch *t = touch_of(self);
  (void)sel; (void)view; (void)a3;
  return return_point(c, t ? t->x : 0.0f, t ? t->y : 0.0f);
}
static uint32_t touch_previous(Cpu *c, uint32_t self, uint32_t sel, uint32_t view, uint32_t a3) {
  HostTouch *t = touch_of(self);
  (void)sel; (void)view; (void)a3;
  return return_point(c, t ? t->px : 0.0f, t ? t->py : 0.0f);
}
static uint32_t touch_phase(Cpu *c, uint32_t self, uint32_t sel, uint32_t a2, uint32_t a3) {
  HostTouch *t = touch_of(self);
  (void)sel; (void)a2; (void)a3;
  return (uint32_t)(t ? t->phase : 3);
}
static uint32_t touch_view(Cpu *c, uint32_t self, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)sel; (void)a2; (void)a3;
  return g_glview;
}
static uint32_t ret_one(Cpu *c, uint32_t self, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)sel; (void)a2; (void)a3;
  return 1;
}
static uint32_t set_any(Cpu *c, uint32_t self, uint32_t sel, uint32_t a2, uint32_t a3) {
  HostSet *s = self ? (HostSet *)g2h(g_guest_mem, self) : NULL;
  (void)c; (void)sel; (void)a2; (void)a3;
  return s ? s->item : 0;
}
static uint32_t event_touches(Cpu *c, uint32_t self, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)sel; (void)a2; (void)a3;
  return g_touch_set;
}

static const ObjcMethod m_uitouch[] = {
    {"locationInView:", touch_location},
    {"previousLocationInView:", touch_previous},
    {"phase", touch_phase},
    {"view", touch_view},
    {"tapCount", ret_one},
    {"timestamp", ret_zero},
};
static const ObjcMethod m_uievent[] = {
    {"allTouches", event_touches},
    {"touchesForView:", event_touches},
    {"touchesForWindow:", event_touches},
};
/* Fast enumeration over the single-item set: mirror the state layout the
 * NSArray implementation uses, with itemsPtr pointing at the item slot. */
extern gaddr host_enum_mutations(void);
static uint32_t set_enumeration(Cpu *c, uint32_t self, uint32_t s, uint32_t state,
                                uint32_t countp) {
  (void)c; (void)s;
  if (!self || !state) return 0;
  HostSet *set = (HostSet *)g2h(g_guest_mem, self);
  if (*(uint32_t *)g2h(g_guest_mem, state + 0) != 0) return 0; /* already visited */
  uint32_t n = set->item ? 1 : 0;
  *(uint32_t *)g2h(g_guest_mem, state + 0) = 1;
  *(uint32_t *)g2h(g_guest_mem, state + 4) = self + 12; /* itemsPtr = &set->item */
  *(uint32_t *)g2h(g_guest_mem, state + 8) = host_enum_mutations();
  if (countp) *(uint32_t *)g2h(g_guest_mem, countp) = n;
  return n;
}

static const ObjcMethod m_nsset[] = {
    {"anyObject", set_any},
    {"count", ret_one},
    {"allObjects", set_any},
    {"countByEnumeratingWithState:objects:count:", set_enumeration},
};

static void ui_touch_init(void) {
  g_cls_uitouch = objc_register_class("UITouch", "NSObject", sizeof(HostTouch), m_uitouch,
                                      (int)(sizeof(m_uitouch) / sizeof(m_uitouch[0])));
  g_cls_uievent = objc_register_class("UIEvent", "NSObject", sizeof(HostSet), m_uievent,
                                      (int)(sizeof(m_uievent) / sizeof(m_uievent[0])));
  g_cls_nsset = objc_register_class("NSSet", "NSObject", sizeof(HostSet), m_nsset,
                                    (int)(sizeof(m_nsset) / sizeof(m_nsset[0])));
  g_touch_obj = objc_new_object(g_cls_uitouch, 0);
  g_touch_event = objc_new_object(g_cls_uievent, 0);
  g_touch_set = objc_new_object(g_cls_nsset, 0);
  if (g_touch_set) ((HostSet *)g2h(g_guest_mem, g_touch_set))->item = g_touch_obj;
  LOGI(TAG, "touch input classes registered");
}

/* Deliver one touch phase to the first responder that implements it. */
/* Diagnostic: feed the game's CTouchPad directly (ZI_CTOUCHPAD=1), bypassing
 * the TouchScreen queue.  EventTouchDown/Up take (int x, int y, int id). */
static void ctouchpad_event(const char *which, int x, int y) {
  static gaddr down_fn = 1, up_fn = 1, move_fn = 1;
  if (down_fn == 1) {
    down_fn = (gaddr)strtoul(getenv("ZI_CTOUCHPAD_DOWN") ? getenv("ZI_CTOUCHPAD_DOWN") : "0x14c128", NULL, 0);
    up_fn = (gaddr)strtoul(getenv("ZI_CTOUCHPAD_UP") ? getenv("ZI_CTOUCHPAD_UP") : "0x14bff4", NULL, 0);
    move_fn = (gaddr)strtoul(getenv("ZI_CTOUCHPAD_MOVE") ? getenv("ZI_CTOUCHPAD_MOVE") : "0x14ac84", NULL, 0);
  }
  gaddr fn = !strcmp(which, "down") ? down_fn : (!strcmp(which, "up") ? up_fn : move_fn);
  if (!fn || !g_cpu) return;
  int max_id = 0;
  {
    const char *e = getenv("ZI_CTOUCHPAD_ID");
    max_id = e ? (int)strtol(e, NULL, 0) : 0;
  }
  for (int id = 0; id <= max_id; id++) {
    uint32_t args[3] = {(uint32_t)id, (uint32_t)x, (uint32_t)y}; /* (finger, x, y) */
    LOGI(TAG, "CTouchPad::%s(id=%d, %d,%d)", which, id, x, y);
    cpu_call(g_cpu, fn, 3, args);
  }
}

static void ui_touch_deliver(int phase, int x, int y) {
  /* Each gesture gets its own UITouch object, like UIKit (and like the Vita
   * port): the guest identifies touches by object. */
  if (phase == 0 && g_cls_uitouch) {
    gaddr fresh = objc_new_object(g_cls_uitouch, 0);
    if (fresh) {
      g_touch_obj = fresh;
      if (g_touch_set) ((HostSet *)g2h(g_guest_mem, g_touch_set))->item = fresh;
    }
  }
  HostTouch *t = touch_of(g_touch_obj);
  static const char *const names[5] = {"touchesBegan:withEvent:", "touchesMoved:withEvent:",
                                       "touchesMoved:withEvent:", "touchesEnded:withEvent:",
                                       "touchesCancelled:withEvent:"};
  uint32_t args[2];
  gaddr sel;
  gaddr recv;
  if (!t || !g_cpu) return;
  t->px = t->x;
  t->py = t->y;
  t->x = (float)x;
  t->y = (float)y;
  t->phase = phase;
  sel = objc_selector(names[phase]);
  if (!sel) return;
  args[0] = g_touch_set;
  args[1] = g_touch_event;
  for (recv = g_glview; recv; recv = (recv == g_glview ? g_window : 0)) {
    bool r = objc_responds(recv, sel);
    {
      static int n = -1;
      if (n < 0) n = getenv("ZI_TRACE_UI") ? 0 : 99;
      if (n++ < 8)
        LOGI(TAG, "touch deliver phase=%d to %08x (%s) responds=%d", phase, recv,
             recv == g_glview ? "glview" : "window", (int)r);
    }
    if (r) {
      objc_call(g_cpu, recv, sel, 2, args);
      return;
    }
  }
}

/* ------------------------------------------------------------------------- */
/* UIApplicationMain and run loop                                             */
/* ------------------------------------------------------------------------- */

static void uikit_install_classes(void);

/* Emulate the main window nib: window + EAGLView + delegate and their outlets. */
static void load_main_nib(void) {
  /* UIWindow */
  g_window = objc_new_object(g_cls_uiwindow, sizeof(HostWindow) - sizeof(HostObj));
  VIEW(g_window)->frame = screen_rect();
  ((HostWindow *)g2h(g_guest_mem, g_window))->visible = true;
  view_extra(g_window, true);

  /* EAGLView: an application class, instantiated from the nib with a coder.
   * The guest's -initWithCoder: creates the GL context and the framebuffer, so
   * it must be sent (synchronously) after allocation, exactly like UIKit does
   * when loading the nib. */
  gaddr gl_cls = objc_class_named("EAGLView");
  if (gl_cls) {
    g_glview = objc_new_object(gl_cls, 0);
    if (g_glview) {
      VIEW(g_glview)->frame = screen_rect();
      view_extra(g_glview, true);
      gaddr coder_cls = objc_class_named("NSCoder");
      gaddr coder = coder_cls ? objc_new_object(coder_cls, 0) : 0;
      gaddr init_coder = objc_selector("initWithCoder:");
      uint32_t args[1] = {coder};
      LOGI(TAG, "sending -[EAGLView initWithCoder:] (coder=%08x)", coder);
      objc_call(g_cpu, g_glview, init_coder, 1, args);
    }
  }

  /* App delegate: application class, also instantiated by the nib. */
  gaddr del_cls = objc_class_named("ZombieInfectionAppDelegate");
  g_delegate = del_cls ? objc_new_object(del_cls, 0) : 0;

  /* Outlet connections (the nib's UIRuntimeOutletConnection entries). */
  if (g_delegate) {
    gaddr set_window = objc_selector("setWindow:");
    gaddr set_gl = objc_selector("setGlView:");
    if (g_window) { uint32_t a[1] = {g_window}; objc_call(g_cpu, g_delegate, set_window, 1, a); }
    if (g_glview) { uint32_t a[1] = {g_glview}; objc_call(g_cpu, g_delegate, set_gl, 1, a); }
  }
  if (g_window && g_glview) {
    ViewExtra *e = view_extra(g_window, true);
    if (!e->subviews) {
      HostArray *a = host_array_new(objc_class_named("NSArray"), 4, true);
      e->subviews = a ? h2g(g_guest_mem, a) : 0;
    }
    if (e->subviews) host_array_add(e->subviews, g_glview);
    view_extra(g_glview, true)->superview = g_window;
  }
  if (g_app && g_delegate) ((HostApplication *)g2h(g_guest_mem, g_app))->delegate = g_delegate;
  LOGI(TAG, "main nib emulated: window=%08x glView=%08x delegate=%08x", g_window, g_glview, g_delegate);
}

/* ------------------------------------------------------- touch elements */
/* The game's CTouchElement keeps its "active" flag equal to
 * (s_elementByTouch[id] == element[+0x20]); nothing in the guest assigns a
 * touch to an element, so the port does it: on press pick the topmost enabled
 * element whose landscape rectangle contains s_touchCurrentX/Y[0], publish its
 * token in s_elementByTouch[0] and give the element finger id 0.  On release
 * clear both again. */
static uint32_t g_assigned_elem;

static void ui_release_touch_element(void) {
  if (!g_guest_mem || !g_assigned_elem) return;
  uint32_t zero = 0, neg = 0xFFFFFFFFu;
  memcpy(g_guest_mem->arena + 0x5db010, &zero, 4);
  memcpy(g_guest_mem->arena + g_assigned_elem + 0x28, &neg, 4);
  g_assigned_elem = 0;
}

static void ui_assign_touch_element(void) {
  if (!g_guest_mem) return;
  uint8_t *arena = g_guest_mem->arena;
  uint32_t data = 0, count = 0;
  int32_t tx = 0, ty = 0;
  memcpy(&data, arena + 0x5de1ac, 4);
  memcpy(&count, arena + 0x5de1b4, 4);
  memcpy(&tx, arena + 0x5de148, 4);
  memcpy(&ty, arena + 0x5de15c, 4);
  LOGI(TAG, "assign: data=%08x count=%u touch=(%d,%d)", data, count, (int)tx, (int)ty);
  if (!data || count == 0 || count > 512) return;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t el = 0;
    memcpy(&el, arena + data + i * 4, 4);
    if (!el || el + 0x30 >= g_guest_mem->size) continue;
    if (i < 8)
      LOGI(TAG, "  raw[%u] %08x b0=%d b1=%d b2=%d", i, el, (int)arena[el], (int)arena[el + 1],
           (int)arena[el + 2]);
    if (arena[el] == 0) continue;
    int32_t x = 0, y = 0, w = 0, h = 0;
    memcpy(&x, arena + el + 0x10, 4);
    memcpy(&y, arena + el + 0x14, 4);
    memcpy(&w, arena + el + 0x18, 4);
    memcpy(&h, arena + el + 0x1c, 4);
    if (i < 8)
      LOGI(TAG, "  elem[%u] %08x on=%d rect=(%d,%d,%d,%d)", i, el, (int)arena[el], (int)x, (int)y,
           (int)w, (int)h);
    if (tx < x || tx >= x + w || ty < y || ty >= y + h) continue;
    uint32_t token = 0, id = 0;
    memcpy(&token, arena + el + 0x20, 4);
    memcpy(arena + 0x5db010, &token, 4);
    memcpy(arena + el + 0x28, &id, 4);
    g_assigned_elem = el;
    LOGI(TAG, "assign touch (%d,%d) -> element %08x", (int)tx, (int)ty, el);
    return;
  }
}

/* setenv() is POSIX; the Windows host build uses _putenv_s(). */
/* Compatibility patches that the port needs to run at all are enabled by
 * default; set the variable to "0" to switch one off for diagnostics. */
static int zi_opt_on(const char *name) {
  const char *v = getenv(name);
  if (!v) return 1;
  return !(v[0] == '0' && v[1] == '\0');
}

static int zi_setenv(const char *name, const char *value) {
#ifdef _WIN32
  return _putenv_s(name, value);
#else
  return setenv(name, value, 1);
#endif
}

/* --------------------------------------------------- touch activation cave */
/* CTouchElement::IsActive's real body requires s_elementByTouch[id] to point
 * at the element, but nothing in the guest fills that table for a fresh touch.
 * For a single pointer we can do better: make IsActive report "a touch is
 * down" while our synthetic press is active, and let the element's own
 * IsTouchInsideElement() decide which control is hit.  The cave is a few ARM
 * instructions placed in guest memory:
 *     ldr r0, [pc, #4]   ; flag address (cave+12)
 *     bx  lr
 *     <pad>
 *     .word cave+16      ; the flag byte itself
 */
static gaddr g_touch_flag_addr;
static uint64_t g_release_at_us;
static const char *g_shim_action;
static int g_shim_swallow;

static void install_touch_cave(void) {
  if (!g_guest_mem || g_touch_flag_addr) return;
  /* Fixed scratch page between the loaded image and the guest heap: the heap
   * allocator reuses anything obtained through gmem_alloc() here, which is why
   * the first cave attempt crashed. */
  gaddr cave = 0x00F00000;
  if (cave + 0x200 >= g_guest_mem->size) {
    LOGW(TAG, "touch cave: arena too small");
    return;
  }
  memset(g_guest_mem->arena + cave, 0, 0x200);
  uint32_t *code = (uint32_t *)g2h(g_guest_mem, cave);
  const char *mode = getenv("ZI_TOUCH_ACTIVE");
  if (mode && mode[0] == '8') {
    /* Same as variant 7 but uses r0 (the element, as IsActive receives it)
     * instead of r4 (a caller leftover). */
    gaddr c4 = 0x00F00400;
    uint32_t *w = (uint32_t *)g2h(g_guest_mem, c4);
    g_touch_flag_addr = 0x00F00100;
    g_guest_mem->arena[g_touch_flag_addr] = 0;
    uint32_t slot = 0x5db010;
    w[0] = 0xE1A05000u;   /* mov r5,r0                  */
    w[1] = 0xE59F103Cu;   /* ldr r1,[pc,#60] -> flag    */
    w[2] = 0xE5D12000u;   /* ldrb r2,[r1]               */
    w[3] = 0xE3520000u;   /* cmp r2,#0                  */
    w[4] = 0x0A000007u;   /* beq notouch (w[13])        */
    w[5] = 0xE3A03000u;   /* mov r3,#0                  */
    w[6] = 0xE5853028u;   /* str r3,[r5,#0x28]          */
    w[7] = 0xE585302Cu;   /* str r3,[r5,#0x2c]          */
    w[8] = 0xE5952020u;   /* ldr r2,[r5,#0x20] (token)  */
    w[9] = 0xE59F3020u;   /* ldr r3,[pc,#32] -> slot    */
    w[10] = 0xE5832000u;  /* str r2,[r3]                */
    w[11] = 0xE3A00001u;  /* mov r0,#1                  */
    w[12] = 0xE12FFF1Eu;  /* bx lr                      */
    w[13] = 0xE59F300Cu;  /* notouch: ldr r3,[pc,#12]   */
    w[14] = 0xE3A02000u;  /* mov r2,#0                  */
    w[15] = 0xE5832000u;  /* str r2,[r3]                */
    w[16] = 0xE3A00000u;  /* mov r0,#0                  */
    w[17] = 0xE12FFF1Eu;  /* bx lr                      */
    memcpy(&w[18], &g_touch_flag_addr, 4);
    memcpy(&w[19], &slot, 4);
    int32_t off8 = (int32_t)((int64_t)c4 - (int64_t)(0x14b0a8 + 8));
    uint32_t insn8 = 0xEA000000u | ((uint32_t)(off8 >> 2) & 0xFFFFFFu);
    memcpy(g_guest_mem->arena + 0x14b0a8, &insn8, 4);
    LOGI(TAG, "touch active: publish s_elementByTouch via r0 (cave %08x)", c4);
    return;
  }
  if (mode && mode[0] == '7') {
    /* Publish the element token into CTouchElement::s_elementByTouch[0] while
     * the synthetic touch is down - the assignment the guest never performs.
     * Also give the element finger id 0 so IsTouchInsideElement can index the
     * pad coordinates. */
    gaddr c3 = 0x00F00300;
    uint32_t *w = (uint32_t *)g2h(g_guest_mem, c3);
    g_touch_flag_addr = 0x00F00100;
    g_guest_mem->arena[g_touch_flag_addr] = 0;
    uint32_t slot = 0x5db010; /* s_elementByTouch[0] */
    w[0] = 0xE59F103Cu;   /* ldr r1,[pc,#60]  -> flag   */
    w[1] = 0xE5D12000u;   /* ldrb r2,[r1]               */
    w[2] = 0xE3520000u;   /* cmp r2,#0                  */
    w[3] = 0x0A000007u;   /* beq notouch  (w[12])       */
    w[4] = 0xE3A03000u;   /* mov r3,#0                  */
    w[5] = 0xE5843028u;   /* str r3,[r4,#0x28]          */
    w[6] = 0xE584302Cu;   /* str r3,[r4,#0x2c]          */
    w[7] = 0xE5942020u;   /* ldr r2,[r4,#0x20] (token)  */
    w[8] = 0xE59F3020u;   /* ldr r3,[pc,#32]  -> slot   */
    w[9] = 0xE5832000u;   /* str r2,[r3]                */
    w[10] = 0xE3A00001u;  /* mov r0,#1                  */
    w[11] = 0xE12FFF1Eu;  /* bx lr                      */
    w[12] = 0xE59F300Cu;  /* notouch: ldr r3,[pc,#12]   */
    w[13] = 0xE3A02000u;  /* mov r2,#0                  */
    w[14] = 0xE5832000u;  /* str r2,[r3]                */
    w[15] = 0xE3A00000u;  /* mov r0,#0                  */
    w[16] = 0xE12FFF1Eu;  /* bx lr                      */
    memcpy(&w[17], &g_touch_flag_addr, 4);
    memcpy(&w[18], &slot, 4);
    int32_t off7 = (int32_t)((int64_t)c3 - (int64_t)(0x14b0a8 + 8));
    uint32_t insn7 = 0xEA000000u | ((uint32_t)(off7 >> 2) & 0xFFFFFFu);
    memcpy(g_guest_mem->arena + 0x14b0a8, &insn7, 4);
    LOGI(TAG, "touch active: publish s_elementByTouch (cave %08x)", c3);
    return;
  }
  if (mode && mode[0] == '6') {
    /* Hook CTouchElement::Update at 0x14b5b8: the element's finger id follows
     * the synthetic touch state (0 while pressed, -1 otherwise), so the
     * control sees both the press and the release. */
    gaddr c2 = 0x00F00200;
    uint32_t *w = (uint32_t *)g2h(g_guest_mem, c2);
    g_touch_flag_addr = 0x00F00100;
    g_guest_mem->arena[g_touch_flag_addr] = 0;
    int32_t b_cont = (int32_t)((int64_t)0x14b5c0 - (int64_t)(c2 + 0x20));
    int32_t b_exit = (int32_t)((int64_t)0x14b984 - (int64_t)(c2 + 0x30));
    w[0] = 0xE59F1028u;  /* ldr r1,[pc,#40]     */
    w[1] = 0xE5D12000u;  /* ldrb r2,[r1]        */
    w[2] = 0xE3520000u;  /* cmp r2,#0           */
    w[3] = 0x0A000003u;  /* beq notouch         */
    w[4] = 0xE3A02000u;  /* mov r2,#0           */
    w[5] = 0xE5842028u;  /* str r2,[r4,#0x28]   */
    w[6] = 0xEA000000u | ((uint32_t)(b_cont >> 2) & 0xFFFFFFu);
    w[7] = 0xE584202Cu;  /* str r2,[r4,#0x2c]   */
    w[8] = 0xE3E02000u;  /* mvn r2,#0           */
    w[9] = 0xE5842028u;  /* str r2,[r4,#0x28]   */
    w[10] = 0xEA000000u | ((uint32_t)(b_exit >> 2) & 0xFFFFFFu);
    w[11] = 0xE1A00000u;
    uint32_t flag6 = g_touch_flag_addr;
    memcpy(&w[12], &flag6, 4);
    int32_t off6 = (int32_t)((int64_t)c2 - (int64_t)(0x14b5b8 + 8));
    uint32_t insn6 = 0xEA000000u | ((uint32_t)(off6 >> 2) & 0xFFFFFFu);
    memcpy(g_guest_mem->arena + 0x14b5b8, &insn6, 4);
    LOGI(TAG, "touch active: Update hook -> %08x flag %08x", c2, g_touch_flag_addr);
    return;
  }
  if (mode && mode[0] == '5') {
    /* Variant 5: only the IsTouchInsideElement id patch (isolates whether
     * that single instruction patch is legal). */
    uint32_t id0 = 0xE3A02000u;
    memcpy(g_guest_mem->arena + 0x14b034, &id0, 4);
    LOGI(TAG, "touch active: only the finger-id patch");
    return;
  }
  if (mode && mode[0] == '4') {
    /* Variant 4: IsActive always true (as the working ZI_PATCH_ACTIVE test),
     * and IsTouchInsideElement reads finger 0's coordinates instead of the
     * element's (unassigned) id.  Both are ordinary inline patches. */
    uint32_t a[2] = {0xE3A00001u, 0xE12FFF1Eu};
    memcpy(g_guest_mem->arena + 0x14b0a8, a, sizeof a);   /* mov r0,#1; bx lr */
    uint32_t id0 = 0xE3A02000u;                            /* mov r2,#0        */
    memcpy(g_guest_mem->arena + 0x14b034, &id0, 4);
    /* Park finger 0 far off screen so nothing counts as inside before the
     * first real touch arrives. */
    int32_t off = -100000;
    memcpy(g_guest_mem->arena + 0x5de148, &off, 4);
    memcpy(g_guest_mem->arena + 0x5de15c, &off, 4);
    LOGI(TAG, "touch active: IsActive=1 + IsTouchInsideElement uses finger 0");
    return;
  }
  if (mode && mode[0] == '3') {
    /* Variant 3: inline patch - no jump into heap memory (which the guest
     * allocator reuses).  IsActive becomes:
     *   ldr r1,[pc,#8] ; ldrb r0,[r1] ; bx lr ; nop ; .word flag
     */
    gaddr flag = gmem_alloc(g_guest_mem, 0x10);
    if (!flag) return;
    g_guest_mem->arena[flag] = 0;
    g_touch_flag_addr = flag;
    uint32_t patch[5];
    patch[0] = 0xE59F1008u; /* ldr r1, [pc, #8] */
    patch[1] = 0xE5D10000u; /* ldrb r0, [r1]    */
    patch[2] = 0xE12FFF1Eu; /* bx  lr           */
    patch[3] = 0xE1A00000u; /* nop              */
    patch[4] = flag;
    memcpy(g_guest_mem->arena + 0x14b0a8, patch, sizeof patch);
    LOGI(TAG, "touch active: inline patch, flag=%08x", flag);
    return;
  }
  if (mode && mode[0] == '2') {
    /* Variant 2: bare "return 1" through the cave (isolates the branch
     * mechanism from the flag handling). */
    code[0] = 0xE3A00001u; /* mov r0, #1 */
    code[1] = 0xE12FFF1Eu; /* bx  lr     */
    int32_t off2 = (int32_t)((int64_t)cave - (int64_t)(0x14b0a8 + 8));
    uint32_t insn2 = 0xEA000000u | ((uint32_t)(off2 >> 2) & 0x00FFFFFFu);
    memcpy(g_guest_mem->arena + 0x14b0a8, &insn2, 4);
    LOGI(TAG, "touch cave (bare) at %08x", cave);
    return;
  }
  code[0] = 0xE59F1020u;  /* ldr  r1, [pc, #32]   ; flag address       */
  code[1] = 0xE5D12000u;  /* ldrb r2, [r1]        ; touching?          */
  code[2] = 0xE3520000u;  /* cmp  r2, #0                              */
  code[3] = 0x0A000003u;  /* beq  no_touch                            */
  code[4] = 0xE3A02000u;  /* mov  r2, #0                              */
  code[5] = 0xE5802028u;  /* str  r2, [r0, #0x28] ; element finger 0  */
  code[6] = 0xE3A00001u;  /* mov  r0, #1                              */
  code[7] = 0xE12FFF1Eu;  /* bx   lr                                  */
  code[8] = 0xE3A00000u;  /* no_touch: mov r0, #0                     */
  code[9] = 0xE12FFF1Eu;  /* bx   lr                                  */
  uint32_t flag = cave + 0x100;
  memcpy(&code[10], &flag, 4);
  g_touch_flag_addr = cave + 0x100;
  g_guest_mem->arena[g_touch_flag_addr] = 0;
  /* Patch CTouchElement::IsActive to branch to the cave. */
  int32_t off = (int32_t)((int64_t)cave - (int64_t)(0x14b0a8 + 8));
  uint32_t insn = 0xEA000000u | ((uint32_t)(off >> 2) & 0x00FFFFFFu);
  memcpy(g_guest_mem->arena + 0x14b0a8, &insn, 4);
  LOGI(TAG, "touch cave at %08x (flag %08x)", cave, g_touch_flag_addr);
}

static uint32_t uiapplication_main(Cpu *c, uint32_t argc, uint32_t argv, uint32_t principal,
                                   uint32_t delegate_class) {
  (void)argc; (void)argv; (void)principal; (void)delegate_class;
  LOGI(TAG, "UIApplicationMain starting");
  if (getenv("ZI_QUICK_START")) {
    /* Port convenience: skip the language/menu screens and drop straight into
     * the first level.  Reuses the two diagnostics below. */
    zi_setenv("ZI_SELECT_LANG", "509"); /* Chinese */
    zi_setenv("ZI_START_ACTION", "102");
    LOGI(TAG, "ZI_QUICK_START: language 509 then start action 102");
  }
  if (zi_opt_on("ZI_PATCH_SND") && g_guest_mem) {
    /* The in-binary BaseSoundManager::play(...) dispatches to a sound object
     * whose vtable slot 0x24 is null in the port, so the game jumps to 0 about
     * 20 s into the level.  Return 0 (silent) instead of dispatching. */
    uint32_t code[2] = {0xE3A00000u, 0xE12FFF1Eu};
    memcpy(g_guest_mem->arena + 0x28f734, code, sizeof code);
    LOGI(TAG, "ZI_PATCH_SND: BaseSoundManager::play disabled (silent)");
  }
  if (getenv("ZI_PATCH_CINEMA") && g_guest_mem) {
    /* Diagnostic: force ScriptManager::isInCinematic() to false.  If the black
     * overlay is the cinematic darkening layer, this should lift it. */
    uint32_t code[2] = {0xE3A00000u, 0xE12FFF1Eu};
    memcpy(g_guest_mem->arena + 0x811e4, code, sizeof code);
    LOGI(TAG, "ZI_PATCH_CINEMA: ScriptManager::isInCinematic forced false");
  }
  if (getenv("ZI_PATCH_IPHONE") && g_guest_mem) {
    /* iPhone build only.  -[EAGLView drawView:] tests a "already started" flag
     * and, when it reads 0, takes the branch that dereferences
     * Application+0x28 (the Irrlicht device) - which does not exist yet, so it
     * faults at address 0 *before* reaching irr::createDevice at 0x255b0.
     * Force the branch to the creation path (0x25550). */
    uint32_t code = 0xEA000056u; /* b 0x25550 */
    memcpy(g_guest_mem->arena + 0x253f0, &code, sizeof code);
    LOGI(TAG, "ZI_PATCH_IPHONE: drawView forced onto the createDevice path");
  }
  if (zi_opt_on("ZI_PATCH_GLIVE") && g_guest_mem) {
    /* GLive is the online/ads subsystem; without a network it ends up calling a
     * null callback from CXPlayerManager::Update (0x1aae34) and takes the frame
     * down.  Skip its update entirely. */
    uint32_t code[2] = {0xE3A00000u, 0xE12FFF1Eu};
    memcpy(g_guest_mem->arena + 0x1aae34, code, sizeof code);
    LOGI(TAG, "ZI_PATCH_GLIVE: CXPlayerManager::Update disabled");
  }
  if (getenv("ZI_PATCH_GRID") && g_guest_mem) {
    /* Diagnostic: HierarchicalGridNode_Quad::Get returns null.  The level's
     * spatial grid hands out a bogus node pointer about 20 s into the level;
     * a null result tells us whether the callers tolerate an empty cell. */
    uint32_t code[2] = {0xE3A00000u, 0xE12FFF1Eu};
    memcpy(g_guest_mem->arena + 0xb8dec, code, sizeof code);
    LOGI(TAG, "ZI_PATCH_GRID: grid Get() forced to null");
  }
  if (getenv("ZI_PATCH_CLICK") && g_guest_mem) {
    /* Diagnostic: the button's click path reads a "sound object" from
     * [button+0xd8] (which holds a vtable address here) and skips the click if
     * that object reports busy.  Neutralise the sound lookups so the click
     * branch runs and returns the action id from [button+0x30]. */
    uint32_t p1 = 0xE3A01000u; /* mov r1,#0        (0x14730c ldr r1,[r5,#0xd8]) */
    uint32_t p2 = 0xE3A04000u; /* mov r4,#0        (0x147310 ldrb r4,[r1,#0x24]) */
    uint32_t p3 = 0xE3A00000u; /* mov r0,#0        (0x147334 ldr r0,[r5,#0xd8]) */
    memcpy(g_guest_mem->arena + 0x14730c, &p1, 4);
    memcpy(g_guest_mem->arena + 0x147310, &p2, 4);
    memcpy(g_guest_mem->arena + 0x147334, &p3, 4);
    LOGI(TAG, "ZI_PATCH_CLICK: sound checks neutralised so the click returns its action");
  }
  if (getenv("ZI_PATCH_BTNSND") && g_guest_mem) {
    /* Diagnostic: the menu button's release path loads a sound object from
     * [button+0xd8] and calls through it; in the port that field holds a
     * vtable address, so the call jumps to 0.  Force it to null (the code
     * already handles null) and see whether the click survives. */
    uint32_t code = 0xE3A00000u; /* mov r0,#0 */
    memcpy(g_guest_mem->arena + 0x147418, &code, 4);
    LOGI(TAG, "ZI_PATCH_BTNSND: button sound object forced null");
  }
  if (getenv("ZI_PATCH_FONTPAGE") && g_guest_mem) {
    /* Diagnostic: in CSSprite::PaintFModule force the module's texture page
     * bits to 0 (0x1585ac: and r1, sb, #0xc0 -> mov r1, #0), which tells us
     * whether the CJK glyphs hide on a second atlas page. */
    uint32_t code = 0xE3A01000u;
    memcpy(g_guest_mem->arena + 0x1585ac, &code, 4);
    LOGI(TAG, "ZI_PATCH_FONTPAGE: page bits forced to 0");
  }
  if (getenv("ZI_TOUCH_ACTIVE") && g_guest_mem) install_touch_cave();
  if (getenv("ZI_FORCE_TOUCHID") && g_guest_mem) {
    /* Diagnostic: in CTouchElement::Update force the element's finger id to
     * 0 instead of taking the "no touch" early exit (0x14b5b8/0x14b5bc). */
    uint32_t code[2] = {0xE3A03000u /* mov r3,#0 */, 0xE5843028u /* str r3,[r4,#0x28] */};
    memcpy(g_guest_mem->arena + 0x14b5b8, code, sizeof code);
    LOGI(TAG, "ZI_FORCE_TOUCHID: patched CTouchElement::Update");
  }
  if (getenv("ZI_PATCH_ACTIVE") && g_guest_mem) {
    /* Diagnostic: make CTouchElement::IsActive() always true so the button's
     * touch-inside test runs. */
    uint32_t code[2] = {0xE3A00001u, 0xE12FFF1Eu};
    memcpy(g_guest_mem->arena + 0x14b0a8, code, sizeof code);
    LOGI(TAG, "ZI_PATCH_ACTIVE: patched CTouchElement::IsActive");
  }
  if (getenv("ZI_PATCH_FINDCHAR") && g_guest_mem) {
    /* Diagnostic: make CFont::FindChar return glyph 1 for every char. */
    uint32_t code[2] = {0xE3A00001u, 0xE12FFF1Eu};
    memcpy(g_guest_mem->arena + 0x164b84, code, sizeof code);
    LOGI(TAG, "ZI_PATCH_FINDCHAR: patched CFont::FindChar");
  }
  if (getenv("ZI_PATCH_TOUCHID") && g_guest_mem) {
    /* Diagnostic: make both VirtualButton hit tests report touch id 1. */
    static const struct { gaddr addr; } sites[] = {{0x716a4}, {0x7174c}};
    for (int i = 0; i < 2; i++) {
      uint32_t code[2] = {0xE3A00001u, 0xE12FFF1Eu};
      memcpy(g_guest_mem->arena + sites[i].addr, code, sizeof code);
    }
    LOGI(TAG, "ZI_PATCH_TOUCHID: patched getTouchID*InRegion");
  }
  g_app = objc_new_object(g_cls_uiapplication, sizeof(HostApplication) - sizeof(HostObj));
  load_main_nib();

  if (g_delegate) {
    gaddr sel = objc_selector("applicationDidFinishLaunching:");
    LOGI(TAG, "sending applicationDidFinishLaunching: to delegate (%s, responds=%d)",
         objc_class_name(*(uint32_t *)g2h(g_guest_mem, g_delegate)),
         (int)objc_responds(g_delegate, objc_selector("applicationDidFinishLaunching:")));
    uint32_t args[1] = {g_app};
    objc_call(c, g_delegate, sel, 1, args);
    /* UIKit lays out the GL view once the window becomes visible: the guest's
     * -layoutSubviews creates/refreshes the framebuffer and the viewport. */
    if (g_glview && objc_responds(g_glview, objc_selector("layoutSubviews"))) {
      LOGI(TAG, "sending -[EAGLView layoutSubviews]");
      objc_call(c, g_glview, objc_selector("layoutSubviews"), 0, NULL);
    }
    {
      /* Diagnostic: ZI_CALL_AFTER_LAUNCH=<hex> enters a guest function right
       * after the delegate returns, to test startup paths in isolation. */
      static gaddr call_pc = 1;
      if (call_pc == 1) {
        const char *e = getenv("ZI_CALL_AFTER_LAUNCH");
        call_pc = e ? (gaddr)strtoul(e, NULL, 0) : 0;
      }
      if (call_pc) {
        LOGI(TAG, "calling guest %08x after launch", call_pc);
        uint32_t r = cpu_call(c, call_pc, 0, NULL);
        LOGI(TAG, "guest %08x returned %08x", call_pc, r);
      }
    }
  } else {
    LOGW(TAG, "no application delegate instantiated");
  }

  /* Run loop: timers drive the game; the platform supplies input and vsync. */
  uint64_t frames = 0;
  int prev_touch = 0, prev_x = 0, prev_y = 0;
  /* ZI_AUTO_TAP=<frame>:<x>:<y> synthesises one tap (host testing).
   * ZI_TAPS=<frame>:<x>:<y>;<frame>:<x>:<y>;... scripts a sequence. */
  typedef struct {
    long frame;
    int x, y;
    bool done;
  } ScriptedTap;
  ScriptedTap taps[32];
  int ntaps = 0;
  {
    const char *sp = getenv("ZI_TAPS");
    if (sp) {
      while (*sp && ntaps < 32) {
        long f = strtol(sp, (char **)&sp, 0);
        if (*sp == ':') sp++;
        int x = (int)strtol(sp, (char **)&sp, 0);
        if (*sp == ':') sp++;
        int y = (int)strtol(sp, (char **)&sp, 0);
        taps[ntaps].frame = f;
        taps[ntaps].x = x;
        taps[ntaps].y = y;
        taps[ntaps].done = false;
        ntaps++;
        while (*sp == ';' || *sp == ' ') sp++;
      }
    } else if (getenv("ZI_AUTO_TAP")) {
      const char *sp = getenv("ZI_AUTO_TAP");
      taps[0].frame = strtol(sp, (char **)&sp, 0);
      if (*sp == ':') sp++;
      taps[0].x = (int)strtol(sp, (char **)&sp, 0);
      if (*sp == ':') sp++;
      taps[0].y = (int)strtol(sp, NULL, 0);
      taps[0].done = false;
      ntaps = 1;
    }
  }
  while (1) {
    extern int host_timers_fire(void);
    int fired = host_timers_fire();
    PlatInput in;
    plat_poll_input(&in);
    static uint64_t hold_until_us;
    static int hold_x, hold_y;
    long tap_hold_ms = 120; /* milliseconds; ZI_TAP_HOLD overrides */
    {
      static long cfg_hold = -1;
      if (cfg_hold < 0) {
        const char *e = getenv("ZI_TAP_HOLD");
        cfg_hold = e ? strtol(e, NULL, 0) : 120;
        if (cfg_hold < 1) cfg_hold = 1;
      }
      tap_hold_ms = cfg_hold;
    }
    {
      /* ZI_HOVER=<x>:<y> sends a single moved event before the taps, so the
       * engine has a pointer position when the press arrives. */
      static int hover_done;
      if (!hover_done) {
        const char *hv = getenv("ZI_HOVER");
        if (hv) {
          const char *sp = hv;
          int hx = (int)strtol(sp, (char **)&sp, 0);
          if (*sp == ':') sp++;
          int hy = (int)strtol(sp, NULL, 0);
          if (frames >= 30) {
            hover_done = 1;
            LOGI(TAG, "hover at (%d,%d)", hx, hy);
            ui_touch_deliver(1, hx, hy);
          }
        } else {
          hover_done = 1;
        }
      }
    }
    /* Taps are scheduled on *presented* frames: the run-loop iteration count
     * races ahead while the game is still loading, so loop frames are useless
     * to target the menu. */
    long presented = (long)plat_frame_count();
    for (int ti = 0; ti < ntaps; ti++) {
      if (taps[ti].done || presented < taps[ti].frame) continue;
      taps[ti].done = true;
      LOGI(TAG, "auto tap #%d at (%d,%d)", ti, taps[ti].x, taps[ti].y);
      hold_until_us = plat_time_us() + (uint64_t)tap_hold_ms * 1000u;
      hold_x = taps[ti].x;
      hold_y = taps[ti].y;
      in.touch_active = 1;
      in.touch_x = hold_x;
      in.touch_y = hold_y;
      break;
    }
    if (hold_until_us && plat_time_us() <= hold_until_us && !in.touch_active) {
      in.touch_active = 1;
      in.touch_x = hold_x;
      in.touch_y = hold_y;
    }
    if (in.touch_active && !prev_touch) {
      /* ZI_MENU_SHIM: the engine's own button dispatch is broken in the port
       * (it never returns a real action id), so map a tap on the main menu's
       * buttons straight onto the start-menu actions we can invoke.  The tap
       * arrives in drawable (view) coordinates; the menu is laid out for the
       * landscape 1024x768 image, so convert first. */
      if (getenv("ZI_MENU_SHIM")) {
        int lx = in.touch_y;            /* landscape x = view y            */
        int ly = 768 - in.touch_x;      /* landscape y = 768 - view x      */
        int cell = -1;
        if (lx > 300 && lx < 730) {
          if (ly > 260 && ly < 340) cell = 0;      /* Continue   */
          else if (ly > 345 && ly < 430) cell = 1; /* New Game   */
          else if (ly > 435 && ly < 520) cell = 2; /* Survival   */
          else if (ly > 525 && ly < 610) cell = 3; /* Levels     */
          else if (ly > 615 && ly < 700) cell = 4; /* Options    */
        }
        if (cell >= 0) {
          static const char *const acts[5] = {"100", "102", "104", "106", "108"};
          LOGI(TAG, "ZI_MENU_SHIM: cell %d -> action %s", cell, acts[cell]);
          /* Defer until the language transition has settled: firing the start
           * action while the menu is still switching corrupts its state. */
          g_shim_action = acts[cell];
          /* Consume the touch: delivering it to the game perturbs its menu
           * state machine, which is what made the later start action fault. */
          g_shim_swallow = 1;
        }
      }
      if (!g_shim_swallow) ui_touch_deliver(0, in.touch_x, in.touch_y);
      if (g_touch_flag_addr) g_guest_mem->arena[g_touch_flag_addr] = 1;
      if (getenv("ZI_ASSIGN_ELEMENTS")) ui_assign_touch_element();
      if (getenv("ZI_CTOUCHPAD")) ctouchpad_event("down", in.touch_x, in.touch_y);
    } else if (in.touch_active && (in.touch_x != prev_x || in.touch_y != prev_y)) {
      ui_touch_deliver(1, in.touch_x, in.touch_y);
      if (getenv("ZI_CTOUCHPAD")) ctouchpad_event("move", in.touch_x, in.touch_y);
    } else if (!in.touch_active && prev_touch) {
      /* Keep the element's finger id valid for a moment after the release so
       * the control can process the touch-end transition, then drop it. */
      if (g_touch_flag_addr) g_release_at_us = plat_time_us() + 600000u;
      if (!g_shim_swallow) ui_touch_deliver(3, prev_x, prev_y);
      g_shim_swallow = 0;
      if (getenv("ZI_ASSIGN_ELEMENTS")) ui_release_touch_element();
      if (getenv("ZI_CTOUCHPAD")) ctouchpad_event("up", prev_x, prev_y);
    }
    if (g_touch_flag_addr && g_release_at_us && plat_time_us() >= g_release_at_us) {
      g_guest_mem->arena[g_touch_flag_addr] = 0;
      g_release_at_us = 0;
    }
    if (in.touch_active) {
      prev_x = in.touch_x;
      prev_y = in.touch_y;
    }
    prev_touch = in.touch_active;
    if (g_shim_action && plat_frame_count() >= 40) {
      zi_setenv("ZI_START_ACTION", g_shim_action);
      g_shim_action = NULL;
    }
    {
      /* ZI_SELECT_LANG=<actionId>: find the MenuMain_LanguageMenu instance
       * (vtable address point 0x5a695c) and invoke its
       * VisualControlDoAction(this, NULL, actionId), which sets the language
       * and switches to the main menu (503 English .. 510 Chinese). */
      static int start_done;
      {
        const char *sa = getenv("ZI_START_ACTION");
        if (sa && !start_done && plat_frame_count() >= 24 && g_guest_mem) {
          long action = strtol(sa, NULL, 0);
          static long s_at = -1;
          if (s_at < 0) {
            const char *e = getenv("ZI_START_ACTION_AT");
            s_at = e ? strtol(e, NULL, 0) : 40;
          }
          if ((long)plat_frame_count() >= s_at) {
            start_done = 1;
            uint32_t *ar = (uint32_t *)g_guest_mem->arena;
            size_t wc = g_guest_mem->size / 4;
            gaddr menu = 0;
            for (size_t i = 0x1000000u / 4; i < wc; i++)
              if (ar[i] == 0x5a6150u) { menu = (gaddr)i * 4; break; }
            if (menu) {
              uint32_t args[3] = {menu, 0, (uint32_t)action};
              LOGI(TAG, "ZI_START_ACTION: menu=%08x action=%ld", menu, action);
              cpu_call(c, 0x1625d8, 3, args);
            }
          }
        }
      }
      static int sel_done;
      const char *sel = getenv("ZI_SELECT_LANG");
      if (sel && !sel_done && plat_frame_count() >= 14 && g_guest_mem) {
        long action = strtol(sel, NULL, 0);
        static long sel_at = -1;
        if (sel_at < 0) {
          const char *e = getenv("ZI_SELECT_LANG_AT");
          sel_at = e ? strtol(e, NULL, 0) : 20;
        }
        if ((long)plat_frame_count() >= sel_at) {
          sel_done = 1;
          uint32_t *arena = (uint32_t *)g_guest_mem->arena;
          size_t words = g_guest_mem->size / 4;
          gaddr menu = 0;
          for (size_t i = 0x1000000u / 4; i < words; i++) {
            if (arena[i] == 0x5a695cu) { menu = (gaddr)i * 4; break; }
          }
          if (menu) {
            uint32_t args[3] = {menu, 0, (uint32_t)action};
            LOGI(TAG, "ZI_SELECT_LANG: menu=%08x action=%ld", menu, action);
            cpu_call(c, 0x173800, 3, args);
            LOGI(TAG, "ZI_SELECT_LANG: action returned");
            g_sel_menu = menu;
          } else {
            LOGW(TAG, "ZI_SELECT_LANG: language menu not found");
          }
        }
      }
    }
    if (g_sel_menu) {
      /* Finish the submenu transition ~30 presented frames after the action,
       * once the game's own IMenu::Update has advanced it. */
      static long fin_at = -1;
      if (fin_at < 0) fin_at = (long)plat_frame_count() + 30;
      if ((long)plat_frame_count() >= fin_at) {
        uint32_t fin[1] = {g_sel_menu};
        LOGI(TAG, "ZI_SELECT_LANG: finishing transition at frame %ld", (long)plat_frame_count());
        cpu_call(c, 0x14e7f4, 1, fin);
        g_sel_menu = 0;
      }
    }
    {
      /* ZI_CALL_AT_FRAME=<frame>:<hex> enters a guest function once at a frame. */
      static long call_frame = -2;
      static gaddr call_addr;
      if (call_frame == -2) {
        const char *e = getenv("ZI_CALL_AT_FRAME");
        if (e) {
          call_frame = strtol(e, (char **)&e, 0);
          if (*e == ':') e++;
          call_addr = (gaddr)strtoul(e, NULL, 0);
        } else {
          call_frame = -1;
        }
      }
      if (call_frame >= 0 && (long)frames == call_frame && call_addr) {
        LOGI(TAG, "frame %ld: calling guest %08x", call_frame, call_addr);
        uint32_t r = cpu_call(g_cpu, call_addr, 0, NULL);
        LOGI(TAG, "guest %08x returned %08x", call_addr, r);
        call_frame = -1;
      }
    }
    frames++;
    if (g_iosrt.cfg.max_frames && frames > (uint64_t)g_iosrt.cfg.max_frames) {
      LOGI(TAG, "frame budget reached (%llu), stopping", (unsigned long long)frames);
      break;
    }
    if (g_cpu && g_cpu->halted) break;
    if (fired == 0) {
      extern bool iosrt_fast_time(void);
      extern double g_iosrt_time_offset;
      if (iosrt_fast_time()) g_iosrt_time_offset += 0.001; /* keep the clock moving */
      else plat_sleep_ms(1);
    }
  }
  return 0;
}

static uint32_t uikit_nslog(Cpu *c, uint32_t fmt, uint32_t a1, uint32_t a2, uint32_t a3) {
  char buf[1024];
  host_cstr(fmt, buf, sizeof(buf));
  LOGI("NSLog", "%s", buf);
  (void)c; (void)a1; (void)a2; (void)a3;
  return 0;
}
static uint32_t uikit_nsclassfromstring(Cpu *c, uint32_t name, uint32_t a1, uint32_t a2, uint32_t a3) {
  char buf[256];
  host_cstr(name, buf, sizeof(buf));
  (void)c; (void)a1; (void)a2; (void)a3;
  return objc_class_named(buf);
}
static uint32_t uikit_searchpaths(Cpu *c, uint32_t dir, uint32_t domain, uint32_t expand,
                                  uint32_t a3) {
  (void)domain; (void)expand; (void)a3;
  HostArray *a = host_array_new(objc_class_named("NSArray"), 4, false);
  gaddr arr = h2g(g_guest_mem, a);
  char buf[1024];
  snprintf(buf, sizeof(buf), "%sDocuments", plat_data_root());
  host_array_add(arr, host_nsstring(buf));
  (void)c; (void)dir;
  return arr;
}

static void uikit_install_classes(void) {
  g_cls_uiview = objc_register_class("UIView", "NSObject", 0x24, m_uiview,
                                     (int)(sizeof(m_uiview) / sizeof(m_uiview[0])));
  g_cls_uiwindow = objc_register_class("UIWindow", "UIView", sizeof(HostWindow), m_uiwindow,
                                       (int)(sizeof(m_uiwindow) / sizeof(m_uiwindow[0])));
  objc_register_class_methods("UIWindow", m_uiwindow_class, 2);
  g_cls_uiapplication = objc_register_class("UIApplication", "NSObject", sizeof(HostApplication),
                                            m_uiapplication,
                                            (int)(sizeof(m_uiapplication) / sizeof(m_uiapplication[0])));
  objc_register_class_methods("UIApplication", m_uiapplication_class, 1);
  g_cls_uiviewcontroller = objc_register_class("UIViewController", "NSObject", 0x10,
                                               m_uiviewcontroller,
                                               (int)(sizeof(m_uiviewcontroller) / sizeof(m_uiviewcontroller[0])));
  objc_register_class_methods("UIViewController", m_uiviewcontroller_class, 1);
  g_cls_uiscreen = objc_register_class("UIScreen", "NSObject", 8, m_uiscreen,
                                       (int)(sizeof(m_uiscreen) / sizeof(m_uiscreen[0])));
  objc_register_class_methods("UIScreen", m_uiscreen_class, 1);
  g_cls_uidevice = objc_register_class("UIDevice", "NSObject", 8, m_uidevice,
                                       (int)(sizeof(m_uidevice) / sizeof(m_uidevice[0])));
  objc_register_class_methods("UIDevice", m_uidevice_class, 1);
  g_cls_uicolor = objc_register_class("UIColor", "NSObject", sizeof(HostColor), NULL, 0);
  objc_register_class_methods("UIColor", m_uicolor_class,
                              (int)(sizeof(m_uicolor_class) / sizeof(m_uicolor_class[0])));
  g_cls_uifont = objc_register_class("UIFont", "NSObject", sizeof(HostFont), m_uifont,
                                     (int)(sizeof(m_uifont) / sizeof(m_uifont[0])));
  objc_register_class_methods("UIFont", m_uifont_class,
                              (int)(sizeof(m_uifont_class) / sizeof(m_uifont_class[0])));
  g_cls_uiimage = objc_register_class("UIImage", "NSObject", sizeof(HostImage), m_uiimage,
                                      (int)(sizeof(m_uiimage) / sizeof(m_uiimage[0])));
  objc_register_class_methods("UIImage", m_uiimage_class,
                              (int)(sizeof(m_uiimage_class) / sizeof(m_uiimage_class[0])));
  g_cls_uilabel = objc_register_class("UILabel", "UIView", 0x40, m_uilabel,
                                      (int)(sizeof(m_uilabel) / sizeof(m_uilabel[0])));
  objc_register_class_methods("UILabel", m_uilabel_class, 1);
  g_cls_uibutton = objc_register_class("UIButton", "UIView", 0x40, m_uibutton,
                                       (int)(sizeof(m_uibutton) / sizeof(m_uibutton[0])));
  objc_register_class_methods("UIButton", m_uibutton_class, 1);
  g_cls_uiimageview = objc_register_class("UIImageView", "UIView", 0x30, m_uiimageview,
                                          (int)(sizeof(m_uiimageview) / sizeof(m_uiimageview[0])));
  objc_register_class_methods("UIImageView", m_uiimageview_class, 1);
  g_cls_uiactivityindicator = objc_register_class("UIActivityIndicatorView", "UIView", 0x30,
                                                  m_uiindicator,
                                                  (int)(sizeof(m_uiindicator) / sizeof(m_uiindicator[0])));
  objc_register_class_methods("UIActivityIndicatorView", m_uiindicator_class, 1);
  g_cls_uialertview = objc_register_class("UIAlertView", "NSObject", 0x20, m_uialert,
                                          (int)(sizeof(m_uialert) / sizeof(m_uialert[0])));
  objc_register_class_methods("UIAlertView", m_uialert_class, 1);
  g_cls_uiaccelerometer = objc_register_class("UIAccelerometer", "NSObject", 8, m_uiaccelerometer,
                                              (int)(sizeof(m_uiaccelerometer) / sizeof(m_uiaccelerometer[0])));
  objc_register_class_methods("UIAccelerometer", m_uiaccelerometer_class, 1);
  g_cls_nscoder = objc_register_class("NSCoder", "NSObject", 8, m_nscoder,
                                      (int)(sizeof(m_nscoder) / sizeof(m_nscoder[0])));
  objc_register_class_methods("NSCoder", m_nscoder_class, 1);
  ui_touch_init();
  g_cls_eaglcontext = objc_register_class("EAGLContext", "NSObject", sizeof(HostEaglContext),
                                          m_eaglcontext,
                                          (int)(sizeof(m_eaglcontext) / sizeof(m_eaglcontext[0])));
  objc_register_class_methods("EAGLContext", m_eaglcontext_class, 3);
  g_cls_eagllayer = objc_register_class("CAEAGLLayer", "NSObject", sizeof(HostEaglLayer), m_eagllayer,
                                        (int)(sizeof(m_eagllayer) / sizeof(m_eagllayer[0])));
  objc_register_class_methods("CAEAGLLayer", m_eagllayer_class, 1);

  /* Simple UIKit classes that only need to exist and behave like views. */
  static const char *generic_views[] = {
      "UIScrollView", "UITableView", "UITableViewCell", "UITextField", "UITextView",
      "UIWebView", "UINavigationController", "UITabBarController", "UIPopoverController",
      "UIImagePickerController", "UIViewController", "substView", "UIButton",
  };
  for (size_t i = 0; i < sizeof(generic_views) / sizeof(generic_views[0]); i++) {
    if (strcmp(generic_views[i], "UIViewController") == 0) continue;
    objc_register_class(generic_views[i], "UIView", 0x40, m_generic_view,
                        (int)(sizeof(m_generic_view) / sizeof(m_generic_view[0])));
  }
  /* UIViewController subclasses used by the game. */
  objc_register_class("UINavigationController", "UIViewController", 0x20, m_uiviewcontroller,
                      (int)(sizeof(m_uiviewcontroller) / sizeof(m_uiviewcontroller[0])));
  objc_register_class("UITabBarController", "UIViewController", 0x20, m_uiviewcontroller,
                      (int)(sizeof(m_uiviewcontroller) / sizeof(m_uiviewcontroller[0])));
  objc_register_class("UIImagePickerController", "UIViewController", 0x20, m_uiviewcontroller,
                      (int)(sizeof(m_uiviewcontroller) / sizeof(m_uiviewcontroller[0])));

  hle_register("UIApplicationMain", uiapplication_main);
  hle_register("NSLog", uikit_nslog);
  hle_register("NSClassFromString", uikit_nsclassfromstring);
  hle_register("NSSearchPathForDirectoriesInDomains", uikit_searchpaths);
  hle_register_data("kCFRunLoopDefaultMode", host_nsstring("kCFRunLoopDefaultMode"));
  hle_register_data("kEAGLColorFormatRGBA8", host_nsstring("kEAGLColorFormatRGBA8"));
  hle_register_data("kEAGLDrawablePropertyColorFormat", host_nsstring("kEAGLDrawablePropertyColorFormat"));
  hle_register_data("kEAGLDrawablePropertyRetainedBacking",
                    host_nsstring("kEAGLDrawablePropertyRetainedBacking"));
  LOGI(TAG, "UIKit classes registered");
}

void iosrt_register_uikit(void) { uikit_install_classes(); }

