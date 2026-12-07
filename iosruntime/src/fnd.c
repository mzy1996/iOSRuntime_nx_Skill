/**
 * @file fnd.c
 * @brief Foundation, CoreFoundation and CoreGraphics primitives.
 *
 * Native implementations of the Foundation classes the application messages:
 * strings, arrays, dictionaries, data, numbers, dates, URLs, files, bundles,
 * timers, notifications and the run loop. Objects live in guest memory with the
 * layouts declared in host.h so guest code can treat them like real objects.
 *
 * Constant strings (@"...") use the CoreFoundation layout
 * { isa, flags, char *cstr, length } and are represented by a dedicated
 * "NSConstantString" class whose methods read that layout directly.
 */
#include "iosrt/host.h"
#include "iosrt/log.h"
#include "iosrt/platform.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TAG "fnd"

extern GuestMem *g_guest_mem;
extern Cpu *g_cpu;

/* Class objects (set during registration). */
static gaddr g_cls_nsobject, g_cls_nsstring, g_cls_nsmutablestring, g_cls_nsarray;
static gaddr g_cls_nsmutablearray, g_cls_nsdictionary, g_cls_nsmutabledictionary;
static gaddr g_cls_nsdata, g_cls_nsmutabledata, g_cls_nsnumber, g_cls_nsdate;
static gaddr g_cls_nsurl, g_cls_nsurlrequest, g_cls_nsmutableurlrequest;
static gaddr g_cls_nsurlconnection, g_cls_nserror, g_cls_nsfilemanager, g_cls_nsbundle;
static gaddr g_cls_nsnotificationcenter, g_cls_nstimer, g_cls_nsrunloop, g_cls_nsthread;
static gaddr g_cls_nsautoreleasepool, g_cls_nsuserdefaults, g_cls_nscharacterset;
static gaddr g_cls_nspredicate, g_cls_nsscanner, g_cls_nsindexpath, g_cls_nsdateformatter;
static gaddr g_cls_nsfilehandle, g_cls_nsassertionhandler, g_cls_nslocale;
static gaddr g_cls_nsconstantstring;

/* ------------------------------------------------------------------------- */
/* Generic helpers                                                            */
/* ------------------------------------------------------------------------- */

#define SELF(t, obj) ((t *)g2h(g_guest_mem, (gaddr)(obj)))
#define STR_SELF(obj) ((HostString *)g2h(g_guest_mem, (gaddr)(obj)))

static inline bool is_const_string(gaddr obj) {
  return obj && g_cls_nsconstantstring && *(uint32_t *)g2h(g_guest_mem, obj) == g_cls_nsconstantstring;
}
static inline bool is_host_string(gaddr obj) {
  if (!obj) return false;
  gaddr isa = *(uint32_t *)g2h(g_guest_mem, obj);
  return isa == g_cls_nsstring || isa == g_cls_nsmutablestring;
}

/* Characters and length of any string object (host string or CF constant). */
static const char *string_data(gaddr obj, uint32_t *len_out) {
  if (!obj) {
    if (len_out) *len_out = 0;
    return "";
  }
  if (is_const_string(obj)) {
    gaddr chars = *(uint32_t *)(g_guest_mem->arena + obj + 8);
    if (len_out) *len_out = *(uint32_t *)(g_guest_mem->arena + obj + 12);
    const char *p = (const char *)g2h(g_guest_mem, chars);
    return p ? p : "";
  }
  HostString *s = STR_SELF(obj);
  if (!s->utf8) {
    if (len_out) *len_out = 0;
    return "";
  }
  if (len_out) *len_out = s->length;
  const char *p = (const char *)g2h(g_guest_mem, s->utf8);
  return p ? p : "";
}

static gaddr cstring_obj(const char *utf8) {
  return objc_new_object(g_cls_nsstring, 0) ? 0 : 0; /* replaced below */
}

/* ------------------------------------------------------------------------- */
/* host_* helpers (shared with uikit.c)                                       */
/* ------------------------------------------------------------------------- */

HostString *host_string_new(gaddr cls, const char *utf8) {
  if (!utf8) utf8 = "";
  return host_string_new_len(cls, utf8, (uint32_t)strlen(utf8));
}

HostString *host_string_new_len(gaddr cls, const char *utf8, uint32_t byte_len) {
  gaddr obj = objc_new_object(cls ? cls : g_cls_nsstring, sizeof(HostString) - sizeof(HostObj));
  if (!obj) return NULL;
  HostString *s = STR_SELF(obj);
  s->utf8 = gmem_alloc(g_guest_mem, byte_len + 1);
  if (!s->utf8) return NULL;
  memcpy(g2h(g_guest_mem, s->utf8), utf8, byte_len);
  *(char *)g2h(g_guest_mem, s->utf8 + byte_len) = 0;
  /* Count UTF-16 code units (approximation: count non-continuation bytes). */
  uint32_t units = 0;
  for (uint32_t i = 0; i < byte_len; i++)
    if (((unsigned char)utf8[i] & 0xC0) != 0x80) units++;
  s->length = units;
  return s;
}

HostString *host_string_from_guest(gaddr cls, gaddr guest_utf8) {
  const char *p = (const char *)g2h(g_guest_mem, guest_utf8);
  return host_string_new(cls, p ? p : "");
}

const char *host_string_utf8(gaddr obj) {
  uint32_t len;
  return string_data(obj, &len);
}

/* ZI_FAST_TIME: sleeps advance a virtual clock instead of blocking, so the
 * guest's timed state machines can be fast-forwarded while debugging. */
double g_iosrt_time_offset;
bool iosrt_fast_time(void) {
  static int mode = -1;
  if (mode < 0) mode = getenv("ZI_FAST_TIME") ? 1 : 0;
  return mode != 0;
}
double host_now_seconds(void) { return (double)plat_time_us() / 1e6 + g_iosrt_time_offset; }

gaddr host_nsstring(const char *utf8) {
  HostString *s = host_string_new(g_cls_nsstring, utf8);
  return s ? h2g(g_guest_mem, s) : 0;
}

gaddr host_nsstring_fmt(const char *fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  return host_nsstring(buf);
}

char *host_cstr(gaddr obj, char *buf, size_t n) {
  uint32_t len;
  const char *p = string_data(obj, &len);
  snprintf(buf, n, "%s", p);
  return buf;
}

double host_number_value(gaddr obj) {
  if (!obj) return 0;
  gaddr isa = *(uint32_t *)g2h(g_guest_mem, obj);
  if (isa == g_cls_nsnumber) {
    HostNumber *n = SELF(HostNumber, obj);
    return n->kind == 1 ? n->d : (double)n->i;
  }
  if (is_host_string(obj) || is_const_string(obj)) {
    uint32_t len;
    const char *p = string_data(obj, &len);
    return atof(p);
  }
  return 0;
}

HostArray *host_array_new(gaddr cls, uint32_t capacity, bool mutable_) {
  gaddr obj = objc_new_object(cls ? cls : g_cls_nsarray, sizeof(HostArray) - sizeof(HostObj));
  if (!obj) return NULL;
  HostArray *a = SELF(HostArray, obj);
  if (capacity < 4) capacity = 4;
  a->items = gmem_calloc(g_guest_mem, capacity, 4);
  a->capacity = capacity;
  a->mutable_ = mutable_;
  return a;
}

void host_array_add(gaddr array, gaddr item) {
  HostArray *a = SELF(HostArray, array);
  if (a->count == a->capacity) {
    uint32_t cap = a->capacity ? a->capacity * 2 : 8;
    gaddr items = gmem_calloc(g_guest_mem, cap, 4);
    if (!items) return;
    memcpy(g2h(g_guest_mem, items), g2h(g_guest_mem, a->items), a->count * 4);
    gmem_free(g_guest_mem, a->items);
    a->items = items;
    a->capacity = cap;
  }
  *(uint32_t *)(g_guest_mem->arena + a->items + a->count * 4) = item;
  a->count++;
  objc_retain(item);
}

HostDict *host_dict_new(gaddr cls, uint32_t capacity) {
  gaddr obj = objc_new_object(cls ? cls : g_cls_nsdictionary, sizeof(HostDict) - sizeof(HostObj));
  if (!obj) return NULL;
  HostDict *d = SELF(HostDict, obj);
  if (capacity < 4) capacity = 4;
  d->keys = gmem_calloc(g_guest_mem, capacity, 4);
  d->values = gmem_calloc(g_guest_mem, capacity, 4);
  d->capacity = capacity;
  return d;
}

static bool string_equals(const char *a, const char *b) { return a && b && strcmp(a, b) == 0; }

static bool objects_equal(gaddr a, gaddr b) {
  if (a == b) return true;
  if (!a || !b) return false;
  if ((is_host_string(a) || is_const_string(a)) && (is_host_string(b) || is_const_string(b)))
    return string_equals(host_string_utf8(a), host_string_utf8(b));
  return false;
}

void host_dict_set(gaddr dict, gaddr key, gaddr value) {
  HostDict *d = SELF(HostDict, dict);
  for (uint32_t i = 0; i < d->count; i++) {
    gaddr k = *(uint32_t *)(g_guest_mem->arena + d->keys + i * 4);
    if (objects_equal(k, key)) {
      gaddr old = *(uint32_t *)(g_guest_mem->arena + d->values + i * 4);
      *(uint32_t *)(g_guest_mem->arena + d->values + i * 4) = value;
      objc_retain(value);
      if (old) objc_release(old);
      return;
    }
  }
  if (d->count == d->capacity) {
    uint32_t cap = d->capacity ? d->capacity * 2 : 8;
    gaddr keys = gmem_calloc(g_guest_mem, cap, 4);
    gaddr values = gmem_calloc(g_guest_mem, cap, 4);
    memcpy(g2h(g_guest_mem, keys), g2h(g_guest_mem, d->keys), d->count * 4);
    memcpy(g2h(g_guest_mem, values), g2h(g_guest_mem, d->values), d->count * 4);
    gmem_free(g_guest_mem, d->keys);
    gmem_free(g_guest_mem, d->values);
    d->keys = keys;
    d->values = values;
    d->capacity = cap;
  }
  *(uint32_t *)(g_guest_mem->arena + d->keys + d->count * 4) = key;
  *(uint32_t *)(g_guest_mem->arena + d->values + d->count * 4) = value;
  d->count++;
  objc_retain(key);
  objc_retain(value);
}

gaddr host_dict_get(gaddr dict, gaddr key) {
  if (!dict) return 0;
  HostDict *d = SELF(HostDict, dict);
  for (uint32_t i = 0; i < d->count; i++) {
    gaddr k = *(uint32_t *)(g_guest_mem->arena + d->keys + i * 4);
    if (objects_equal(k, key)) return *(uint32_t *)(g_guest_mem->arena + d->values + i * 4);
  }
  return 0;
}

HostNumber *host_number_new(gaddr cls, double d, int64_t i, uint8_t kind) {
  gaddr obj = objc_new_object(cls ? cls : g_cls_nsnumber, sizeof(HostNumber) - sizeof(HostObj));
  if (!obj) return NULL;
  HostNumber *n = SELF(HostNumber, obj);
  n->d = d;
  n->i = i;
  n->kind = kind;
  return n;
}

gaddr host_string_value(gaddr obj) {
  if (!obj) return 0;
  if (is_host_string(obj) || is_const_string(obj)) return obj;
  gaddr isa = *(uint32_t *)g2h(g_guest_mem, obj);
  if (isa == g_cls_nsnumber) {
    HostNumber *n = SELF(HostNumber, obj);
    char buf[64];
    if (n->kind == 1) snprintf(buf, sizeof(buf), "%g", n->d);
    else if (n->kind == 2) snprintf(buf, sizeof(buf), "%s", n->i ? "1" : "0");
    else snprintf(buf, sizeof(buf), "%lld", (long long)n->i);
    return host_nsstring(buf);
  }
  if (isa == g_cls_nsdate) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%g", SELF(HostDate, obj)->seconds);
    return host_nsstring(buf);
  }
  return host_nsstring("");
}

/* ------------------------------------------------------------------------- */
/* NSObject                                                                   */
/* ------------------------------------------------------------------------- */

static uint32_t obj_alloc(Cpu *c, uint32_t cls, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a1; (void)a2; (void)a3;
  return objc_new_object(cls, 0);
}
static uint32_t obj_retain(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  objc_retain(self);
  return self;
}
static uint32_t obj_release(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  objc_release(self);
  return 0;
}
static uint32_t obj_autorelease(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  objc_autorelease(self);
  return self;
}
static uint32_t obj_retaincount(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return objc_refcount(self);
}
static uint32_t obj_class(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self ? *(uint32_t *)g2h(g_guest_mem, self) : 0;
}
static uint32_t obj_self(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self;
}
static uint32_t obj_init(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self;
}
static uint32_t obj_description(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return host_string_value(self);
}
static uint32_t obj_isequal(Cpu *c, uint32_t self, uint32_t s, uint32_t other, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  return objects_equal(self, other) ? 1 : 0;
}
static uint32_t obj_hash(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self;
}
static uint32_t obj_responds(Cpu *c, uint32_t self, uint32_t s, uint32_t sel, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  return sel ? 1 : 0;
}
static uint32_t obj_iskindof(Cpu *c, uint32_t self, uint32_t s, uint32_t cls, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (!self || !cls) return 0;
  const char *want = objc_class_name(cls);
  gaddr cur = *(uint32_t *)g2h(g_guest_mem, self);
  while (cur) {
    if (strcmp(objc_class_name(cur), want) == 0) return 1;
    cur = objc_superclass(cur);
  }
  return 0;
}
static uint32_t obj_ismemberof(Cpu *c, uint32_t self, uint32_t s, uint32_t cls, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (!self || !cls) return 0;
  gaddr isa = *(uint32_t *)g2h(g_guest_mem, self);
  return strcmp(objc_class_name(isa), objc_class_name(cls)) == 0 ? 1 : 0;
}
static uint32_t obj_copy(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  if (!self) return 0;
  if (is_host_string(self) || is_const_string(self)) {
    uint32_t len;
    const char *p = string_data(self, &len);
    HostString *n = host_string_new(g_cls_nsstring, p);
    return n ? h2g(g_guest_mem, n) : 0;
  }
  return self;
}
static uint32_t obj_nsobject_zone(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  (void)self;
  return 0;
}

