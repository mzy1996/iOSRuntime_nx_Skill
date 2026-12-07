/**
 * @file objc.c
 * @brief Objective-C 2.0 runtime: guest class metadata, native classes and dispatch.
 *
 * The application is an Objective-C program, but it only needs a small part of
 * libobjc: sending messages, reading its own class metadata out of the loaded
 * image, and receiving native objects from Foundation/UIKit. This file
 * implements that, plus a metadata representation for native ("host") classes
 * so that guest code can treat them exactly like its own classes
 * (`[obj isKindOfClass:]`, `obj.class`, `class_getName`...).
 *
 * Dispatch is a *tail call*: when a selector resolves to an IMP inside the
 * guest image, objc_msgSend simply sets PC to that IMP and lets the method
 * return straight to its original caller, exactly like the real runtime. That
 * keeps the argument registers and stack frame untouched (no ABI copying).
 */
#include "iosrt/objc.h"
#include "iosrt/log.h"
#include "iosrt/mem.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "objc"
#define MAX_CLASSES 512
#define MAX_CACHE 4096
#define MAX_POOLS 32
#define MAX_POOL_OBJECTS 65536

/* Layout of the guest structures (32-bit Objective-C 2.0 ABI). */
#define CLS_ISA 0
#define CLS_SUPER 4
#define CLS_CACHE 8
#define CLS_VTABLE 12
#define CLS_DATA 16
#define CLS_SIZE 20

#define RO_FLAGS 0
#define RO_INSTANCE_START 4
#define RO_INSTANCE_SIZE 8
#define RO_IVAR_LAYOUT 12
#define RO_NAME 16
#define RO_METHODS 20
#define RO_PROTOCOLS 24
#define RO_IVARS 28
#define RO_WEAK_LAYOUT 32
#define RO_PROPERTIES 36
#define RO_SIZE 40

typedef struct ObjcClassEntry {
  char name[96];
  gaddr cls;
  gaddr meta;
  gaddr guest_ro;
  uint32_t instance_size;
  gaddr superclass;
  bool is_host;
  const ObjcMethod *methods;
  int nmethods;
  const ObjcMethod *class_methods;
  int nclass_methods;
  int version;
} ObjcClassEntry;

typedef struct DispatchEntry {
  gaddr cls;
  gaddr sel;
  gaddr guest_imp;
  HleFn host_fn;
  bool valid;
} DispatchEntry;

typedef struct ObjectEntry {
  gaddr ptr;
  uint32_t size;
  uint32_t refcount;
  bool alive;
} ObjectEntry;

extern Cpu *g_cpu;
extern GuestMem *g_guest_mem;

static ObjcClassEntry g_classes[MAX_CLASSES];
static int g_nclasses;
static DispatchEntry g_cache[MAX_CACHE];
static ObjectEntry *g_objects;
static int g_nobjects, g_object_cap;
static gaddr g_class_table[64]; /* guest classlist cache */
static int g_nclass_table;
static int g_dispatch_version = 1;
static uint64_t g_msgs, g_misses;
static gaddr g_empty_cache;
static gaddr g_empty_vtable;

/* Autorelease pools. */
static int g_pool_objects[MAX_POOL_OBJECTS];
static int g_pool_used;
static int g_pool_mark[MAX_POOLS];
static int g_pool_depth;

static inline uint32_t rd32(gaddr addr) {
  return g_guest_mem ? *(uint32_t *)(g_guest_mem->arena + addr) : 0;
}
static inline void wr32(gaddr addr, uint32_t value) {
  if (g_guest_mem) *(uint32_t *)(g_guest_mem->arena + addr) = value;
}

static const char *guest_str(gaddr addr) {
  if (!addr || !g_guest_mem || addr >= g_guest_mem->size) return NULL;
  return (const char *)(g_guest_mem->arena + addr);
}

/* ------------------------------------------------------------------------- */
/* Class table                                                                */
/* ------------------------------------------------------------------------- */

static ObjcClassEntry *find_class_entry(const char *name) {
  for (int i = 0; i < g_nclasses; i++)
    if (strcmp(g_classes[i].name, name) == 0) return &g_classes[i];
  return NULL;
}

static ObjcClassEntry *entry_for(gaddr cls) {
  if (!cls) return NULL;
  for (int i = 0; i < g_nclasses; i++)
    if (g_classes[i].cls == cls || g_classes[i].meta == cls) return &g_classes[i];
  return NULL;
}

static uint32_t class_instance_size(gaddr cls) {
  ObjcClassEntry *e = entry_for(cls);
  if (!e) return 4;
  if (e->guest_ro) return rd32(e->guest_ro + RO_INSTANCE_SIZE);
  return e->instance_size;
}

/* Create the guest metadata for a native class. */
static void build_host_class_metadata(ObjcClassEntry *e, gaddr super_cls, gaddr super_meta) {
  gaddr name = gmem_strdup(g_guest_mem, e->name);
  gaddr ro = gmem_calloc(g_guest_mem, 1, RO_SIZE);
  wr32(ro + RO_INSTANCE_START, 4);
  wr32(ro + RO_INSTANCE_SIZE, e->instance_size ? e->instance_size : 8);
  wr32(ro + RO_NAME, name);

  gaddr cls = gmem_calloc(g_guest_mem, 1, CLS_SIZE);
  gaddr meta = gmem_calloc(g_guest_mem, 1, CLS_SIZE);
  wr32(cls + CLS_ISA, meta);
  wr32(cls + CLS_SUPER, super_cls);
  wr32(cls + CLS_DATA, ro);
  wr32(meta + CLS_ISA, super_meta ? super_meta : meta);
  wr32(meta + CLS_SUPER, super_meta ? super_meta : 0);
  wr32(meta + CLS_DATA, ro);
  e->cls = cls;
  e->meta = meta;
  e->guest_ro = 0;
  e->superclass = super_cls;
  e->is_host = true;
  g_dispatch_version++;
}

gaddr objc_register_class(const char *name, const char *super_name, uint32_t instance_size,
                          const ObjcMethod *methods, int nmethods) {
  ObjcClassEntry *existing = find_class_entry(name);
  if (existing) {
    existing->methods = methods;
    existing->nmethods = nmethods;
    if (instance_size > existing->instance_size) existing->instance_size = instance_size;
    return existing->cls;
  }
  if (g_nclasses >= MAX_CLASSES) return 0;
  ObjcClassEntry *e = &g_classes[g_nclasses];
  memset(e, 0, sizeof(*e));
  snprintf(e->name, sizeof(e->name), "%s", name);
  e->instance_size = instance_size ? instance_size : 8;
  e->methods = methods;
  e->nmethods = nmethods;
  g_nclasses++;

  gaddr super_cls = 0, super_meta = 0;
  if (super_name && *super_name) {
    super_cls = objc_class_named(super_name);
    if (super_cls) super_meta = objc_metaclass(super_cls);
  }
  build_host_class_metadata(e, super_cls, super_meta);
  return e->cls;
}

void objc_register_class_methods(const char *name, const ObjcMethod *methods, int nmethods) {
  ObjcClassEntry *e = find_class_entry(name);
  if (!e) return;
  e->class_methods = methods;
  e->nclass_methods = nmethods;
  g_dispatch_version++;
}

gaddr objc_class_named(const char *name) {
  if (!name) return 0;
  /* Strip the "ClassName" spelling used by classrefs. */
  ObjcClassEntry *e = find_class_entry(name);
  if (e) return e->cls;
  /* A class defined in the image but not yet registered (objc_scan_image has
   * not run): build its entry by scanning the class list now. */
  if (g_nclass_table) {
    for (int i = 0; i < g_nclass_table; i++) {
      gaddr cls = g_class_table[i];
      gaddr ro = rd32(cls + CLS_DATA) & ~3u;
      const char *cname = guest_str(rd32(ro + RO_NAME));
      if (cname && strcmp(cname, name) == 0) {
        if (g_nclasses >= MAX_CLASSES) return 0;
        ObjcClassEntry *ne = &g_classes[g_nclasses];
        memset(ne, 0, sizeof(*ne));
        snprintf(ne->name, sizeof(ne->name), "%s", cname);
        ne->cls = cls;
        ne->meta = rd32(cls + CLS_ISA);
        ne->guest_ro = ro;
        ne->instance_size = rd32(ro + RO_INSTANCE_SIZE);
        ne->superclass = rd32(cls + CLS_SUPER);
        g_nclasses++;
        return cls;
      }
    }
  }
  /* Unknown framework class: create a placeholder so binds succeed and
   * unknown selectors degrade to nil instead of crashing. */
  {
    static const ObjcMethod none[1] = {{0, 0}};
    LOGD(TAG, "creating placeholder class %s", name);
    return objc_register_class(name, "NSObject", 8, none, 0);
  }
}