static const ObjcMethod m_nsobject[] = {
    {"alloc", obj_alloc},          {"allocWithZone:", obj_alloc}, {"new", obj_alloc},
    {"init", obj_init},            {"dealloc", obj_release},      {"retain", obj_retain},
    {"release", obj_release},      {"autorelease", obj_autorelease},
    {"retainCount", obj_retaincount}, {"class", obj_class},      {"self", obj_self},
    {"description", obj_description}, {"isEqual:", obj_isequal}, {"hash", obj_hash},
    {"respondsToSelector:", obj_responds}, {"isKindOfClass:", obj_iskindof},
    {"isMemberOfClass:", obj_ismemberof}, {"copy", obj_copy},    {"mutableCopy", obj_copy},
    {"zone", obj_nsobject_zone},   {"superclass", obj_class},
};
static const ObjcMethod m_nsobject_class[] = {
    {"alloc", obj_alloc}, {"new", obj_alloc}, {"class", obj_self}, {"description", obj_description},
};

/* ------------------------------------------------------------------------- */
/* NSString                                                                   */
/* ------------------------------------------------------------------------- */

static uint32_t str_length(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  uint32_t len;
  string_data(self, &len);
  return len;
}
static uint32_t str_utf8(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  if (is_const_string(self)) return *(uint32_t *)(g_guest_mem->arena + self + 8);
  HostString *h = STR_SELF(self);
  return h->utf8;
}
static uint32_t str_charat(Cpu *c, uint32_t self, uint32_t s, uint32_t index, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  uint32_t len;
  const char *p = string_data(self, &len);
  if (index >= len) return 0;
  return (uint8_t)p[index];
}
static uint32_t str_isequal(Cpu *c, uint32_t self, uint32_t s, uint32_t other, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (!other) return 0;
  if (self == other) return 1;
  uint32_t l1, l2;
  const char *a = string_data(self, &l1), *b = string_data(other, &l2);
  return strcmp(a, b) == 0 ? 1 : 0;
}
static uint32_t str_compare(Cpu *c, uint32_t self, uint32_t s, uint32_t other, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  uint32_t l1, l2;
  const char *a = string_data(self, &l1), *b = string_data(other, &l2);
  int r = strcmp(a, b);
  return r < 0 ? (uint32_t)-1 : (r > 0 ? 1 : 0);
}
static uint32_t str_intvalue(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  uint32_t len;
  const char *p = string_data(self, &len);
  return (uint32_t)strtol(p, NULL, 10);
}
static uint32_t str_floatvalue(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  uint32_t len;
  const char *p = string_data(self, &len);
  float f = (float)atof(p);
  uint32_t bits;
  memcpy(&bits, &f, 4);
  return bits;
}
static uint32_t str_doublevalue(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)s; (void)a2; (void)a3;
  uint32_t len;
  const char *p = string_data(self, &len);
  double d = atof(p);
  uint64_t bits;
  memcpy(&bits, &d, 8);
  cpu_set_result64(c, bits);
  return (uint32_t)bits;
}
static uint32_t str_boolvalue(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  uint32_t len;
  const char *p = string_data(self, &len);
  return (strcmp(p, "YES") == 0 || strcmp(p, "true") == 0 || atoi(p) != 0) ? 1 : 0;
}
static uint32_t str_appending(Cpu *c, uint32_t self, uint32_t s, uint32_t other, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  uint32_t l1, l2;
  const char *a = string_data(self, &l1), *b = string_data(other, &l2);
  size_t n = strlen(a) + strlen(b);
  char *tmp = (char *)malloc(n + 1);
  if (!tmp) return 0;
  strcpy(tmp, a);
  strcat(tmp, b);
  HostString *r = host_string_new(g_cls_nsstring, tmp);
  free(tmp);
  return r ? h2g(g_guest_mem, r) : 0;
}
static uint32_t str_appendingformat(Cpu *c, uint32_t self, uint32_t s, uint32_t fmt, uint32_t a3) {
  (void)s;
  char fmtbuf[1024], argbuf[1024];
  uint32_t len;
  const char *f = string_data(fmt, &len);
  snprintf(fmtbuf, sizeof(fmtbuf), "%s", f);
  /* Best effort: handle %d/%s with register arguments only. */
  if (strstr(fmtbuf, "%@") || strstr(fmtbuf, "%s")) {
    uint32_t l2;
    const char *arg = string_data(a3, &l2);
    snprintf(argbuf, sizeof(argbuf), "%s", arg);
    char out[2048];
    snprintf(out, sizeof(out), fmtbuf, arg);
    uint32_t l1;
    const char *a = string_data(self, &l1);
    char *tmp = (char *)malloc(strlen(a) + strlen(out) + 1);
    if (!tmp) return 0;
    strcpy(tmp, a);
    strcat(tmp, out);
    HostString *r = host_string_new(g_cls_nsstring, tmp);
    free(tmp);
    return r ? h2g(g_guest_mem, r) : 0;
  }
  (void)c;
  return self;
}
static uint32_t str_replacing_impl(Cpu *c, uint32_t self, uint32_t s, uint32_t target, uint32_t repl) {
  (void)c; (void)s;
  uint32_t l;
  const char *src = string_data(self, &l);
  const char *t = string_data(target, &l);
  const char *r = string_data(repl, &l);
  size_t tl = strlen(t);
  if (!tl) return self;
  size_t cap = strlen(src) * 2 + 16, n = 0;
  char *out = (char *)malloc(cap);
  if (!out) return 0;
  const char *p = src;
  while (*p) {
    const char *hit = strstr(p, t);
    if (!hit) {
      size_t rest = strlen(p);
      if (n + rest + 1 > cap) break;
      memcpy(out + n, p, rest);
      n += rest;
      break;
    }
    size_t pre = (size_t)(hit - p);
    if (n + pre + strlen(r) + 1 > cap) {
      cap = (n + pre + strlen(r) + 1) * 2;
      out = (char *)realloc(out, cap);
      if (!out) return 0;
    }
    memcpy(out + n, p, pre);
    n += pre;
    memcpy(out + n, r, strlen(r));
    n += strlen(r);
    p = hit + tl;
  }
  out[n] = 0;
  HostString *res = host_string_new(g_cls_nsstring, out);
  free(out);
  return res ? h2g(g_guest_mem, res) : 0;
}

/* Exported so the ObjC dispatcher can serve this selector for guest string
 * subclasses whose superclass chain never reaches our host NSString. */
uint32_t fnd_string_replacing(Cpu *c, uint32_t self, uint32_t s, uint32_t target,
                             uint32_t repl) {
  return str_replacing_impl(c, self, s, target, repl);
}