gaddr objc_metaclass(gaddr cls) {
  ObjcClassEntry *e = entry_for(cls);
  if (e) return e->meta;
  return cls ? rd32(cls + CLS_ISA) : 0;
}

gaddr objc_superclass(gaddr cls) {
  return cls ? rd32(cls + CLS_SUPER) : 0;
}

const char *objc_class_name(gaddr cls) {
  ObjcClassEntry *e = entry_for(cls);
  if (e) return e->name;
  if (!cls) return "nil";
  gaddr ro = rd32(cls + CLS_DATA) & ~3u;
  const char *n = guest_str(rd32(ro + RO_NAME));
  return n ? n : "?";
}

bool objc_is_kind_of(gaddr cls, const char *name) {
  while (cls) {
    if (strcmp(objc_class_name(cls), name) == 0) return true;
    ObjcClassEntry *e = entry_for(cls);
    if (e && e->is_host) return objc_is_kind_of(e->superclass, name);
    cls = rd32(cls + CLS_SUPER);
    if (cls && (cls & 3)) break;
  }
  return false;
}

/* ------------------------------------------------------------------------- */
/* Selectors                                                                  */
/* ------------------------------------------------------------------------- */

gaddr objc_selector(const char *name) {
  return gmem_strdup(g_guest_mem, name ? name : "");
}

const char *objc_selector_name(gaddr sel) {
  const char *s = guest_str(sel);
  return s ? s : "?";
}

/* ------------------------------------------------------------------------- */
/* Objects and reference counting                                             */
/* ------------------------------------------------------------------------- */

static ObjectEntry *object_entry(gaddr ptr) {
  for (int i = 0; i < g_nobjects; i++)
    if (g_objects[i].alive && g_objects[i].ptr == ptr) return &g_objects[i];
  return NULL;
}

static void object_track(gaddr ptr, uint32_t size) {
  if (g_nobjects == g_object_cap) {
    int cap = g_object_cap ? g_object_cap * 2 : 1024;
    ObjectEntry *n = (ObjectEntry *)realloc(g_objects, (size_t)cap * sizeof(ObjectEntry));
    if (!n) return;
    g_objects = n;
    g_object_cap = cap;
  }
  g_objects[g_nobjects].ptr = ptr;
  g_objects[g_nobjects].size = size;
  g_objects[g_nobjects].refcount = 1;
  g_objects[g_nobjects].alive = true;
  g_nobjects++;
}

static void object_untrack(gaddr ptr) {
  ObjectEntry *e = object_entry(ptr);
  if (e) e->alive = false;
}

gaddr objc_new_object(gaddr cls, uint32_t extra_bytes) {
  uint32_t size = class_instance_size(cls);
  if (size < 4) size = 4;
  gaddr p = gmem_calloc(g_guest_mem, 1, size + extra_bytes);
  if (!p) {
    LOGE(TAG, "out of memory allocating %s", objc_class_name(cls));
    return 0;
  }
  wr32(p, cls);
  object_track(p, size + extra_bytes);
  return p;
}

void objc_retain(gaddr obj) {
  if (!obj) return;
  ObjectEntry *e = object_entry(obj);
  if (e) {
    e->refcount++;
    return;
  }
  /* Guest-created object not tracked by us: leave it alone. */
}

void objc_release(gaddr obj) {
  if (!obj) return;
  ObjectEntry *e = object_entry(obj);
  if (!e) return;
  if (e->refcount > 1) {
    e->refcount--;
    return;
  }
  e->refcount = 0;
  e->alive = false;
  /* ZI_KEEP_OBJECTS: leave the storage allocated.  Ports routinely over-release
   * (our retain/release bookkeeping is an approximation), and a freed object that
   * the guest still uses shows up as a bogus class pointer and a crash in the
   * dispatcher.  Leaking is the safer failure mode. */
  {
    /* Default: keep the storage.  Ports routinely over-release (our
     * retain/release bookkeeping is an approximation), and a freed object the
     * guest still uses shows up as a bogus class pointer and a hard crash in the
     * dispatcher.  Set ZI_KEEP_OBJECTS=0 to restore strict freeing. */
    {
      const char *v = getenv("ZI_KEEP_OBJECTS");
      if (!v || !(v[0] == '0' && v[1] == 0)) return;
    }
  }
  gmem_free(g_guest_mem, obj);
}

uint32_t objc_refcount(gaddr obj) {
  ObjectEntry *e = object_entry(obj);
  return e ? e->refcount : 0;
}

void objc_autorelease(gaddr obj) {
  if (!obj) return;
  if (g_pool_depth <= 0) return; /* no pool: leak, as the real runtime warns */
  if (g_pool_used < MAX_POOL_OBJECTS) g_pool_objects[g_pool_used++] = (int)obj;
}

void objc_pool_push(void) {
  if (g_pool_depth < MAX_POOLS) g_pool_mark[g_pool_depth] = g_pool_used;
  g_pool_depth++;
}

void objc_pool_pop(void) {
  if (g_pool_depth <= 0) return;
  g_pool_depth--;
  int mark = g_pool_depth < MAX_POOLS ? g_pool_mark[g_pool_depth] : 0;
  for (int i = g_pool_used - 1; i >= mark; i--) objc_release((gaddr)g_pool_objects[i]);
  g_pool_used = mark < 0 ? 0 : mark;
}

/* ------------------------------------------------------------------------- */
/* Method dispatch                                                            */
/* ------------------------------------------------------------------------- */

static bool method_list_lookup(gaddr list, const char *sel, gaddr *imp_out, int *nargs_out) {
  if (!list) return false;
  uint32_t count = rd32(list + 4);
  uint32_t entsize = rd32(list) & 0xFFFCu;
  if (entsize != 12) return false; /* relative method lists are not emitted for this ABI */
  if (count > 4096) return false;
  for (uint32_t i = 0; i < count; i++) {
    gaddr ent = list + 8 + i * 12;
    const char *name = guest_str(rd32(ent));
    if (!name || strcmp(name, sel) != 0) continue;
    *imp_out = rd32(ent + 8);
    /* Argument count from the type encoding (offsets are in bytes). */
    const char *types = guest_str(rd32(ent + 4));
    int nargs = 2;
    if (types) {
      int last_offset = 0;
      for (const char *p = types; *p; p++) {
        if ((*p >= '0' && *p <= '9') && (p == types || p[-1] == 0)) {
          last_offset = atoi(p);
        }
      }
      (void)last_offset;
      /* Count type specifiers after the return type: each '@','i','f','c','B','*'
       * is 4 bytes; 'd'/'q' are 8. Large structs are passed by reference. */
      int count_args = 0;
      const char *p = types;
      if (*p) p++; /* skip return type specifier */
      while (*p) {
        unsigned char ch = (unsigned char)*p;
        if (ch >= '0' && ch <= '9') { p++; continue; }
        if (ch == '{') { while (*p && *p != '}') p++; if (*p) p++; count_args++; continue; }
        if (ch == '^' || ch == '@' || ch == 'i' || ch == 'I' || ch == 'f' || ch == 'c' ||
            ch == 'C' || ch == 's' || ch == 'S' || ch == 'B' || ch == '*' || ch == '#') {
          count_args++;
          p++;
          continue;
        }
        if (ch == 'd' || ch == 'q' || ch == 'Q') {
          count_args += 2;
          p++;
          continue;
        }
        p++;
      }
      nargs = count_args;
    }
    if (nargs_out) *nargs_out = nargs;
    return true;
  }
  return false;
}

static bool host_lookup(const ObjcMethod *methods, int n, const char *sel, HleFn *fn) {
  for (int i = 0; i < n; i++) {
    if (methods[i].sel && strcmp(methods[i].sel, sel) == 0) {
      *fn = methods[i].fn;
      return true;
    }
  }
  return false;
}

typedef struct Resolved {
  gaddr guest_imp;
  HleFn host_fn;
  int nargs;
  bool found;
} Resolved;

static void resolve_method(gaddr cls, const char *sel, Resolved *out) {
  memset(out, 0, sizeof(*out));
  int guard = 0;
  while (cls && guard++ < 64) {
    ObjcClassEntry *e = entry_for(cls);
    if (e && e->is_host) {
      bool lookup_meta = (cls == e->meta);
      if (lookup_meta) {
        if (host_lookup(e->class_methods, e->nclass_methods, sel, &out->host_fn)) {
          out->found = true;
          return;
        }
        cls = e->superclass ? objc_metaclass(e->superclass) : 0;
        continue;
      }
      if (host_lookup(e->methods, e->nmethods, sel, &out->host_fn)) {
        out->found = true;
        return;
      }
      cls = e->superclass;
      continue;
    }
    /* Class defined by the guest image. */
    gaddr meta = e ? e->meta : 0;
    bool is_meta = meta && cls == meta;
    gaddr ro = rd32(cls + CLS_DATA) & ~3u;
    gaddr methods = rd32(ro + RO_METHODS);
    gaddr imp = 0;
    int nargs = 2;
    if (method_list_lookup(methods, sel, &imp, &nargs)) {
      out->guest_imp = imp;
      out->nargs = nargs;
      out->found = true;
      return;
    }
    (void)is_meta;
    cls = rd32(cls + CLS_SUPER);
    if (cls && (cls & 3)) break;
  }
}