static uint32_t str_components(Cpu *c, uint32_t self, uint32_t s, uint32_t sep, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  uint32_t l;
  const char *src = string_data(self, &l);
  const char *s2 = string_data(sep, &l);
  HostArray *arr = host_array_new(g_cls_nsarray, 4, false);
  if (!arr) return 0;
  gaddr aobj = h2g(g_guest_mem, arr);
  const char *p = src;
  size_t sl = strlen(s2);
  if (!sl) {
    host_array_add(aobj, host_nsstring(src));
    return aobj;
  }
  while (1) {
    const char *hit = strstr(p, s2);
    size_t n = hit ? (size_t)(hit - p) : strlen(p);
    char *piece = (char *)malloc(n + 1);
    memcpy(piece, p, n);
    piece[n] = 0;
    host_array_add(aobj, host_nsstring(piece));
    free(piece);
    if (!hit) break;
    p = hit + sl;
  }
  return aobj;
}
static uint32_t str_substring(Cpu *c, uint32_t self, uint32_t s, uint32_t from, uint32_t a3) {
  (void)c; (void)s;
  uint32_t len;
  const char *p = string_data(self, &len);
  size_t n = strlen(p);
  if (from > n) from = (uint32_t)n;
  const char *q = p + from;
  if (a3) q = p;
  if (a3) {
    size_t to = a3;
    if (to > n) to = n;
    if (to < from) to = from;
    HostString *r = host_string_new_len(g_cls_nsstring, p + from, (uint32_t)(to - from));
    return r ? h2g(g_guest_mem, r) : 0;
  }
  HostString *r = host_string_new(g_cls_nsstring, q);
  return r ? h2g(g_guest_mem, r) : 0;
}
static uint32_t str_rangeof(Cpu *c, uint32_t self, uint32_t s, uint32_t needle, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  uint32_t l;
  const char *src = string_data(self, &l);
  const char *n = string_data(needle, &l);
  const char *hit = strstr(src, n);
  if (!hit) {
    c->r[0] = 0x7FFFFFFF; /* NSNotFound */
    c->r[1] = 0;
    return 0x7FFFFFFF;
  }
  c->r[0] = (uint32_t)(hit - src);
  c->r[1] = (uint32_t)strlen(n);
  return c->r[0];
}
static uint32_t str_hasprefix(Cpu *c, uint32_t self, uint32_t s, uint32_t prefix, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  uint32_t l;
  const char *src = string_data(self, &l);
  const char *p = string_data(prefix, &l);
  return strncmp(src, p, strlen(p)) == 0 ? 1 : 0;
}
static uint32_t str_hassuffix(Cpu *c, uint32_t self, uint32_t s, uint32_t suffix, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  uint32_t l;
  const char *src = string_data(self, &l);
  const char *p = string_data(suffix, &l);
  size_t sl = strlen(src), pl = strlen(p);
  if (pl > sl) return 0;
  return strcmp(src + sl - pl, p) == 0 ? 1 : 0;
}
static uint32_t str_lower(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  uint32_t l;
  const char *src = string_data(self, &l);
  char *tmp = strdup(src);
  for (char *p = tmp; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
  HostString *r = host_string_new(g_cls_nsstring, tmp);
  free(tmp);
  return r ? h2g(g_guest_mem, r) : 0;
}
static uint32_t str_upper(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  uint32_t l;
  const char *src = string_data(self, &l);
  char *tmp = strdup(src);
  for (char *p = tmp; *p; p++) if (*p >= 'a' && *p <= 'z') *p -= 32;
  HostString *r = host_string_new(g_cls_nsstring, tmp);
  free(tmp);
  return r ? h2g(g_guest_mem, r) : 0;
}
static uint32_t str_trim(Cpu *c, uint32_t self, uint32_t s, uint32_t set, uint32_t a3) {
  (void)c; (void)s; (void)set; (void)a3;
  uint32_t l;
  const char *src = string_data(self, &l);
  while (*src == ' ' || *src == '\t' || *src == '\n' || *src == '\r') src++;
  size_t n = strlen(src);
  while (n && (src[n - 1] == ' ' || src[n - 1] == '\t' || src[n - 1] == '\n' || src[n - 1] == '\r')) n--;
  HostString *r = host_string_new_len(g_cls_nsstring, src, (uint32_t)n);
  return r ? h2g(g_guest_mem, r) : 0;
}
static uint32_t str_datavalue(Cpu *c, uint32_t self, uint32_t s, uint32_t encoding, uint32_t a3) {
  (void)c; (void)s; (void)encoding; (void)a3;
  uint32_t l;
  const char *src = string_data(self, &l);
  gaddr obj = objc_new_object(g_cls_nsdata, sizeof(HostData) - sizeof(HostObj));
  if (!obj) return 0;
  HostData *d = SELF(HostData, obj);
  d->length = (uint32_t)strlen(src);
  d->bytes = gmem_alloc(g_guest_mem, d->length + 1);
  memcpy(g2h(g_guest_mem, d->bytes), src, d->length + 1);
  d->capacity = d->length + 1;
  return obj;
}
static uint32_t str_writefile(Cpu *c, uint32_t self, uint32_t s, uint32_t path, uint32_t atom) {
  (void)c; (void)s; (void)atom;
  uint32_t l;
  const char *src = string_data(self, &l);
  char pbuf[1024], hpath[1024];
  host_cstr(path, pbuf, sizeof(pbuf));
  FILE *f = fopen(plat_path(pbuf, hpath, sizeof(hpath)), "wb");
  if (!f) return 0;
  fwrite(src, 1, strlen(src), f);
  fclose(f);
  return 1;
}
/* Minimal printf-style formatter for -[NSString initWithFormat:...].  The
 * argument cursor follows AAPCS: r0..r3 then the caller's stack, with 64-bit
 * values aligned to an even index. */
typedef struct {
  Cpu *c;
  int next;
} FmtCursor;
static uint32_t fmt_word(FmtCursor *f) { return cpu_arg(f->c, f->next++); }
static uint64_t fmt_dword(FmtCursor *f) {
  if (f->next & 1) f->next++;
  uint32_t lo = cpu_arg(f->c, f->next++);
  uint32_t hi = cpu_arg(f->c, f->next++);
  return (uint64_t)lo | ((uint64_t)hi << 32);
}
static void fmt_append(char **out, size_t *len, size_t *cap, const char *text, size_t n) {
  if (*len + n + 1 > *cap) {
    size_t want = (*len + n + 1) * 2;
    char *nb = (char *)realloc(*out, want);
    if (!nb) return;
    *out = nb;
    *cap = want;
  }
  memcpy(*out + *len, text, n);
  *len += n;
  (*out)[*len] = 0;
}
static uint32_t str_init_format(Cpu *c, uint32_t self, uint32_t s, uint32_t fmt, uint32_t a3) {
  (void)self; (void)s; (void)a3;
  const char *f = string_data(fmt, NULL);
  if (!f) f = "";
  char *out = (char *)malloc(128);
  size_t len = 0, cap = 128;
  if (!out) return 0;
  out[0] = 0;
  FmtCursor cur = {c, 3};
  for (const char *p = f; *p;) {
    if (*p != '%') {
      fmt_append(&out, &len, &cap, p, 1);
      p++;
      continue;
    }
    p++;
    if (*p == '%') { fmt_append(&out, &len, &cap, "%", 1); p++; continue; }
    /* flags/width/precision are accepted and ignored, except that '*' would
     * consume an argument (the game does not use it). */
    while (*p && strchr("-+ 0#0123456789.", *p)) p++;
    if (*p == 'l' || *p == 'z' || *p == 'h') p++;
    if (*p == 'l') p++;
    char spec = *p ? *p++ : '?';
    char tmp[64];
    switch (spec) {
      case 'd':
      case 'i': {
        int v = (int)fmt_word(&cur);
        snprintf(tmp, sizeof tmp, "%d", v);
        fmt_append(&out, &len, &cap, tmp, strlen(tmp));
        break;
      }
      case 'u': {
        unsigned v = fmt_word(&cur);
        snprintf(tmp, sizeof tmp, "%u", v);
        fmt_append(&out, &len, &cap, tmp, strlen(tmp));
        break;
      }
      case 'x':
      case 'X': {
        unsigned v = fmt_word(&cur);
        snprintf(tmp, sizeof tmp, spec == 'x' ? "%x" : "%X", v);
        fmt_append(&out, &len, &cap, tmp, strlen(tmp));
        break;
      }
      case 'c': {
        char ch = (char)fmt_word(&cur);
        fmt_append(&out, &len, &cap, &ch, 1);
        break;
      }
      case 's': {
        gaddr ga = (gaddr)fmt_word(&cur);
        const char *str = ga ? (const char *)g2h(g_guest_mem, ga) : NULL;
        if (!str) str = "(null)";
        fmt_append(&out, &len, &cap, str, strlen(str));
        break;
      }
      case '@': {
        gaddr obj = (gaddr)fmt_word(&cur);
        const char *desc = obj ? string_data(obj, NULL) : NULL;
        if (!desc) desc = "(null)";
        fmt_append(&out, &len, &cap, desc, strlen(desc));
        break;
      }
      case 'f':
      case 'g': {
        double dv;
        uint64_t bits = fmt_dword(&cur);
        memcpy(&dv, &bits, sizeof dv);
        snprintf(tmp, sizeof tmp, spec == 'f' ? "%f" : "%g", dv);
        fmt_append(&out, &len, &cap, tmp, strlen(tmp));
        break;
      }
      default:
        fmt_append(&out, &len, &cap, "%", 1);
        fmt_append(&out, &len, &cap, &spec, 1);
        break;
    }
  }
  uint32_t g = host_nsstring(out);
  free(out);
  return g;
}
/* The online SDK starts a 'sendInfo' thread; a synchronous no-op is fine
 * offline (the thread only talks to Gameloft's servers). */
static uint32_t thread_detach(Cpu *c, uint32_t cls, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a2; (void)a3;
  return 0;
}
static uint32_t str_isabsolute(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  uint32_t l;
  const char *src = string_data(self, &l);
  return (src && src[0] == '/') ? 1 : 0;
}
/* writeToFile:atomically:encoding:error: - the error out-parameter is ignored
 * (nil is an acceptable value for it). */
static uint32_t str_writefile_err(Cpu *c, uint32_t self, uint32_t s, uint32_t path, uint32_t atom) {
  (void)c; (void)s; (void)atom;
  uint32_t l;
  const char *src = string_data(self, &l);
  char pbuf[1024], hpath[1024];
  host_cstr(path, pbuf, sizeof(pbuf));
  FILE *f = fopen(plat_path(pbuf, hpath, sizeof(hpath)), "wb");
  if (!f) return 0;
  fwrite(src, 1, strlen(src), f);
  fclose(f);
  return 1;
}
static uint32_t str_pathcomponent(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  uint32_t l;
  const char *src = string_data(self, &l);
  const char *slash = strrchr(src, '/');
  HostString *r = host_string_new(g_cls_nsstring, slash ? slash : src);
  return r ? h2g(g_guest_mem, r) : 0;
}
static uint32_t str_pathdeletinglast(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  uint32_t l;
  const char *src = string_data(self, &l);
  const char *slash = strrchr(src, '/');
  if (!slash) return self;
  HostString *r = host_string_new_len(g_cls_nsstring, src, (uint32_t)(slash - src));
  return r ? h2g(g_guest_mem, r) : 0;
}
static uint32_t str_pathdeletingext(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  uint32_t l;
  const char *src = string_data(self, &l);
  const char *dot = strrchr(src, '.');
  if (!dot) return self;
  HostString *r = host_string_new_len(g_cls_nsstring, src, (uint32_t)(dot - src));
  return r ? h2g(g_guest_mem, r) : 0;
}
static uint32_t str_pathextension(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  uint32_t l;
  const char *src = string_data(self, &l);
  const char *dot = strrchr(src, '.');
  HostString *r = host_string_new(g_cls_nsstring, dot ? dot + 1 : "");
  return r ? h2g(g_guest_mem, r) : 0;
}
static uint32_t str_lengthofbytes(Cpu *c, uint32_t self, uint32_t s, uint32_t enc, uint32_t a3) {
  (void)c; (void)s; (void)enc; (void)a3;
  uint32_t l;
  const char *src = string_data(self, &l);
  return (uint32_t)strlen(src);
}
static uint32_t str_getcstring(Cpu *c, uint32_t self, uint32_t s, uint32_t buf, uint32_t max) {
  (void)c; (void)s;
  uint32_t l;
  const char *src = string_data(self, &l);
  if (!buf || !max) return 0;
  size_t n = strlen(src);
  if (n + 1 > max) return 0;
  memcpy(g2h(g_guest_mem, buf), src, n + 1);
  return 1;
}
static uint32_t str_cstring(Cpu *c, uint32_t self, uint32_t s, uint32_t enc, uint32_t a3) {
  (void)c; (void)s; (void)enc; (void)a3;
  return str_utf8(c, self, s, 0, 0);
}

static uint32_t str_class_utf8(Cpu *c, uint32_t cls, uint32_t sel, uint32_t arg, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a3;
  HostString *s = host_string_from_guest(g_cls_nsstring, arg);
  return s ? h2g(g_guest_mem, s) : 0;
}
static uint32_t str_class_format(Cpu *c, uint32_t cls, uint32_t sel, uint32_t fmt, uint32_t a3) {
  (void)cls; (void)sel;
  char fmtbuf[1024], out[2048];
  host_cstr(fmt, fmtbuf, sizeof(fmtbuf));
  /* Only simple %d / %@ / %s with one register argument are needed. */
  if (strstr(fmtbuf, "%@") || strstr(fmtbuf, "%s")) {
    char argbuf[1024];
    host_cstr(a3, argbuf, sizeof(argbuf));
    snprintf(out, sizeof(out), fmtbuf, argbuf);
  } else if (strstr(fmtbuf, "%d") || strstr(fmtbuf, "%i")) {
    snprintf(out, sizeof(out), fmtbuf, (int)a3);
  } else {
    snprintf(out, sizeof(out), "%s", fmtbuf);
  }
  (void)c;
  HostString *s = host_string_new(g_cls_nsstring, out);
  return s ? h2g(g_guest_mem, s) : 0;
}
static uint32_t str_class_contentsfile(Cpu *c, uint32_t cls, uint32_t sel, uint32_t path,
                                       uint32_t enc) {
  (void)c; (void)cls; (void)sel; (void)enc;
  char gpath[1024], hpath[1024];
  host_cstr(path, gpath, sizeof(gpath));
  FILE *f = fopen(plat_path(gpath, hpath, sizeof(hpath)), "rb");
  if (!f) return 0;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  rewind(f);
  char *buf = (char *)malloc((size_t)sz + 1);
  if (!buf) {
    fclose(f);
    return 0;
  }
  size_t got = fread(buf, 1, (size_t)sz, f);
  buf[got] = 0;
  fclose(f);
  HostString *s = host_string_new_len(g_cls_nsstring, buf, (uint32_t)got);
  free(buf);
  return s ? h2g(g_guest_mem, s) : 0;
}
static uint32_t str_class_string(Cpu *c, uint32_t cls, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a2; (void)a3;
  HostString *s = host_string_new(g_cls_nsstring, "");
  return s ? h2g(g_guest_mem, s) : 0;
}

/* -initWithUTF8String: / -initWithCString: mutate the freshly alloc'd receiver
 * in place.  Without these the guest gets an empty string back, which silently
 * breaks every path that parses engine configuration. */
static gaddr str_store_cstr(uint32_t self, const char *src) {
  HostString *dst = STR_SELF(self);
  size_t n = strlen(src);
  gaddr nb = gmem_alloc(g_guest_mem, (uint32_t)(n + 1));
  if (!nb) return self;
  memcpy(g2h(g_guest_mem, nb), src, n + 1);
  if (dst->utf8) gmem_free(g_guest_mem, dst->utf8);
  dst->utf8 = nb;
  dst->length = 0;
  for (size_t i = 0; i < n; i++)
    if (((unsigned char)src[i] & 0xC0) != 0x80) dst->length++;
  return self;
}
static uint32_t str_init_utf8(Cpu *c, uint32_t self, uint32_t s, uint32_t arg, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (!is_host_string(self)) return self;
  const char *src = (const char *)g2h(g_guest_mem, arg);
  return str_store_cstr(self, src ? src : "");
}
static uint32_t str_init_string(Cpu *c, uint32_t self, uint32_t s, uint32_t other, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (!is_host_string(self)) return self;
  uint32_t l;
  const char *src = string_data(other, &l);
  return str_store_cstr(self, src ? src : "");
}
/* -[NSString rangeOfString:options:] returns NSRange through the stret buffer
 * that the caller passes in r0 (r1 is self for a stret call). */
static uint32_t str_rangeof_opts_stret(Cpu *c, uint32_t self, uint32_t s, uint32_t needle,
                                       uint32_t opts) {
  (void)s; (void)opts;
  gaddr out = c->r[0];
  uint32_t l;
  const char *src = string_data(self, &l);
  const char *n = string_data(needle, &l);
  const char *hit = strstr(src, n);
  uint32_t loc = hit ? (uint32_t)(hit - src) : 0x7FFFFFFFu;
  uint32_t len = hit ? (uint32_t)strlen(n) : 0;
  if (out && out + 8 <= g_guest_mem->size) {
    memcpy(g_guest_mem->arena + out, &loc, 4);
    memcpy(g_guest_mem->arena + out + 4, &len, 4);
  }
  return out;
}

static const ObjcMethod m_nsstring[] = {
    {"initWithUTF8String:", str_init_utf8},
    {"initWithCString:", str_init_utf8},
    {"initWithCString:encoding:", str_init_utf8},
    {"initWithString:", str_init_string},
    {"initWithFormat:", str_init_format},
    {"rangeOfString:options:", str_rangeof_opts_stret},
    {"length", str_length},
    {"UTF8String", str_utf8},
    {"cString", str_cstring},
    {"cStringUsingEncoding:", str_cstring},
    {"getCString:maxLength:encoding:", str_getcstring},
    {"characterAtIndex:", str_charat},
    {"isEqualToString:", str_isequal},
    {"compare:", str_compare},
    {"intValue", str_intvalue},
    {"floatValue", str_floatvalue},
    {"doubleValue", str_doublevalue},
    {"boolValue", str_boolvalue},
    {"stringByAppendingString:", str_appending},
    {"stringByAppendingFormat:", str_appendingformat},
    {"stringByAppendingPathComponent:", str_appending},
    {"stringByReplacingOccurrencesOfString:withString:", str_replacing_impl},
    {"componentsSeparatedByString:", str_components},
    {"substringToIndex:", str_substring},
    {"substringFromIndex:", str_substring},
    {"substringWithRange:", str_substring},
    {"rangeOfString:", str_rangeof},
    {"hasPrefix:", str_hasprefix},
    {"hasSuffix:", str_hassuffix},
    {"lowercaseString", str_lower},
    {"uppercaseString", str_upper},
    {"stringByTrimmingCharactersInSet:", str_trim},
    {"dataUsingEncoding:", str_datavalue},
    {"writeToFile:atomically:", str_writefile},
    {"writeToFile:atomically:encoding:error:", str_writefile_err},
    {"isAbsolutePath", str_isabsolute},
    {"lastPathComponent", str_pathcomponent},
    {"stringByDeletingLastPathComponent", str_pathdeletinglast},
    {"stringByDeletingPathExtension", str_pathdeletingext},
    {"pathExtension", str_pathextension},
    {"lengthOfBytesUsingEncoding:", str_lengthofbytes},
    {"description", obj_description},
};
static const ObjcMethod m_nsstring_class[] = {
    {"string", str_class_string},
    {"stringWithUTF8String:", str_class_utf8},
    {"stringWithCString:", str_class_utf8},
    {"stringWithCString:encoding:", str_class_utf8},
    {"stringWithFormat:", str_class_format},
    {"stringWithContentsOfFile:", str_class_contentsfile},
    {"stringWithContentsOfFile:encoding:error:", str_class_contentsfile},
};

/* NSMutableString */
static uint32_t mstr_append(Cpu *c, uint32_t self, uint32_t s, uint32_t other, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  HostString *dst = STR_SELF(self);
  uint32_t l;
  const char *b = string_data(other, &l);
  size_t old = dst->utf8 ? strlen((char *)g2h(g_guest_mem, dst->utf8)) : 0;
  size_t add = strlen(b);
  gaddr nb = gmem_alloc(g_guest_mem, old + add + 1);
  if (!nb) return 0;
  if (old) memcpy(g2h(g_guest_mem, nb), g2h(g_guest_mem, dst->utf8), old);
  memcpy((char *)g2h(g_guest_mem, nb) + old, b, add + 1);
  if (dst->utf8) gmem_free(g_guest_mem, dst->utf8);
  dst->utf8 = nb;
  dst->length += (uint32_t)add;
  return 0;
}
static uint32_t mstr_set(Cpu *c, uint32_t self, uint32_t s, uint32_t other, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  HostString *dst = STR_SELF(self);
  uint32_t l;
  const char *b = string_data(other, &l);
  size_t n = strlen(b);
  gaddr nb = gmem_alloc(g_guest_mem, n + 1);
  if (!nb) return 0;
  memcpy(g2h(g_guest_mem, nb), b, n + 1);
  if (dst->utf8) gmem_free(g_guest_mem, dst->utf8);
  dst->utf8 = nb;
  dst->length = (uint32_t)n;
  return 0;
}
static const ObjcMethod m_nsmutablestring[] = {
    {"appendString:", mstr_append},
    {"appendFormat:", str_appendingformat},
    {"setString:", mstr_set},
};

/* ------------------------------------------------------------------------- */
/* NSArray / NSMutableArray                                                   */
/* ------------------------------------------------------------------------- */

static uint32_t arr_count(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  if (!self) return 0;
  return SELF(HostArray, self)->count;
}
static uint32_t arr_objectat(Cpu *c, uint32_t self, uint32_t s, uint32_t index, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (!self) return 0;
  HostArray *a = SELF(HostArray, self);
  if (index >= a->count) return 0;
  return *(uint32_t *)(g_guest_mem->arena + a->items + index * 4);
}
static uint32_t arr_last(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)s; (void)a2; (void)a3;
  if (!self) return 0;
  HostArray *a = SELF(HostArray, self);
  return a->count ? *(uint32_t *)(g_guest_mem->arena + a->items + (a->count - 1) * 4) : 0;
}
static uint32_t arr_contains(Cpu *c, uint32_t self, uint32_t s, uint32_t obj, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (!self) return 0;
  HostArray *a = SELF(HostArray, self);
  for (uint32_t i = 0; i < a->count; i++)
    if (objects_equal(*(uint32_t *)(g_guest_mem->arena + a->items + i * 4), obj)) return 1;
  return 0;
}
static uint32_t arr_indexof(Cpu *c, uint32_t self, uint32_t s, uint32_t obj, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (!self) return 0x7FFFFFFF;
  HostArray *a = SELF(HostArray, self);
  for (uint32_t i = 0; i < a->count; i++)
    if (objects_equal(*(uint32_t *)(g_guest_mem->arena + a->items + i * 4), obj)) return i;
  return 0x7FFFFFFF;
}
static uint32_t arr_add(Cpu *c, uint32_t self, uint32_t s, uint32_t obj, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (self) host_array_add(self, obj);
  return 0;
}
static uint32_t arr_remove(Cpu *c, uint32_t self, uint32_t s, uint32_t obj, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (!self) return 0;
  HostArray *a = SELF(HostArray, self);
  for (uint32_t i = 0; i < a->count; i++) {
    if (objects_equal(*(uint32_t *)(g_guest_mem->arena + a->items + i * 4), obj)) {
      for (uint32_t j = i; j + 1 < a->count; j++)
        *(uint32_t *)(g_guest_mem->arena + a->items + j * 4) =
            *(uint32_t *)(g_guest_mem->arena + a->items + (j + 1) * 4);
      a->count--;
      return 0;
    }
  }
  return 0;
}
static uint32_t arr_removeall(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  if (self) SELF(HostArray, self)->count = 0;
  return 0;
}
static uint32_t arr_removeat(Cpu *c, uint32_t self, uint32_t s, uint32_t index, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (!self) return 0;
  HostArray *a = SELF(HostArray, self);
  if (index >= a->count) return 0;
  for (uint32_t j = index; j + 1 < a->count; j++)
    *(uint32_t *)(g_guest_mem->arena + a->items + j * 4) =
        *(uint32_t *)(g_guest_mem->arena + a->items + (j + 1) * 4);
  a->count--;
  return 0;
}
static uint32_t arr_joined(Cpu *c, uint32_t self, uint32_t s, uint32_t sep, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (!self) return 0;
  HostArray *a = SELF(HostArray, self);
  uint32_t l;
  const char *j = string_data(sep, &l);
  size_t cap = 64, n = 0;
  char *out = (char *)malloc(cap);
  out[0] = 0;
  for (uint32_t i = 0; i < a->count; i++) {
    gaddr item = *(uint32_t *)(g_guest_mem->arena + a->items + i * 4);
    char buf[1024];
    host_cstr(item, buf, sizeof(buf));
    size_t need = n + strlen(buf) + strlen(j) + 1;
    if (need > cap) {
      cap = need * 2;
      out = (char *)realloc(out, cap);
    }
    if (i) strcat(out, j);
    strcat(out, buf);
    n = strlen(out);
  }
  HostString *r = host_string_new(g_cls_nsstring, out);
  free(out);
  return r ? h2g(g_guest_mem, r) : 0;
}
/* Fast enumeration: fill the state struct and return the whole array at once. */
/* Stable guest word used as NSFastEnumerationState.mutationsPtr; it must not
 * change while a loop runs. */