static uint32_t dispatch_hash(gaddr cls, const char *sel) {
  uint32_t h = 2166136261u;
  h ^= cls;
  h *= 16777619u;
  while (*sel) {
    h ^= (unsigned char)*sel++;
    h *= 16777619u;
  }
  return h;
}

static bool lookup_dispatch(gaddr cls, const char *sel, Resolved *out) {
  uint32_t h = dispatch_hash(cls, sel) & (MAX_CACHE - 1);
  DispatchEntry *ce = &g_cache[h];
  if (ce->valid && ce->cls == cls && ce->sel == (gaddr)(uintptr_t)sel) {
    out->guest_imp = ce->guest_imp;
    out->host_fn = ce->host_fn;
    out->nargs = 2;
    out->found = true;
    return true;
  }
  resolve_method(cls, sel, out);
  if (out->found) {
    ce->valid = true;
    ce->cls = cls;
    ce->sel = (gaddr)(uintptr_t)sel;
    ce->guest_imp = out->guest_imp;
    ce->host_fn = out->host_fn;
  }
  return out->found;
}

/* ------------------------------------------------------------------------- */
/* objc_msgSend                                                               */
/* ------------------------------------------------------------------------- */

/* ZI_TRACE_OBJC_RING: keep the last N dispatched messages in a ring and refresh
 * a file every RING_FLUSH messages, so the file always holds what the game was
 * doing shortly before it died (the first-N trace is useless for that). */
#define RING_N 64
#define RING_FLUSH 4
static char g_ring_cls[RING_N][48];
static char g_ring_sel[RING_N][64];
static unsigned g_ring_pos, g_ring_count;
static int g_ring_mode = -1;

static void ring_add(const char *cls, const char *sel) {
  unsigned i = g_ring_pos % RING_N;
  snprintf(g_ring_cls[i], sizeof(g_ring_cls[i]), "%s", cls ? cls : "?");
  snprintf(g_ring_sel[i], sizeof(g_ring_sel[i]), "%s", sel ? sel : "?");
  g_ring_pos++;
  if (g_ring_count < RING_N) g_ring_count++;
  if ((g_ring_pos % RING_FLUSH) != 0) return;
  FILE *f = fopen("work/objc_tail.txt", "w");
  if (!f) return;
  unsigned start = g_ring_pos > g_ring_count ? g_ring_pos - g_ring_count : 0;
  for (unsigned k = 0; k < g_ring_count; k++) {
    unsigned idx = (start + k) % RING_N;
    fprintf(f, "-> -[%s %s]\n", g_ring_cls[idx], g_ring_sel[idx]);
  }
  fclose(f);
}