gaddr host_enum_mutations(void) {
  static gaddr ptr;
  if (!ptr) {
    ptr = gmem_alloc(g_guest_mem, 4);
    if (ptr) *(uint32_t *)g2h(g_guest_mem, ptr) = 0;
  }
  return ptr;
}
/* NSFastEnumerationState is {state, itemsPtr, mutationsPtr, extra[5]} on this
 * ABI: +0 state, +4 itemsPtr, +8 mutationsPtr, +12 extra. */
static uint32_t arr_enumeration(Cpu *c, uint32_t self, uint32_t s, uint32_t state, uint32_t countp) {
  (void)c; (void)s;
  if (!self || !state) return 0;
  HostArray *a = SELF(HostArray, self);
  if (*(uint32_t *)g2h(g_guest_mem, state + 0) != 0) return 0; /* already visited */
  *(uint32_t *)g2h(g_guest_mem, state + 0) = 1;
  *(uint32_t *)g2h(g_guest_mem, state + 4) = a->items;
  *(uint32_t *)g2h(g_guest_mem, state + 8) = host_enum_mutations();
  if (countp) *(uint32_t *)g2h(g_guest_mem, countp) = a->count;
  return a->count;
}
static uint32_t arr_class_array(Cpu *c, uint32_t cls, uint32_t sel, uint32_t obj, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a3;
  HostArray *a = host_array_new(g_cls_nsarray, 4, false);
  if (!a) return 0;
  gaddr arr = h2g(g_guest_mem, a);
  if (obj) host_array_add(arr, obj);
  return arr;
}
static uint32_t arr_class_objects(Cpu *c, uint32_t cls, uint32_t sel, uint32_t first, uint32_t second) {
  (void)cls; (void)sel;
  HostArray *a = host_array_new(g_cls_nsarray, 4, false);
  if (!a) return 0;
  gaddr arr = h2g(g_guest_mem, a);
  if (first) host_array_add(arr, first);
  if (second) host_array_add(arr, second);
  uint32_t extra = cpu_arg(c, 4);
  int idx = 5;
  while (extra) {
    host_array_add(arr, extra);
    extra = cpu_arg(c, idx++);
    if (idx > 16) break;
  }
  return arr;
}

static const ObjcMethod m_nsarray[] = {
    {"count", arr_count},
    {"objectAtIndex:", arr_objectat},
    {"lastObject", arr_last},
    {"firstObject", arr_last},
    {"containsObject:", arr_contains},
    {"indexOfObject:", arr_indexof},
    {"componentsJoinedByString:", arr_joined},
    {"countByEnumeratingWithState:objects:count:", arr_enumeration},
    {"objectEnumerator", arr_class_array},
    {"description", obj_description},
};
static const ObjcMethod m_nsarray_class[] = {
    {"array", arr_class_array},
    {"arrayWithObject:", arr_class_array},
    {"arrayWithArray:", arr_class_array},
    {"arrayWithObjects:", arr_class_objects},
};
static const ObjcMethod m_nsmutablearray[] = {
    {"addObject:", arr_add},
    {"removeObject:", arr_remove},
    {"removeAllObjects", arr_removeall},
    {"removeObjectAtIndex:", arr_removeat},
    {"insertObject:atIndex:", arr_add},
    {"setObject:atIndex:", arr_add},
};
static const ObjcMethod m_nsmutablearray_class[] = {
    {"array", arr_class_array},
    {"arrayWithCapacity:", arr_class_array},
};

/* ------------------------------------------------------------------------- */
/* NSDictionary                                                               */
/* ------------------------------------------------------------------------- */

static uint32_t dict_count(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self ? SELF(HostDict, self)->count : 0;
}
static uint32_t dict_get(Cpu *c, uint32_t self, uint32_t s, uint32_t key, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  return host_dict_get(self, key);
}
static uint32_t dict_set(Cpu *c, uint32_t self, uint32_t s, uint32_t value, uint32_t key) {
  (void)c; (void)s;
  if (self && key) host_dict_set(self, key, value);
  return 0;
}
static uint32_t dict_remove(Cpu *c, uint32_t self, uint32_t s, uint32_t key, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (!self) return 0;
  HostDict *d = SELF(HostDict, self);
  for (uint32_t i = 0; i < d->count; i++) {
    gaddr k = *(uint32_t *)(g_guest_mem->arena + d->keys + i * 4);
    if (objects_equal(k, key)) {
      for (uint32_t j = i; j + 1 < d->count; j++) {
        *(uint32_t *)(g_guest_mem->arena + d->keys + j * 4) =
            *(uint32_t *)(g_guest_mem->arena + d->keys + (j + 1) * 4);
        *(uint32_t *)(g_guest_mem->arena + d->values + j * 4) =
            *(uint32_t *)(g_guest_mem->arena + d->values + (j + 1) * 4);
      }
      d->count--;
      return 0;
    }
  }
  return 0;
}
static uint32_t dict_allkeys(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  if (!self) return 0;
  HostDict *d = SELF(HostDict, self);
  HostArray *a = host_array_new(g_cls_nsarray, d->count + 1, false);
  if (!a) return 0;
  gaddr arr = h2g(g_guest_mem, a);
  for (uint32_t i = 0; i < d->count; i++) host_array_add(arr, *(uint32_t *)(g_guest_mem->arena + d->keys + i * 4));
  return arr;
}
static uint32_t dict_class_dictionary(Cpu *c, uint32_t cls, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a2; (void)a3;
  HostDict *d = host_dict_new(g_cls_nsdictionary, 4);
  return d ? h2g(g_guest_mem, d) : 0;
}
static uint32_t dict_class_onepair(Cpu *c, uint32_t cls, uint32_t sel, uint32_t value, uint32_t key) {
  (void)c; (void)cls; (void)sel;
  HostDict *d = host_dict_new(g_cls_nsdictionary, 4);
  if (!d) return 0;
  gaddr dict = h2g(g_guest_mem, d);
  host_dict_set(dict, key, value);
  return dict;
}
static const ObjcMethod m_nsdictionary[] = {
    {"count", dict_count},
    {"objectForKey:", dict_get},
    {"valueForKey:", dict_get},
    {"allKeys", dict_allkeys},
    {"allValues", dict_allkeys},
    {"description", obj_description},
};
/* +[NSDictionary dictionaryWithObjectsAndKeys:] is nil-terminated:
 * value1, key1, value2, key2, ..., nil. */
static uint32_t dict_class_objects_keys(Cpu *c, uint32_t cls, uint32_t sel, uint32_t value,
                                        uint32_t key) {
  (void)cls; (void)sel;
  HostDict *d = host_dict_new(g_cls_nsdictionary, 8);
  if (!d) return 0;
  gaddr dict = h2g(g_guest_mem, d);
  int arg = 4;
  while (value && key) {
    host_dict_set(dict, key, value);
    value = cpu_arg(c, arg);
    key = cpu_arg(c, arg + 1);
    arg += 2;
    if (arg > 32) break;
  }
  return dict;
}