uint32_t objc_msgSend(Cpu *cpu, uint32_t recv, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)a2;
  (void)a3;
  g_msgs++;
  if (!recv) return 0;
  const char *selname = objc_selector_name(sel);
  {
    static int trace = -1;
    if (trace < 0) trace = getenv("ZI_TRACE_OBJC") ? 1 : 0;
    if (trace && g_msgs < 400)
      LOGD("objc", "-> -[%s %s]", objc_class_name(rd32(recv)), selname);
  }
  gaddr cls = rd32(recv);
  if (g_ring_mode < 0) g_ring_mode = getenv("ZI_TRACE_OBJC_RING") ? 1 : 0;
  if (g_ring_mode) ring_add(objc_class_name(cls), selname);
  Resolved r;
  if (!lookup_dispatch(cls, selname, &r)) {
    /* Guest UIView subclasses (the iPhone build's EAGLView) may not implement
     * `layer`; answer with the port's shared CALayer stand-in instead of nil. */
    extern bool g_image_legacy;
    /* Guest view-controller subclasses do not inherit from our host
     * UIViewController stand-in, so selectors we only register there are never
     * found.  Answer the harmless movie-presentation/dismissal ones here. */
    if (!strcmp(selname, "stringByReplacingOccurrencesOfString:withString:")) {
      /* Only safe for objects we actually own: a guest string's layout is not
       * ours, and dereferencing it as a HostString is what crashed the run. */
      static int noop = -1;
      if (noop < 0) noop = getenv("ZI_SAFE_STRING") ? 1 : 0;
      {
        /* Step-by-step trace: tells us whether the fault is inside this call or
         * in the guest code right after it returns. */
        static int st = -1;
        if (st < 0) st = getenv("ZI_TRACE_STRREPL") ? 1 : 0;
        if (st) {
          LOGW("objc", "strrepl enter recv=%08x target=%08x repl=%08x", recv, a2, a3);
          fflush(NULL);
        }
      }
      /* The receiver may be a guest pointer we cannot read; dereferencing it was
       * what took the process down.  Validate before touching it. */
      if (!g_guest_mem || !gmem_valid(g_guest_mem, recv, 4)) return recv;
      const char *cn = objc_class_name(*(const uint32_t *)g2h(g_guest_mem, recv));
      if (!noop && cn && cn[0] && cn[0] != '?') {
        extern uint32_t fnd_string_replacing(Cpu *, uint32_t, uint32_t, uint32_t, uint32_t);
        return fnd_string_replacing(cpu, recv, sel, a2, a3);
      }
      LOGW("objc", "strrepl guest-object passthrough recv=%08x", recv);
      return recv; /* approximate: no replacement */
    }
    if (!strcmp(selname, "dismissMoviePlayerViewControllerAnimated") ||
        !strcmp(selname, "presentMoviePlayerViewControllerAnimated:") ||
        !strcmp(selname, "dismissModalViewControllerAnimated:")) {
      return 0;
    }
    if (!strcmp(selname, "layer") && g_image_legacy && !getenv("ZI_NO_LAYER_FB")) {
      extern gaddr uikit_shared_layer(void);
      return (uint32_t)uikit_shared_layer();
    }
    g_misses++;
    if (g_misses < 200 || (g_misses % 500) == 0) {
      LOGW(TAG, "unrecognized selector -[%s %s] (recv %08x)", objc_class_name(cls), selname, recv);
      if (!strcmp(selname, "initWithFormat:"))
        LOGW(TAG, "  format string: '%s'", guest_str(a2) ? guest_str(a2) : "?");
      if (!strcmp(selname, "detachNewThreadSelector:toTarget:withObject:"))
        LOGW(TAG, "  thread selector: %s", objc_selector_name(a2));
    }
    return 0;
  }
  if (r.guest_imp) {
    cpu->r[15] = r.guest_imp & ~1u;
    if (r.guest_imp & 1) cpu->cpsr |= CPSR_T;
    else cpu->cpsr &= ~CPSR_T;
    cpu->tail_call = true;
    return 0;
  }
  return r.host_fn ? r.host_fn(cpu, recv, sel, a2, a3) : 0;
}

uint32_t objc_msgSendSuper2(Cpu *cpu, uint32_t super_ptr, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)a2;
  (void)a3;
  if (!super_ptr) return 0;
  gaddr self = rd32(super_ptr);
  gaddr cls = rd32(super_ptr + 4); /* the class the method belongs to */
  gaddr super_cls = cls ? rd32(cls + CLS_SUPER) : 0;
  const char *selname = objc_selector_name(sel);
  Resolved r;
  if (!lookup_dispatch(super_cls, selname, &r)) {
    g_misses++;
    LOGW(TAG, "unrecognized super selector -[%s %s]", objc_class_name(super_cls), selname);
    return 0;
  }
  cpu->r[0] = self;
  if (r.guest_imp) {
    cpu->r[15] = r.guest_imp & ~1u;
    if (r.guest_imp & 1) cpu->cpsr |= CPSR_T;
    else cpu->cpsr &= ~CPSR_T;
    cpu->tail_call = true;
    return 0;
  }
  return r.host_fn ? r.host_fn(cpu, self, sel, a2, a3) : 0;
}

/* True while a stret selector is dispatched to a host method: the method must
 * write its struct return value to the buffer passed in r0 instead of r0..r3. */
bool g_objc_stret_call = false;