static const ObjcMethod m_nsdictionary_class[] = {
    {"dictionary", dict_class_dictionary},
    {"dictionaryWithObject:forKey:", dict_class_onepair},
    {"dictionaryWithObjectsAndKeys:", dict_class_objects_keys},
};
static const ObjcMethod m_nsmutabledictionary[] = {
    {"setObject:forKey:", dict_set},
    {"removeObjectForKey:", dict_remove},
    {"removeAllObjects", arr_removeall},
};
static const ObjcMethod m_nsmutabledictionary_class[] = {
    {"dictionary", dict_class_dictionary},
    {"dictionaryWithCapacity:", dict_class_dictionary},
};

/* ------------------------------------------------------------------------- */
/* NSData                                                                     */
/* ------------------------------------------------------------------------- */

static uint32_t data_length(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self ? SELF(HostData, self)->length : 0;
}
static uint32_t data_bytes(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self ? SELF(HostData, self)->bytes : 0;
}
static uint32_t data_append(Cpu *c, uint32_t self, uint32_t s, uint32_t other, uint32_t a3) {
  (void)c; (void)s; (void)a3;
  if (!self || !other) return 0;
  HostData *d = SELF(HostData, self);
  HostData *o = SELF(HostData, other);
  gaddr nb = gmem_alloc(g_guest_mem, d->length + o->length + 1);
  if (!nb) return 0;
  if (d->length) memcpy(g2h(g_guest_mem, nb), g2h(g_guest_mem, d->bytes), d->length);
  memcpy((uint8_t *)g2h(g_guest_mem, nb) + d->length, g2h(g_guest_mem, o->bytes), o->length);
  if (d->bytes) gmem_free(g_guest_mem, d->bytes);
  d->bytes = nb;
  d->length += o->length;
  d->capacity = d->length + 1;
  return 0;
}
static uint32_t data_writefile(Cpu *c, uint32_t self, uint32_t s, uint32_t path, uint32_t atom) {
  (void)c; (void)s; (void)atom;
  if (!self) return 0;
  HostData *d = SELF(HostData, self);
  char gpath[1024], hpath[1024];
  host_cstr(path, gpath, sizeof(gpath));
  FILE *f = fopen(plat_path(gpath, hpath, sizeof(hpath)), "wb");
  if (!f) return 0;
  fwrite(g2h(g_guest_mem, d->bytes), 1, d->length, f);
  fclose(f);
  return 1;
}
static uint32_t data_class_bytes(Cpu *c, uint32_t cls, uint32_t sel, uint32_t bytes, uint32_t len) {
  (void)c; (void)cls; (void)sel;
  gaddr obj = objc_new_object(g_cls_nsdata, sizeof(HostData) - sizeof(HostObj));
  if (!obj) return 0;
  HostData *d = SELF(HostData, obj);
  d->length = len;
  d->bytes = gmem_alloc(g_guest_mem, len + 1);
  if (bytes && len) memcpy(g2h(g_guest_mem, d->bytes), g2h(g_guest_mem, bytes), len);
  d->capacity = len + 1;
  return obj;
}
static uint32_t data_class_contents(Cpu *c, uint32_t cls, uint32_t sel, uint32_t path, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a3;
  char gpath[1024], hpath[1024];
  host_cstr(path, gpath, sizeof(gpath));
  FILE *f = fopen(plat_path(gpath, hpath, sizeof(hpath)), "rb");
  if (!f) return 0;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  rewind(f);
  gaddr obj = objc_new_object(g_cls_nsdata, sizeof(HostData) - sizeof(HostObj));
  if (!obj) {
    fclose(f);
    return 0;
  }
  HostData *d = SELF(HostData, obj);
  d->length = (uint32_t)sz;
  d->bytes = gmem_alloc(g_guest_mem, (size_t)sz + 1);
  d->capacity = (uint32_t)sz + 1;
  if (sz > 0) fread(g2h(g_guest_mem, d->bytes), 1, (size_t)sz, f);
  fclose(f);
  return obj;
}
static const ObjcMethod m_nsdata[] = {
    {"length", data_length},
    {"bytes", data_bytes},
    {"appendData:", data_append},
    {"writeToFile:atomically:", data_writefile},
    {"description", obj_description},
};
static const ObjcMethod m_nsdata_class[] = {
    {"data", data_class_bytes},
    {"dataWithBytes:length:", data_class_bytes},
    {"dataWithContentsOfFile:", data_class_contents},
    {"dataWithContentsOfURL:", data_class_contents},
};

/* ------------------------------------------------------------------------- */
/* NSNumber                                                                   */
/* ------------------------------------------------------------------------- */

static uint32_t num_value(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return (uint32_t)(int32_t)host_number_value(self);
}
static uint32_t num_float(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  float f = (float)host_number_value(self);
  uint32_t bits;
  memcpy(&bits, &f, 4);
  return bits;
}
static uint32_t num_bool(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return host_number_value(self) != 0.0 ? 1 : 0;
}
static uint32_t num_class_int(Cpu *c, uint32_t cls, uint32_t sel, uint32_t value, uint32_t a3) {
  (void)c; (void)sel; (void)a3;
  HostNumber *n = host_number_new(g_cls_nsnumber, (double)(int32_t)value, (int32_t)value, 0);
  return n ? h2g(g_guest_mem, n) : 0;
}
static uint32_t num_class_bool(Cpu *c, uint32_t cls, uint32_t sel, uint32_t value, uint32_t a3) {
  (void)c; (void)sel; (void)a3;
  HostNumber *n = host_number_new(g_cls_nsnumber, value ? 1.0 : 0.0, value ? 1 : 0, 2);
  return n ? h2g(g_guest_mem, n) : 0;
}
static uint32_t num_class_float(Cpu *c, uint32_t cls, uint32_t sel, uint32_t bits, uint32_t a3) {
  (void)c; (void)sel; (void)a3;
  float f;
  memcpy(&f, &bits, 4);
  HostNumber *n = host_number_new(g_cls_nsnumber, (double)f, (int64_t)f, 1);
  return n ? h2g(g_guest_mem, n) : 0;
}
static uint32_t num_class_double(Cpu *c, uint32_t cls, uint32_t sel, uint32_t lo, uint32_t hi) {
  (void)c; (void)sel;
  uint64_t bits = ((uint64_t)hi << 32) | lo;
  double d;
  memcpy(&d, &bits, 8);
  HostNumber *n = host_number_new(g_cls_nsnumber, d, (int64_t)d, 1);
  return n ? h2g(g_guest_mem, n) : 0;
}
static const ObjcMethod m_nsnumber[] = {
    {"intValue", num_value}, {"integerValue", num_value}, {"unsignedIntValue", num_value},
    {"longLongValue", num_value}, {"floatValue", num_float}, {"doubleValue", num_float},
    {"boolValue", num_bool}, {"stringValue", obj_description}, {"description", obj_description},
};
static const ObjcMethod m_nsnumber_class[] = {
    {"numberWithInt:", num_class_int}, {"numberWithInteger:", num_class_int},
    {"numberWithUnsignedInt:", num_class_int}, {"numberWithLong:", num_class_int},
    {"numberWithBool:", num_class_bool}, {"numberWithChar:", num_class_int},
    {"numberWithFloat:", num_class_float}, {"numberWithDouble:", num_class_double},
};

/* ------------------------------------------------------------------------- */
/* Dates, URLs, errors                                                        */
/* ------------------------------------------------------------------------- */

static uint32_t date_now(Cpu *c, uint32_t cls, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a2; (void)a3;
  gaddr obj = objc_new_object(g_cls_nsdate, sizeof(HostDate) - sizeof(HostObj));
  if (!obj) return 0;
  SELF(HostDate, obj)->seconds = (double)time(NULL);
  return obj;
}
static uint32_t date_since_now(Cpu *c, uint32_t cls, uint32_t sel, uint32_t bits, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a3;
  float f;
  memcpy(&f, &bits, 4);
  gaddr obj = objc_new_object(g_cls_nsdate, sizeof(HostDate) - sizeof(HostObj));
  if (!obj) return 0;
  SELF(HostDate, obj)->seconds = (double)time(NULL) + f;
  return obj;
}
static uint32_t date_interval_since_now(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)s; (void)a2; (void)a3;
  double d = self ? SELF(HostDate, self)->seconds - (double)time(NULL) : 0;
  float f = (float)d;
  uint32_t bits;
  memcpy(&bits, &f, 4);
  (void)c;
  return bits;
}
static uint32_t date_interval_1970(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  double d = self ? SELF(HostDate, self)->seconds : 0;
  uint64_t bits;
  memcpy(&bits, &d, 8);
  cpu_set_result64(c, bits);
  return (uint32_t)bits;
}
static const ObjcMethod m_nsdate[] = {
    {"timeIntervalSinceNow", date_interval_since_now},
    {"timeIntervalSince1970", date_interval_1970},
    {"description", obj_description},
};
static const ObjcMethod m_nsdate_class[] = {
    {"date", date_now},
    {"dateWithTimeIntervalSinceNow:", date_since_now},
    {"dateWithTimeIntervalSince1970:", date_since_now},
};

static uint32_t url_class(Cpu *c, uint32_t cls, uint32_t sel, uint32_t str, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a3;
  (void)str;
  gaddr obj = objc_new_object(g_cls_nsurl, 8);
  if (!obj) return 0;
  *(uint32_t *)g2h(g_guest_mem, obj + 4) = str;
  objc_retain(str);
  return obj;
}
static uint32_t url_absolute(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self ? *(uint32_t *)g2h(g_guest_mem, self + 4) : 0;
}
static uint32_t url_path(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self ? *(uint32_t *)g2h(g_guest_mem, self + 4) : 0;
}
static uint32_t url_isfile(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  if (!self) return 0;
  uint32_t str = *(uint32_t *)g2h(g_guest_mem, self + 4);
  const char *p = host_string_utf8(str);
  return strncmp(p, "file:", 5) == 0 ? 1 : 0;
}
static const ObjcMethod m_nsurl[] = {
    {"absoluteString", url_absolute}, {"path", url_path}, {"description", url_absolute},
    {"isFileURL", url_isfile},        {"URL", url_absolute},
};
static const ObjcMethod m_nsurl_class[] = {
    {"URLWithString:", url_class}, {"fileURLWithPath:", url_class},
};

static uint32_t err_string(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  (void)self;
  return host_nsstring("Operation could not be completed.");
}
static uint32_t err_code(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  (void)self;
  return 0;
}
static const ObjcMethod m_nserror[] = {
    {"localizedDescription", err_string}, {"code", err_code}, {"domain", err_string},
    {"userInfo", err_code},
};

/* ------------------------------------------------------------------------- */
/* NSFileManager / NSBundle                                                   */
/* ------------------------------------------------------------------------- */

static gaddr g_default_file_manager;
static gaddr g_main_bundle;

static uint32_t fm_default(Cpu *c, uint32_t cls, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a2; (void)a3;
  if (!g_default_file_manager)
    g_default_file_manager = objc_new_object(g_cls_nsfilemanager, 0);
  return g_default_file_manager;
}
static bool guest_exists(gaddr path_obj) {
  char gpath[1024], hpath[1024];
  host_cstr(path_obj, gpath, sizeof(gpath));
  FILE *f = fopen(plat_path(gpath, hpath, sizeof(hpath)), "rb");
  if (f) {
    fclose(f);
    return true;
  }
  /* Directories: try to open the path as a file with a trailing separator. */
  snprintf(hpath, sizeof(hpath), "%s", plat_path(gpath, hpath, sizeof(hpath)));
  return false;
}
static uint32_t fm_exists(Cpu *c, uint32_t self, uint32_t s, uint32_t path, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a3;
  return guest_exists(path) ? 1 : 0;
}
static uint32_t fm_contents(Cpu *c, uint32_t self, uint32_t s, uint32_t path, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a3;
  uint32_t d = data_class_contents(c, g_cls_nsdata, 0, path, 0);
  return d;
}
static uint32_t fm_createfile(Cpu *c, uint32_t self, uint32_t s, uint32_t path, uint32_t data) {
  (void)c; (void)self; (void)s;
  if (!path) return 0;
  char gpath[1024], hpath[1024];
  host_cstr(path, gpath, sizeof(gpath));
  FILE *f = fopen(plat_path(gpath, hpath, sizeof(hpath)), "wb");
  if (!f) return 0;
  if (data) {
    HostData *d = SELF(HostData, data);
    fwrite(g2h(g_guest_mem, d->bytes), 1, d->length, f);
  }
  fclose(f);
  return 1;
}
static uint32_t fm_remove(Cpu *c, uint32_t self, uint32_t s, uint32_t path, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a3;
  char gpath[1024], hpath[1024];
  host_cstr(path, gpath, sizeof(gpath));
  return remove(plat_path(gpath, hpath, sizeof(hpath))) == 0 ? 1 : 0;
}
static uint32_t fm_urlsfordir(Cpu *c, uint32_t self, uint32_t s, uint32_t dir, uint32_t domain) {
  (void)c; (void)self; (void)s; (void)domain;
  HostArray *a = host_array_new(g_cls_nsarray, 4, false);
  if (!a) return 0;
  gaddr arr = h2g(g_guest_mem, a);
  const char *sub = (dir == 9 || dir == 13) ? "Documents" : "Library";
  char buf[1024];
  snprintf(buf, sizeof(buf), "file://%s%s", plat_data_root(), sub);
  host_array_add(arr, host_nsstring(buf));
  return arr;
}
static uint32_t fm_attributes(Cpu *c, uint32_t self, uint32_t s, uint32_t path, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a3;
  (void)path;
  return 0;
}
static const ObjcMethod m_nsfilemanager[] = {
    {"fileExistsAtPath:", fm_exists},
    {"contentsAtPath:", fm_contents},
    {"createFileAtPath:contents:attributes:", fm_createfile},
    {"removeItemAtPath:error:", fm_remove},
    {"URLsForDirectory:inDomains:", fm_urlsfordir},
    {"attributesOfItemAtPath:error:", fm_attributes},
};
static const ObjcMethod m_nsfilemanager_class[] = {
    {"defaultManager", fm_default},
};

static gaddr bundle_path(const char *leaf) {
  char buf[1024];
  snprintf(buf, sizeof(buf), "%s%s", plat_app_root(), leaf);
  return host_nsstring(buf);
}
static uint32_t bundle_main(Cpu *c, uint32_t cls, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a2; (void)a3;
  if (!g_main_bundle) g_main_bundle = objc_new_object(g_cls_nsbundle, 0);
  return g_main_bundle;
}
static uint32_t bundle_path_m(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return bundle_path("");
}
static uint32_t bundle_resourcepath(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return bundle_path("");
}
static uint32_t bundle_pathfor(Cpu *c, uint32_t self, uint32_t s, uint32_t name, uint32_t type) {
  (void)c; (void)self; (void)s;
  char n[512], t[128], buf[1024], rel[1024];
  host_cstr(name, n, sizeof(n));
  if (type) host_cstr(type, t, sizeof(t));
  else t[0] = 0;
  if (t[0]) snprintf(rel, sizeof(rel), "%s.%s", n, t);
  else snprintf(rel, sizeof(rel), "%s", n);
  snprintf(buf, sizeof(buf), "%s%s", plat_app_root(), rel);
  FILE *f = fopen(buf, "rb");
  if (!f) return 0;
  fclose(f);
  return host_nsstring(buf);
}
static uint32_t bundle_info(Cpu *c, uint32_t self, uint32_t s, uint32_t key, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a3;
  char k[256];
  host_cstr(key, k, sizeof(k));
  if (strcmp(k, "CFBundleVersion") == 0) return host_nsstring("1.0.0");
  if (strcmp(k, "CFBundleIdentifier") == 0) return host_nsstring("com.gameloft.ZombieInfection");
  if (strcmp(k, "CFBundleName") == 0) return host_nsstring("Zombie Infection");
  if (strcmp(k, "CFBundleExecutable") == 0) return host_nsstring("ZombieInfectioniPadUS");
  return 0;
}
static uint32_t bundle_identifier(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return host_nsstring("com.gameloft.ZombieInfection");
}
static uint32_t bundle_executable(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return bundle_path("ZombieInfectioniPadUS");
}
static const ObjcMethod m_nsbundle[] = {
    {"bundlePath", bundle_path_m},       {"resourcePath", bundle_resourcepath},
    {"pathForResource:ofType:", bundle_pathfor},
    {"pathForResource:ofType:inDirectory:", bundle_pathfor},
    {"objectForInfoDictionaryKey:", bundle_info},
    {"bundleIdentifier", bundle_identifier},
    {"executablePath", bundle_executable},
};
static const ObjcMethod m_nsbundle_class[] = {{"mainBundle", bundle_main}};

/* ------------------------------------------------------------------------- */
/* NSTimer / run loop / thread                                                */
/* ------------------------------------------------------------------------- */

#define MAX_TIMERS 256
static gaddr g_timers[MAX_TIMERS];
static int g_ntimers;

/* Drop invalidated timers so their slots can be reused. Games commonly create
 * a fresh NSTimer every frame and invalidate the previous one, which would
 * otherwise exhaust the table after MAX_TIMERS frames. */
static void timer_compact(void) {
  int out = 0;
  for (int i = 0; i < g_ntimers; i++) {
    gaddr obj = g_timers[i];
    if (!obj) continue;
    HostTimer *t = SELF(HostTimer, obj);
    if (!t->valid) continue;
    g_timers[out++] = obj;
  }
  g_ntimers = out;
}

gaddr host_timer_new(gaddr target, gaddr sel, gaddr user, double interval, bool repeats) {
  if (g_ntimers >= MAX_TIMERS) timer_compact();
  if (g_ntimers >= MAX_TIMERS) return 0;
  gaddr obj = objc_new_object(g_cls_nstimer, sizeof(HostTimer) - sizeof(HostObj));
  if (!obj) return 0;
  HostTimer *t = SELF(HostTimer, obj);
  t->target = target;
  t->selector = sel;
  t->user_info = user;
  t->interval = interval;
  t->fire_time = host_now_seconds() + interval;
  t->repeats = repeats;
  t->valid = true;
  g_timers[g_ntimers++] = obj;
  return obj;
}

/* Fire due timers; returns the number fired. Used by the run loop. */
void host_post_notification(const char *name);
void host_notifications_tick(void);

int host_timers_fire(void) {
  /* Deliver queued notifications from the run loop, before firing timers, so a
   * callback can safely call back into the guest. */
  host_notifications_tick();
  {
    /* Advance the simulated cutscene clock (posts the finish notification). */
    extern void media_tick(void);
    media_tick();
  }
  double now = host_now_seconds();
  int fired = 0;
  for (int i = 0; i < g_ntimers; i++) {
    gaddr obj = g_timers[i];
    if (!obj) continue;
    HostTimer *t = SELF(HostTimer, obj);
    if (!t->valid || now < t->fire_time) continue;
    if (t->repeats) t->fire_time += t->interval;
    else t->valid = false;
    if (t->target && t->selector) {
      /* The selector was captured from @selector(...) as a guest C string. */
      const char *selname = (const char *)g2h(g_guest_mem, t->selector);
      if (selname) {
        static int tmode = -1, tcount;
        if (tmode < 0) tmode = getenv("ZI_TRACE_TIMERS") ? 1 : 0;
        if (tmode && tcount++ < 40)
          LOGI(TAG, "timer fire #%d: %s target=%08x interval=%.4f now=%.3f", tcount, selname, t->target,
               t->interval, now);
        uint32_t a[1] = {obj};
        objc_call(g_cpu, t->target, t->selector, 1, a);
      }
    }
    fired++;
  }
  if (fired) timer_compact();
  return fired;
}

/* -timerWithTimeInterval:target:selector:userInfo:repeats:
 *
 * NSTimeInterval is a double, so under the ARM (softfp) procedure call standard
 * it occupies r2:r3 (8-byte aligned); target/selector/userInfo/repeats follow on
 * the guest stack at arguments 4..7. */
static uint32_t ns_timer_create(Cpu *c, uint32_t cls, uint32_t sel, uint32_t lo, uint32_t hi) {
  (void)cls; (void)sel;
  uint64_t bits = ((uint64_t)hi << 32) | lo;
  double interval;
  memcpy(&interval, &bits, 8);
  if (getenv("ZI_TRACE_TIMER")) {
    LOGW(TAG, "timer args: r0=%08x r1=%08x r2=%08x r3=%08x sp=%08x | [sp]=%08x %08x %08x %08x %08x %08x",
         c->r[0], c->r[1], c->r[2], c->r[3], c->r[13], cpu_arg(c, 4), cpu_arg(c, 5), cpu_arg(c, 6),
         cpu_arg(c, 7), cpu_arg(c, 8), cpu_arg(c, 9));
  }
  gaddr target = cpu_arg(c, 4);
  gaddr selector = cpu_arg(c, 5);
  gaddr user = cpu_arg(c, 6);
  uint32_t repeats = cpu_arg(c, 7);
  if (!(interval > 0.0) || interval > 60.0) interval = 1.0 / 60.0;
  gaddr obj = host_timer_new(target, selector, user, interval, repeats != 0);
  LOGI(TAG, "NSTimer created: target=%08x sel=%s interval=%.4f repeats=%d", target,
       objc_selector_name(selector), interval, repeats != 0);
  return obj;
}
static uint32_t timer_invalidate(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  if (!self) return 0;
  SELF(HostTimer, self)->valid = false;
  return 0;
}
static uint32_t timer_valid(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return (self && SELF(HostTimer, self)->valid) ? 1 : 0;
}
static const ObjcMethod m_nstimer[] = {
    {"invalidate", timer_invalidate}, {"isValid", timer_valid},
};
static const ObjcMethod m_nstimer_class[] = {
    {"timerWithTimeInterval:target:selector:userInfo:repeats:", ns_timer_create},
    {"scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:", ns_timer_create},
};

static uint32_t thread_current(Cpu *c, uint32_t cls, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a2; (void)a3;
  static gaddr s_thread;
  if (!s_thread) s_thread = objc_new_object(g_cls_nsthread, 0);
  return s_thread;
}
static uint32_t thread_sleep(Cpu *c, uint32_t cls, uint32_t sel, uint32_t bits, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a3;
  float f;
  memcpy(&f, &bits, 4);
  if (f > 0 && f < 10.0f) plat_sleep_ms((int)(f * 1000.0f));
  return 0;
}
static uint32_t thread_ismain(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 1;
}
static const ObjcMethod m_nsthread[] = {{"isMainThread", thread_ismain}};
static const ObjcMethod m_nsthread_class[] = {
    {"currentThread", thread_current}, {"mainThread", thread_current},
    {"detachNewThreadSelector:toTarget:withObject:", thread_detach},
    {"sleepForTimeInterval:", thread_sleep},
};

static uint32_t runloop_current(Cpu *c, uint32_t cls, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a2; (void)a3;
  static gaddr s_loop;
  if (!s_loop) s_loop = objc_new_object(g_cls_nsrunloop, 0);
  return s_loop;
}
static uint32_t runloop_add_timer(Cpu *c, uint32_t self, uint32_t s, uint32_t timer, uint32_t mode) {
  (void)c; (void)self; (void)s; (void)timer; (void)mode;
  return 0;
}
static uint32_t runloop_run(Cpu *c, uint32_t self, uint32_t s, uint32_t until, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)until; (void)a3;
  host_timers_fire();
  return 0;
}
static const ObjcMethod m_nsrunloop[] = {
    {"addTimer:forMode:", runloop_add_timer},
    {"run", runloop_run},
    {"runMode:beforeDate:", runloop_run},
    {"runUntilDate:", runloop_run},
};
static const ObjcMethod m_nsrunloop_class[] = {
    {"currentRunLoop", runloop_current}, {"mainRunLoop", runloop_current},
};

/* ------------------------------------------------------------------------- */
/* Autorelease pool, user defaults, notification center                       */
/* ------------------------------------------------------------------------- */

static uint32_t pool_init(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  objc_pool_push();
  return self;
}
static uint32_t pool_drain(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  objc_pool_pop();
  return 0;
}
static const ObjcMethod m_nsautoreleasepool[] = {
    {"init", pool_init}, {"drain", pool_drain}, {"release", pool_drain},
};
static const ObjcMethod m_nsautoreleasepool_class[] = {{"alloc", obj_alloc}};

static gaddr g_defaults;
static uint32_t defaults_standard(Cpu *c, uint32_t cls, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a2; (void)a3;
  if (!g_defaults) g_defaults = objc_new_object(g_cls_nsuserdefaults, 0);
  return g_defaults;
}
static uint32_t defaults_get(Cpu *c, uint32_t self, uint32_t s, uint32_t key, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)key; (void)a3;
  return 0;
}
static uint32_t defaults_set(Cpu *c, uint32_t self, uint32_t s, uint32_t obj, uint32_t key) {
  (void)c; (void)self; (void)s; (void)obj; (void)key;
  return 0;
}
static uint32_t defaults_sync(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 1;
}
static const ObjcMethod m_nsuserdefaults[] = {
    {"objectForKey:", defaults_get}, {"stringForKey:", defaults_get},
    {"boolForKey:", defaults_get},   {"integerForKey:", defaults_get},
    {"floatForKey:", defaults_get},  {"doubleForKey:", defaults_get},
    {"setObject:forKey:", defaults_set}, {"setBool:forKey:", defaults_set},
    {"setInteger:forKey:", defaults_set}, {"synchronize", defaults_sync},
    {"removeObjectForKey:", defaults_set},
};
static const ObjcMethod m_nsuserdefaults_class[] = {{"standardUserDefaults", defaults_standard}};

static gaddr g_notification_center;
static uint32_t nc_default(Cpu *c, uint32_t cls, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a2; (void)a3;
  if (!g_notification_center) g_notification_center = objc_new_object(g_cls_nsnotificationcenter, 0);
  return g_notification_center;
}
static uint32_t nc_noop(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 0;
}

/* Real notification delivery: the guest registers observers and posts names;
 * UIKit also posts the standard UIApplication notifications at launch. */
#define MAX_OBSERVERS 64
typedef struct {
  gaddr observer;
  gaddr selector;
  gaddr name;   /* NSString or 0 for "any name" */
  gaddr object; /* sender filter or 0 */
} Observer;
static Observer g_observers[MAX_OBSERVERS];
static int g_nobservers;