uint32_t objc_msgSend_stret(Cpu *cpu, uint32_t ret, uint32_t recv, uint32_t sel, uint32_t a2) {
  (void)ret;
  (void)a2;
  if (!recv) return 0;
  const char *selname = objc_selector_name(sel);
  {
    static int trace = -1;
    if (trace < 0) trace = getenv("ZI_TRACE_OBJC") ? 1 : 0;
    if (trace) LOGD("objc", "-> (stret) -[%s %s] lr=%08x", objc_class_name(rd32(recv)), selname, cpu->r[14]);
  }
  gaddr cls = rd32(recv);
  Resolved r;
  if (!lookup_dispatch(cls, selname, &r)) {
    g_misses++;
    LOGW(TAG, "unrecognized stret selector -[%s %s]", objc_class_name(cls), selname);
    return 0;
  }
  if (r.guest_imp) {
    /* Registers already hold (buffer, self, _cmd, ...): tail call directly. */
    cpu->r[15] = r.guest_imp & ~1u;
    if (r.guest_imp & 1) cpu->cpsr |= CPSR_T;
    else cpu->cpsr &= ~CPSR_T;
    cpu->tail_call = true;
    return 0;
  }
  if (r.host_fn) {
    g_objc_stret_call = true;
    uint32_t result = r.host_fn(cpu, recv, sel, cpu->r[3], 0);
    g_objc_stret_call = false;
    return result;
  }
  return 0;
}

/* Synchronous method invocation from native code: unlike objc_msgSend (which
 * tail-calls into the guest), this runs the method to completion and returns
 * its result, so the caller can continue on the native side. */
uint32_t objc_call(Cpu *cpu, gaddr recv, gaddr sel, int nargs, const uint32_t *args) {
  if (!recv) return 0;
  const char *selname = objc_selector_name(sel);
  gaddr cls = rd32(recv);
  Resolved r;
  if (!lookup_dispatch(cls, selname, &r)) {
    g_misses++;
    LOGW(TAG, "unrecognized selector (sync) -[%s %s]", objc_class_name(cls), selname);
    return 0;
  }
  if (r.guest_imp) {
    uint32_t full[16];
    int n = nargs + 2;
    if (n > 16) n = 16;
    full[0] = recv;
    full[1] = sel;
    for (int i = 2; i < n; i++) full[i] = args ? args[i - 2] : 0;
    return cpu_call(cpu, r.guest_imp, n, full);
  }
  if (!r.host_fn) return 0;
  /* Host methods read arguments 0..3 from registers and 4+ from the guest
   * stack; reproduce that layout before invoking. */
  uint32_t saved[16];
  memcpy(saved, cpu->r, sizeof(saved));
  cpu->r[0] = recv;
  cpu->r[1] = sel;
  cpu->r[2] = nargs > 0 && args ? args[0] : 0;
  cpu->r[3] = nargs > 1 && args ? args[1] : 0;
  int stack_args = nargs > 2 ? nargs - 2 : 0;
  gaddr sp = cpu->r[13];
  if (stack_args) {
    sp -= (gaddr)stack_args * 4;
    sp &= ~7u;
    for (int i = 0; i < stack_args; i++) *(uint32_t *)(g_guest_mem->arena + sp + i * 4) = args[2 + i];
  }
  cpu->r[13] = sp;
  uint32_t result = r.host_fn(cpu, recv, sel, cpu->r[2], cpu->r[3]);
  memcpy(cpu->r, saved, sizeof(saved));
  cpu->r[0] = result;
  return result;
}

static uint32_t hle_objc_setProperty(Cpu *cpu, uint32_t self, uint32_t cmd, uint32_t offset,
                                     uint32_t new_value) {
  (void)cmd;
  if (!self) return 0;
  gaddr addr = self + offset;
  uint32_t old = rd32(addr);
  if (new_value) objc_retain(new_value);
  wr32(addr, new_value);
  if (old) objc_release(old);
  (void)cpu;
  return 0;
}