static void name_of(gaddr str, char *buf, size_t n) {
  uint32_t len = 0;
  const char *p;
  buf[0] = 0;
  if (!str) return;
  p = string_data(str, &len);
  if (!p || !p[0]) {
    /* Unknown string class: fall back to the NSConstantString layout
     * { isa, flags, const char *text, unsigned length }. */
    const uint8_t *base = g_guest_mem->arena;
    uint32_t chars = *(uint32_t *)(base + str + 8);
    uint32_t clen = *(uint32_t *)(base + str + 12);
    if (chars && chars < g_guest_mem->size && clen < n) {
      p = (const char *)(base + chars);
      len = clen;
      if (p[0] >= 32 && p[0] < 127) {
        memcpy(buf, p, len);
        buf[len] = 0;
        return;
      }
    }
    return;
  }
  if (!len && p) {
    /* Some host strings carry no explicit length; use the NUL terminator. */
    size_t l = strlen(p);
    len = (uint32_t)(l > n - 1 ? n - 1 : l);
  }
  if (len > n - 1) len = (uint32_t)(n - 1);
  memcpy(buf, p, len);
  buf[len] = 0;
}

static uint32_t nc_add_observer(Cpu *c, uint32_t self, uint32_t sel, uint32_t observer,
                                uint32_t selector) {
  uint32_t name = cpu_arg(c, 4);
  uint32_t object = cpu_arg(c, 5);
  (void)self; (void)sel;
  if (g_nobservers >= MAX_OBSERVERS) return 0;
  g_observers[g_nobservers].observer = observer;
  g_observers[g_nobservers].selector = selector;
  g_observers[g_nobservers].name = name;
  g_observers[g_nobservers].object = object;
  g_nobservers++;
  {
    static int mode = -1;
    char nm[128];
    if (mode < 0) mode = getenv("ZI_TRACE_NOTIFY") ? 1 : 0;
    if (mode) {
      name_of(name, nm, sizeof nm);
      {
        const uint8_t *b = g_guest_mem->arena;
        uint32_t w0 = name ? *(uint32_t *)(b + name) : 0;
        uint32_t w1 = name ? *(uint32_t *)(b + name + 4) : 0;
        uint32_t w2 = name ? *(uint32_t *)(b + name + 8) : 0;
        LOGI(TAG, "addObserver %08x sel=%08x name=%08x [%08x %08x %08x] str=\"%s\" object=%08x "
                  "cls_nsstring=%08x cls_const=%08x",
             observer, selector, name, w0, w1, w2, name ? nm : "(any)", object, g_cls_nsstring,
             g_cls_nsconstantstring);
      }
    }
  }
  return 0;
}

/* Deliver a notification by name. `sender` (may be 0) filters per-object observers. */
/* Deferred notifications: the game usually registers its observer right after
 * calling -play, so a notification delivered synchronously from inside the call
 * is missed.  Queue it and deliver on the next frame instead (this is what the
 * Vita port's defer_notification does). */
#define MAX_DEFERRED_NOTIFS 8
static char g_deferred_notifs[MAX_DEFERRED_NOTIFS][64];
static int g_ndeferred;

void host_defer_notification(const char *name) {
  if (!name) return;
  for (int i = 0; i < g_ndeferred; i++)
    if (!strcmp(g_deferred_notifs[i], name)) return;
  if (g_ndeferred >= MAX_DEFERRED_NOTIFS) return;
  snprintf(g_deferred_notifs[g_ndeferred], sizeof(g_deferred_notifs[0]), "%s", name);
  g_ndeferred++;
}

void host_notifications_tick(void) {
  if (g_ndeferred == 0) return;
  char names[MAX_DEFERRED_NOTIFS][64];
  int n = g_ndeferred;
  memcpy(names, g_deferred_notifs, sizeof(names));
  g_ndeferred = 0;
  for (int i = 0; i < n; i++) host_post_notification(names[i]);
}

void host_post_notification(const char *name) {
  int delivered = 0;
  if (!name || !g_cpu) return;
  for (int i = 0; i < g_nobservers; i++) {
    char nm[128];
    if (g_observers[i].name) {
      name_of(g_observers[i].name, nm, sizeof nm);
      /* A name we cannot decode (e.g. a class object passed by the guest)
       * behaves as "any notification": deliver rather than silently drop. */
      if (nm[0] && strcmp(nm, name) != 0) continue;
    }
    if (g_observers[i].observer && g_observers[i].selector) {
      /* Observer selectors take one argument: the notification. Pass a string
       * object carrying the name so callbacks that inspect it do not fault. */
      uint32_t arg[1] = {host_nsstring(name)};
      objc_call(g_cpu, g_observers[i].observer, g_observers[i].selector, 1, arg);
      delivered++;
    }
  }
  {
    static int mode = -1;
    if (mode < 0) mode = getenv("ZI_TRACE_NOTIFY") ? 1 : 0;
    if (mode) LOGI(TAG, "post \"%s\" -> %d observer(s)", name, delivered);
  }
}

static uint32_t nc_post(Cpu *c, uint32_t self, uint32_t sel, uint32_t name, uint32_t object) {
  char nm[128];
  (void)c; (void)self; (void)sel; (void)object;
  name_of(name, nm, sizeof nm);
  host_post_notification(nm);
  return 0;
}
static const ObjcMethod m_nsnotificationcenter[] = {
    {"addObserver:selector:name:object:", nc_add_observer},
    {"removeObserver:", nc_noop},
    {"removeObserver:name:object:", nc_noop},
    {"postNotificationName:object:", nc_post},
    {"postNotificationName:object:userInfo:", nc_post},
};
static const ObjcMethod m_nsnotificationcenter_class[] = {{"defaultCenter", nc_default}};

/* ------------------------------------------------------------------------- */
/* Misc small classes                                                         */
/* ------------------------------------------------------------------------- */

static uint32_t charset_class(Cpu *c, uint32_t cls, uint32_t sel, uint32_t str, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)str; (void)a3;
  return objc_new_object(g_cls_nscharacterset, 4);
}
static uint32_t pred_class(Cpu *c, uint32_t cls, uint32_t sel, uint32_t fmt, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)fmt; (void)a3;
  return objc_new_object(g_cls_nspredicate, 4);
}
static uint32_t pred_eval(Cpu *c, uint32_t self, uint32_t s, uint32_t obj, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)obj; (void)a3;
  return 1;
}
static uint32_t scanner_class(Cpu *c, uint32_t cls, uint32_t sel, uint32_t str, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)str; (void)a3;
  gaddr obj = objc_new_object(g_cls_nsscanner, 8);
  if (!obj) return 0;
  *(uint32_t *)g2h(g_guest_mem, obj + 4) = str;
  objc_retain(str);
  return obj;
}
static uint32_t scanner_isatend(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 1;
}
static uint32_t scanner_scan(Cpu *c, uint32_t self, uint32_t s, uint32_t out, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)out; (void)a3;
  return 0;
}
static const ObjcMethod m_nsscanner[] = {
    {"scanInt:", scanner_scan},   {"scanFloat:", scanner_scan},
    {"scanString:intoString:", scanner_scan}, {"isAtEnd", scanner_isatend},
    {"scanLocation", scanner_scan}, {"setScanLocation:", scanner_scan},
};
static const ObjcMethod m_nsscanner_class[] = {{"scannerWithString:", scanner_class}};

static uint32_t indexpath_class(Cpu *c, uint32_t cls, uint32_t sel, uint32_t row, uint32_t section) {
  (void)c; (void)cls; (void)sel;
  gaddr obj = objc_new_object(g_cls_nsindexpath, 8);
  if (!obj) return 0;
  *(uint32_t *)g2h(g_guest_mem, obj + 4) = row;
  *(uint32_t *)g2h(g_guest_mem, obj + 8) = section;
  return obj;
}
static uint32_t indexpath_row(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self ? *(uint32_t *)g2h(g_guest_mem, self + 4) : 0;
}
static uint32_t indexpath_section(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self ? *(uint32_t *)g2h(g_guest_mem, self + 8) : 0;
}
static const ObjcMethod m_nsindexpath[] = {
    {"row", indexpath_row}, {"section", indexpath_section},
};
static const ObjcMethod m_nsindexpath_class[] = {
    {"indexPathForRow:inSection:", indexpath_class},
};

static uint32_t df_init(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return self;
}
static uint32_t df_string(Cpu *c, uint32_t self, uint32_t s, uint32_t date, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)date; (void)a3;
  return host_nsstring("1970-01-01 00:00:00");
}
static uint32_t df_noop(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return self;
}
static const ObjcMethod m_nsdateformatter[] = {
    {"setDateFormat:", df_noop}, {"stringFromDate:", df_string},
    {"dateFromString:", df_string}, {"setLocale:", df_noop},
};
static const ObjcMethod m_nsdateformatter_class[] = {{"alloc", obj_alloc}, {"init", df_init}};

static uint32_t fh_close(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return 0;
}
static const ObjcMethod m_nsfilehandle[] = {{"closeFile", fh_close}};
static const ObjcMethod m_nsfilehandle_class[] = {
    {"fileHandleForReadingAtPath:", fh_close},
    {"fileHandleForWritingAtPath:", fh_close},
};

static uint32_t locale_current(Cpu *c, uint32_t cls, uint32_t sel, uint32_t a2, uint32_t a3) {
  (void)c; (void)cls; (void)sel; (void)a2; (void)a3;
  static gaddr s_loc;
  if (!s_loc) s_loc = objc_new_object(g_cls_nslocale, 0);
  return s_loc;
}
static uint32_t locale_id(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)self; (void)s; (void)a2; (void)a3;
  return host_nsstring("en_US");
}
static const ObjcMethod m_nslocale[] = {
    {"localeIdentifier", locale_id}, {"objectForKey:", locale_id},
};
static const ObjcMethod m_nslocale_class[] = {{"currentLocale", locale_current}};

/* NSConstantString: reads the CoreFoundation layout directly. */
static uint32_t cstr_length(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self ? *(uint32_t *)(g_guest_mem->arena + self + 12) : 0;
}
static uint32_t cstr_utf8(Cpu *c, uint32_t self, uint32_t s, uint32_t a2, uint32_t a3) {
  (void)c; (void)s; (void)a2; (void)a3;
  return self ? *(uint32_t *)(g_guest_mem->arena + self + 8) : 0;
}
static const ObjcMethod m_nsconstantstring[] = {
    {"length", cstr_length}, {"UTF8String", cstr_utf8}, {"cString", cstr_utf8},
    {"cStringUsingEncoding:", cstr_utf8}, {"description", obj_self},
};
static const ObjcMethod m_nsconstantstring_class[] = {{"string", str_class_string}};

/* ------------------------------------------------------------------------- */
/* CoreFoundation C API                                                       */
/* ------------------------------------------------------------------------- */

static uint32_t cf_absolute_time(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a0; (void)a1; (void)a2; (void)a3;
  double t = (double)time(NULL) - 978307200.0; /* 2001-01-01 reference date */
  uint64_t bits;
  memcpy(&bits, &t, 8);
  cpu_set_result64(c, bits);
  return (uint32_t)bits;
}
static uint32_t cf_release(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a1; (void)a2; (void)a3;
  (void)a0;
  return 0;
}
static uint32_t cf_array_create(Cpu *c, uint32_t alloc, uint32_t cap, uint32_t a2, uint32_t a3) {
  (void)c; (void)alloc; (void)cap; (void)a2; (void)a3;
  HostArray *a = host_array_new(g_cls_nsmutablearray, 8, true);
  return a ? h2g(g_guest_mem, a) : 0;
}
static uint32_t cf_array_append(Cpu *c, uint32_t arr, uint32_t value, uint32_t a2, uint32_t a3) {
  (void)c; (void)a2; (void)a3;
  if (arr && value) host_array_add(arr, value);
  return 0;
}
static uint32_t cf_array_count(Cpu *c, uint32_t arr, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a1; (void)a2; (void)a3;
  return arr ? SELF(HostArray, arr)->count : 0;
}
static uint32_t cf_array_value_at(Cpu *c, uint32_t arr, uint32_t index, uint32_t a2, uint32_t a3) {
  (void)c; (void)a2; (void)a3;
  if (!arr) return 0;
  HostArray *a = SELF(HostArray, arr);
  if (index >= a->count) return 0;
  return *(uint32_t *)(g_guest_mem->arena + a->items + index * 4);
}
static uint32_t cf_array_remove_all(Cpu *c, uint32_t arr, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a1; (void)a2; (void)a3;
  if (arr) SELF(HostArray, arr)->count = 0;
  return 0;
}
static uint32_t cf_bundle_main(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  return bundle_main(c, 0, 0, 0, 0);
}
static uint32_t cf_bundle_value(Cpu *c, uint32_t bundle, uint32_t key, uint32_t a2, uint32_t a3) {
  (void)c; (void)a2; (void)a3;
  (void)bundle;
  return bundle_info(c, 0, 0, key, 0);
}
static uint32_t cf_bundle_version(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  return 0x00010000; /* 1.0.0 packed */
}

/* ------------------------------------------------------------------------- */
/* Registration                                                               */
/* ------------------------------------------------------------------------- */

void iosrt_register_foundation(void) {
  g_cls_nsobject = objc_register_class("NSObject", NULL, sizeof(HostObj), m_nsobject,
                                       (int)(sizeof(m_nsobject) / sizeof(m_nsobject[0])));
  objc_register_class_methods("NSObject", m_nsobject_class,
                              (int)(sizeof(m_nsobject_class) / sizeof(m_nsobject_class[0])));
  g_cls_nsstring = objc_register_class("NSString", "NSObject", sizeof(HostString), m_nsstring,
                                       (int)(sizeof(m_nsstring) / sizeof(m_nsstring[0])));
  objc_register_class_methods("NSString", m_nsstring_class,
                              (int)(sizeof(m_nsstring_class) / sizeof(m_nsstring_class[0])));
  g_cls_nsmutablestring = objc_register_class("NSMutableString", "NSString", sizeof(HostString),
                                              m_nsmutablestring,
                                              (int)(sizeof(m_nsmutablestring) / sizeof(m_nsmutablestring[0])));
  g_cls_nsarray = objc_register_class("NSArray", "NSObject", sizeof(HostArray), m_nsarray,
                                      (int)(sizeof(m_nsarray) / sizeof(m_nsarray[0])));
  objc_register_class_methods("NSArray", m_nsarray_class,
                              (int)(sizeof(m_nsarray_class) / sizeof(m_nsarray_class[0])));
  g_cls_nsmutablearray = objc_register_class("NSMutableArray", "NSArray", sizeof(HostArray),
                                             m_nsmutablearray,
                                             (int)(sizeof(m_nsmutablearray) / sizeof(m_nsmutablearray[0])));
  objc_register_class_methods("NSMutableArray", m_nsmutablearray_class,
                              (int)(sizeof(m_nsmutablearray_class) / sizeof(m_nsmutablearray_class[0])));
  g_cls_nsdictionary = objc_register_class("NSDictionary", "NSObject", sizeof(HostDict), m_nsdictionary,
                                           (int)(sizeof(m_nsdictionary) / sizeof(m_nsdictionary[0])));
  objc_register_class_methods("NSDictionary", m_nsdictionary_class,
                              (int)(sizeof(m_nsdictionary_class) / sizeof(m_nsdictionary_class[0])));
  g_cls_nsmutabledictionary = objc_register_class(
      "NSMutableDictionary", "NSDictionary", sizeof(HostDict), m_nsmutabledictionary,
      (int)(sizeof(m_nsmutabledictionary) / sizeof(m_nsmutabledictionary[0])));
  objc_register_class_methods("NSMutableDictionary", m_nsmutabledictionary_class,
                              (int)(sizeof(m_nsmutabledictionary_class) / sizeof(m_nsmutabledictionary_class[0])));
  g_cls_nsdata = objc_register_class("NSData", "NSObject", sizeof(HostData), m_nsdata,
                                     (int)(sizeof(m_nsdata) / sizeof(m_nsdata[0])));
  objc_register_class_methods("NSData", m_nsdata_class,
                              (int)(sizeof(m_nsdata_class) / sizeof(m_nsdata_class[0])));
  g_cls_nsmutabledata = objc_register_class("NSMutableData", "NSData", sizeof(HostData), m_nsdata,
                                            (int)(sizeof(m_nsdata) / sizeof(m_nsdata[0])));
  objc_register_class_methods("NSMutableData", m_nsdata_class,
                              (int)(sizeof(m_nsdata_class) / sizeof(m_nsdata_class[0])));
  g_cls_nsnumber = objc_register_class("NSNumber", "NSObject", sizeof(HostNumber), m_nsnumber,
                                       (int)(sizeof(m_nsnumber) / sizeof(m_nsnumber[0])));
  objc_register_class_methods("NSNumber", m_nsnumber_class,
                              (int)(sizeof(m_nsnumber_class) / sizeof(m_nsnumber_class[0])));
  g_cls_nsdate = objc_register_class("NSDate", "NSObject", sizeof(HostDate), m_nsdate,
                                     (int)(sizeof(m_nsdate) / sizeof(m_nsdate[0])));
  objc_register_class_methods("NSDate", m_nsdate_class,
                              (int)(sizeof(m_nsdate_class) / sizeof(m_nsdate_class[0])));
  g_cls_nsurl = objc_register_class("NSURL", "NSObject", 12, m_nsurl,
                                    (int)(sizeof(m_nsurl) / sizeof(m_nsurl[0])));
  objc_register_class_methods("NSURL", m_nsurl_class,
                              (int)(sizeof(m_nsurl_class) / sizeof(m_nsurl_class[0])));
  g_cls_nsurlrequest = objc_register_class("NSURLRequest", "NSObject", 16, m_nserror, 0);
  g_cls_nsmutableurlrequest = objc_register_class("NSMutableURLRequest", "NSURLRequest", 16, m_nserror, 0);
  g_cls_nsurlconnection = objc_register_class("NSURLConnection", "NSObject", 16, m_nserror, 0);
  g_cls_nserror = objc_register_class("NSError", "NSObject", 16, m_nserror,
                                      (int)(sizeof(m_nserror) / sizeof(m_nserror[0])));
  g_cls_nsfilemanager = objc_register_class("NSFileManager", "NSObject", sizeof(HostObj),
                                            m_nsfilemanager,
                                            (int)(sizeof(m_nsfilemanager) / sizeof(m_nsfilemanager[0])));
  objc_register_class_methods("NSFileManager", m_nsfilemanager_class,
                              (int)(sizeof(m_nsfilemanager_class) / sizeof(m_nsfilemanager_class[0])));
  g_cls_nsbundle = objc_register_class("NSBundle", "NSObject", sizeof(HostObj), m_nsbundle,
                                       (int)(sizeof(m_nsbundle) / sizeof(m_nsbundle[0])));
  objc_register_class_methods("NSBundle", m_nsbundle_class,
                              (int)(sizeof(m_nsbundle_class) / sizeof(m_nsbundle_class[0])));
  g_cls_nstimer = objc_register_class("NSTimer", "NSObject", sizeof(HostTimer), m_nstimer,
                                      (int)(sizeof(m_nstimer) / sizeof(m_nstimer[0])));
  objc_register_class_methods("NSTimer", m_nstimer_class,
                              (int)(sizeof(m_nstimer_class) / sizeof(m_nstimer_class[0])));
  g_cls_nsrunloop = objc_register_class("NSRunLoop", "NSObject", sizeof(HostObj), m_nsrunloop,
                                        (int)(sizeof(m_nsrunloop) / sizeof(m_nsrunloop[0])));
  objc_register_class_methods("NSRunLoop", m_nsrunloop_class,
                              (int)(sizeof(m_nsrunloop_class) / sizeof(m_nsrunloop_class[0])));
  g_cls_nsthread = objc_register_class("NSThread", "NSObject", sizeof(HostObj), m_nsthread,
                                       (int)(sizeof(m_nsthread) / sizeof(m_nsthread[0])));
  objc_register_class_methods("NSThread", m_nsthread_class,
                              (int)(sizeof(m_nsthread_class) / sizeof(m_nsthread_class[0])));
  g_cls_nsautoreleasepool = objc_register_class("NSAutoreleasePool", "NSObject", sizeof(HostObj),
                                                m_nsautoreleasepool,
                                                (int)(sizeof(m_nsautoreleasepool) / sizeof(m_nsautoreleasepool[0])));
  objc_register_class_methods("NSAutoreleasePool", m_nsautoreleasepool_class,
                              (int)(sizeof(m_nsautoreleasepool_class) / sizeof(m_nsautoreleasepool_class[0])));
  g_cls_nsuserdefaults = objc_register_class("NSUserDefaults", "NSObject", sizeof(HostObj),
                                             m_nsuserdefaults,
                                             (int)(sizeof(m_nsuserdefaults) / sizeof(m_nsuserdefaults[0])));
  objc_register_class_methods("NSUserDefaults", m_nsuserdefaults_class,
                              (int)(sizeof(m_nsuserdefaults_class) / sizeof(m_nsuserdefaults_class[0])));
  g_cls_nsnotificationcenter = objc_register_class(
      "NSNotificationCenter", "NSObject", sizeof(HostObj), m_nsnotificationcenter,
      (int)(sizeof(m_nsnotificationcenter) / sizeof(m_nsnotificationcenter[0])));
  objc_register_class_methods("NSNotificationCenter", m_nsnotificationcenter_class,
                              (int)(sizeof(m_nsnotificationcenter_class) / sizeof(m_nsnotificationcenter_class[0])));
  g_cls_nscharacterset = objc_register_class("NSCharacterSet", "NSObject", sizeof(HostObj), NULL, 0);
  objc_register_class_methods("NSCharacterSet", (const ObjcMethod[]){ {"characterSetWithCharactersInString:", charset_class} }, 1);
  g_cls_nspredicate = objc_register_class("NSPredicate", "NSObject", sizeof(HostObj), m_nserror, 0);
  objc_register_class_methods("NSPredicate", (const ObjcMethod[]){ {"predicateWithFormat:", pred_class} }, 1);
  g_cls_nsscanner = objc_register_class("NSScanner", "NSObject", 12, m_nsscanner,
                                        (int)(sizeof(m_nsscanner) / sizeof(m_nsscanner[0])));
  objc_register_class_methods("NSScanner", m_nsscanner_class,
                              (int)(sizeof(m_nsscanner_class) / sizeof(m_nsscanner_class[0])));
  g_cls_nsindexpath = objc_register_class("NSIndexPath", "NSObject", 12, m_nsindexpath,
                                          (int)(sizeof(m_nsindexpath) / sizeof(m_nsindexpath[0])));
  objc_register_class_methods("NSIndexPath", m_nsindexpath_class,
                              (int)(sizeof(m_nsindexpath_class) / sizeof(m_nsindexpath_class[0])));
  g_cls_nsdateformatter = objc_register_class("NSDateFormatter", "NSObject", sizeof(HostObj),
                                              m_nsdateformatter,
                                              (int)(sizeof(m_nsdateformatter) / sizeof(m_nsdateformatter[0])));
  objc_register_class_methods("NSDateFormatter", m_nsdateformatter_class,
                              (int)(sizeof(m_nsdateformatter_class) / sizeof(m_nsdateformatter_class[0])));
  g_cls_nsfilehandle = objc_register_class("NSFileHandle", "NSObject", sizeof(HostObj), m_nsfilehandle,
                                           (int)(sizeof(m_nsfilehandle) / sizeof(m_nsfilehandle[0])));
  objc_register_class_methods("NSFileHandle", m_nsfilehandle_class,
                              (int)(sizeof(m_nsfilehandle_class) / sizeof(m_nsfilehandle_class[0])));
  g_cls_nsassertionhandler = objc_register_class("NSAssertionHandler", "NSObject", sizeof(HostObj), NULL, 0);
  g_cls_nslocale = objc_register_class("NSLocale", "NSObject", sizeof(HostObj), m_nslocale,
                                       (int)(sizeof(m_nslocale) / sizeof(m_nslocale[0])));
  objc_register_class_methods("NSLocale", m_nslocale_class,
                              (int)(sizeof(m_nslocale_class) / sizeof(m_nslocale_class[0])));
  g_cls_nsconstantstring = objc_register_class("NSConstantString", "NSString", 16, m_nsconstantstring,
                                               (int)(sizeof(m_nsconstantstring) / sizeof(m_nsconstantstring[0])));
  objc_register_class_methods("NSConstantString", m_nsconstantstring_class,
                              (int)(sizeof(m_nsconstantstring_class) / sizeof(m_nsconstantstring_class[0])));

  /* C API. */
  hle_register("NSLog", (HleFn)NULL);
  hle_register("NSClassFromString", (HleFn)NULL);
  hle_register_data("__CFConstantStringClassReference", g_cls_nsconstantstring);
  hle_register_data("kCFAllocatorDefault", 0);
  hle_register_data("kCFRunLoopDefaultMode", host_nsstring("kCFRunLoopDefaultMode"));
  hle_register_data("kCFBundleVersionKey", host_nsstring("CFBundleVersion"));
  hle_register_data("NSFileModificationDate", host_nsstring("NSFileModificationDate"));
  hle_register_data("NSErrorFailingURLStringKey", host_nsstring("NSErrorFailingURLStringKey"));
  hle_register_data("NSLocaleCountryCode", host_nsstring("US"));
  hle_register("CFAbsoluteTimeGetCurrent", cf_absolute_time);
  hle_register("CFRelease", cf_release);
  hle_register("CFArrayCreateMutable", cf_array_create);
  hle_register("CFArrayAppendValue", cf_array_append);
  hle_register("CFArrayGetCount", cf_array_count);
  hle_register("CFArrayGetValueAtIndex", cf_array_value_at);
  hle_register("CFArrayRemoveAllValues", cf_array_remove_all);
  hle_register("CFBundleGetMainBundle", cf_bundle_main);
  hle_register("CFBundleGetValueForInfoDictionaryKey", cf_bundle_value);
  hle_register("CFBundleGetVersionNumber", cf_bundle_version);

  LOGI(TAG, "Foundation classes registered");
}

/* Simple NSClassFromString/NSLog implementations need the runtime's dispatch. */
uint32_t host_send(gaddr recv, const char *sel, int nargs, ...) {
  va_list ap;
  uint32_t args[8] = {0};
  va_start(ap, nargs);
  for (int i = 0; i < nargs && i < 8; i++) args[i] = va_arg(ap, uint32_t);
  va_end(ap);
  gaddr selptr = objc_selector(sel);
  return objc_call(g_cpu, recv, selptr, nargs, args);
}