static uint32_t hle_objc_begin_catch(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu; (void)a1; (void)a2; (void)a3;
  LOGW(TAG, "Objective-C exception caught (object %08x)", a0);
  return a0;
}
static uint32_t hle_objc_end_catch(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu; (void)a0; (void)a1; (void)a2; (void)a3;
  return 0;
}
static uint32_t hle_objc_enumeration_mutation(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2,
                                             uint32_t a3) {
  (void)cpu; (void)a0; (void)a1; (void)a2; (void)a3;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Image metadata                                                             */
/* ------------------------------------------------------------------------- */


void objc_set_class_list(const gaddr *classes, int count) {
  g_nclass_table = count > 64 ? 64 : count;
  for (int i = 0; i < g_nclass_table; i++) g_class_table[i] = classes[i];
  for (int i = 0; i < g_nclass_table; i++) {
    gaddr cls = g_class_table[i];
    gaddr ro = rd32(cls + CLS_DATA) & ~3u;
    const char *name = guest_str(rd32(ro + RO_NAME));
    if (!name) continue;
    if (find_class_entry(name)) continue;
    if (g_nclasses >= MAX_CLASSES) break;
    ObjcClassEntry *e = &g_classes[g_nclasses];
    memset(e, 0, sizeof(*e));
    snprintf(e->name, sizeof(e->name), "%s", name);
    e->cls = cls;
    e->meta = rd32(cls + CLS_ISA);
    e->guest_ro = ro;
    e->instance_size = rd32(ro + RO_INSTANCE_SIZE);
    e->superclass = 0; /* resolved lazily through the class_t super field */
    g_nclasses++;
  }
  LOGI(TAG, "%d classes from the image (%d known total)", g_nclass_table, g_nclasses);
}

/* ZI_DUMP_CLASS=<name>: print one guest class's method table (diagnostic). */
void objc_dump_class_methods(const char *name) {
  ObjcClassEntry *e = find_class_entry(name);
  if (!e) {
    LOGI(TAG, "class %s not registered", name);
    return;
  }
  LOGI(TAG, "class %s cls=%08x ro=%08x instance=%u", e->name, e->cls, e->guest_ro,
       e->instance_size);
  gaddr cls = e->cls;
  for (int guard = 0; cls && guard < 16; guard++) {
    gaddr ro = rd32(cls + CLS_DATA) & ~3u;
    gaddr list = rd32(ro + RO_METHODS);
    uint32_t count = list ? rd32(list + 4) : 0;
    uint32_t entsize = list ? (rd32(list) & 0xFFFCu) : 0;
    if (list && entsize == 12 && count < 4096) {
      for (uint32_t i = 0; i < count; i++) {
        gaddr ent = list + 8 + i * 12;
        const char *sel = guest_str(rd32(ent));
        LOGI(TAG, "  -[%s %s] imp=%08x", e->name, sel ? sel : "?", rd32(ent + 8));
      }
    }
    cls = rd32(cls + CLS_SUPER);
  }
}

/* ------------------------------------------------------------------------- */
/* Initialisation                                                             */
/* ------------------------------------------------------------------------- */

void objc_init(Cpu *cpu) {
  (void)cpu;
  g_nclasses = 0;
  g_nobjects = 0;
  g_pool_used = 0;
  g_pool_depth = 0;
  memset(g_cache, 0, sizeof(g_cache));
  g_empty_cache = gmem_calloc(g_guest_mem, 1, 256);
  g_empty_vtable = gmem_calloc(g_guest_mem, 1, 256);

  /* Foundation/UIKit register their classes through this hook. */
  extern void iosrt_register_foundation(void);
  extern void iosrt_register_uikit(void);
  extern void iosrt_register_coregraphics(void);
  extern void iosrt_register_media(void);
  iosrt_register_foundation();
  iosrt_register_uikit();
  iosrt_register_coregraphics();
  iosrt_register_media();

  hle_register("objc_msgSend", objc_msgSend);
  hle_register("objc_msgSendSuper2", objc_msgSendSuper2);
  hle_register("objc_msgSend_stret", objc_msgSend_stret);
  hle_register("objc_setProperty", hle_objc_setProperty);
  hle_register("objc_begin_catch", hle_objc_begin_catch);
  hle_register("objc_end_catch", hle_objc_end_catch);
  hle_register("objc_enumerationMutation", hle_objc_enumeration_mutation);
  hle_register_data("objc_empty_cache", g_empty_cache);
  hle_register_data("objc_empty_vtable", g_empty_vtable);
  hle_register_data("OBJC_EHTYPE_id", objc_class_named("NSObject"));

  LOGI(TAG, "%d native classes registered", g_nclasses);
}

void objc_print_stats(void) {
  LOGI(TAG, "messages dispatched: %llu, unresolved selectors: %llu",
       (unsigned long long)g_msgs, (unsigned long long)g_misses);
  LOGI(TAG, "classes: %d, live objects: %d", g_nclasses, g_nobjects);
}


/* Does `obj` (or a superclass) implement `sel`? Used by the UIKit input
 * dispatcher to find the responder that handles a touch. */
bool objc_responds(gaddr obj, gaddr sel) {
  const char *name;
  Resolved r;
  if (!obj || !sel) return false;
  name = objc_selector_name(sel);
  if (!name) return false;
  return lookup_dispatch(rd32(obj), name, &r);
}
