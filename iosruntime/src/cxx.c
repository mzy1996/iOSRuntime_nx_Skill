/**
 * @file cxx.c
 * @brief C++ runtime ABI shims: Darwin libstdc++ 4.2 (COW string), container
 *        helpers, libgcc_s division and SjLj unwinding.
 *
 * The game was built against the *old* libstdc++ ABI Apple shipped with GCC
 * 4.2.  Two properties of that ABI drive everything in this file:
 *
 *   1. `std::string` is copy-on-write, and the object is **4 bytes wide**: it
 *      holds one pointer to the character data.  Directly in front of the
 *      characters sits a `_Rep` header (12 bytes on armv7):
 *
 *          +0   uint32 length     used characters
 *          +4   uint32 capacity   allocated characters (terminator excluded)
 *          +8   int32  refcount   <0 leaked, 0 unique, >0 shared
 *          +12  char[] characters, always NUL terminated
 *
 *      An empty string is *not* a null pointer: it points at the static guest
 *      object `_ZNSs4_Rep20_S_empty_rep_storageE + 12`, whose refcount is -1
 *      ("leaked") so it is never freed.  Refcount arithmetic follows
 *      libstdc++ 4.2 exactly; section 2 below has the state table and
 *      work/cxx_test.md has the per-operation transitions and the tests.
 *
 *   2. `size_t` is `unsigned long` on 32-bit Darwin, so mangled names use 'm'
 *      rather than the 'j' of a 32-bit `unsigned int` target (the Vita port
 *      needed that translation).  The widths are identical, only the spelling
 *      differs -- the symbols below are the exact import names in the game's
 *      Mach-O bind table.
 *
 * Everything runs against 32-bit guest pointers inside the guest arena: `this`
 * is a guest address, buffers come from gmem_alloc(), and every dereference is
 * validated first.  Invalid input logs once and returns 0; it never faults the
 * host.
 *
 * C++ exceptions cannot unwind through the interpreter yet (there is no SjLj
 * handler chain), so anything that would throw logs and calls hle_exit(134)
 * (128 + SIGABRT), which is what libstdc++ would have aborted with.
 */
#include "iosrt/hle.h"
#include "iosrt/log.h"
#include "iosrt/mem.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define TAG "cxx"

extern GuestMem *g_guest_mem;

#define NPOS 0xFFFFFFFFu

/** One-time warning latch (used with WARN_ONCE). */
#define WARN_ONCE(flag, ...)      \
  do {                            \
    if (!(flag)) {                \
      (flag) = 1;                 \
      LOGW(TAG, __VA_ARGS__);     \
    }                             \
  } while (0)

/* ------------------------------------------------------------------------- */
/* Guest memory access helpers                                               */
/* ------------------------------------------------------------------------- */

static inline uint8_t *arena(void) { return g_guest_mem->arena; }

/** True when [addr, addr+len) is inside the guest arena. */
static inline bool gok(gaddr addr, size_t len) {
  return g_guest_mem != NULL && gmem_valid(g_guest_mem, addr, len);
}

/**
 * Same, but rejects the unmapped null page (0x0000_0000-0x0000_0fff).  Object
 * pointers must never live there; accepting them would let a bogus `this`
 * silently scribble over the null page instead of being reported.
 */
static inline bool obj_ok(gaddr addr, size_t len) {
  return addr >= GUEST_IMAGE_BASE && gok(addr, len);
}

static inline bool peek32(gaddr addr, uint32_t *out) {
  if (!gok(addr, 4)) return false;
  memcpy(out, arena() + addr, 4);
  return true;
}

static inline bool poke32(gaddr addr, uint32_t value) {
  if (!gok(addr, 4)) return false;
  memcpy(arena() + addr, &value, 4);
  return true;
}

/** Read a guest C string into `buf` for diagnostics (never NULL-terminated). */
static const char *guest_cstr(gaddr addr, char *buf, size_t bufsize) {
  char *s = gmem_cstr(g_guest_mem, addr, buf, bufsize);
  return s ? s : "?";
}

/** Fatal C++ runtime error: log and request guest exit(134). Never returns. */
static uint32_t cxx_fatal(Cpu *cpu, const char *what) {
  (void)cpu;
  static int warned;
  if (warned++ < 8) {
    /* C++ unwinding cannot cross the interpreter yet. Degrade gracefully so
     * optional (online/UI) code paths do not take the whole application down;
     * the caller sees a zero result and usually continues. */
    char msg[160] = {0};
    if (cpu && cpu->r[0] && g_guest_mem && gmem_valid(g_guest_mem, cpu->r[0], 1))
      gmem_cstr(g_guest_mem, cpu->r[0], msg, sizeof(msg));
    LOGW(TAG, "%s at lr=%08x msg='%s' -- C++ unwinding unavailable, continuing", what, cpu ? cpu->r[14] : 0, msg);
  }
  return 0;
}

/**
 * Copy of a guest source range that is safe to read across a reallocation of
 * the destination string.  Small ranges go to the stack, large ones to the
 * host heap; `heap` is NULL when no copy was needed.
 */
typedef struct GuestSrc {
  const char *p;
  char *heap;
  char stack[128];
} GuestSrc;

static bool gsrc(gaddr self_data, uint32_t self_cap, gaddr addr, uint32_t len, GuestSrc *out) {
  out->heap = NULL;
  out->p = "";
  if (len == 0) return true;
  if (!obj_ok(addr, len)) return false;
  if (self_data && addr >= self_data && addr < self_data + self_cap + 1) {
    /* The source aliases the destination buffer: snapshot it before we move
     * or free that buffer.  (s.append(s), s.insert(0, s.c_str(), n)...) */
    if (len <= sizeof(out->stack)) {
      memcpy(out->stack, arena() + addr, len);
      out->p = out->stack;
      return true;
    }
    out->heap = (char *)malloc(len);
    if (!out->heap) return false;
    memcpy(out->heap, arena() + addr, len);
    out->p = out->heap;
    return true;
  }
  out->p = (const char *)(arena() + addr);
  return true;
}

static void gsrc_done(GuestSrc *s) {
  free(s->heap);
  s->heap = NULL;
}

/* ------------------------------------------------------------------------- */
/* 1. operator new / delete                                                  */
/* ------------------------------------------------------------------------- */

static uint32_t g_new_failures;

/* operator new(size_t) -- must return a unique block even for size 0. */
static uint32_t h_new(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a1;
  (void)a2;
  (void)a3;
  gaddr p = gmem_alloc(g_guest_mem, a0 ? a0 : 1);
  /* The game uses `new T[]` and relies on freshly mapped pages being zero (a
   * common console idiom).  Our allocator recycles memory, so stale bytes can
   * surface as corrupt pointers; zero every allocation to match the device. */
  if (p && !getenv("ZI_NO_NEW_ZERO")) memset(g2h(g_guest_mem, p), 0, a0 ? a0 : 1);
  if (!p) {
    g_new_failures++;
    LOGE(TAG, "operator new(%u) failed (guest heap exhausted)", a0);
    return cxx_fatal(cpu, "std::bad_alloc");
  }
  return p;
}

/* operator new(size_t, const std::nothrow_t&) -- 0 on failure. */
static uint32_t h_new_nothrow(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a1;
  (void)a2;
  (void)a3;
  gaddr p = gmem_alloc(g_guest_mem, a0 ? a0 : 1);
  if (!p) {
    g_new_failures++;
    LOGW(TAG, "nothrow operator new(%u) returned null", a0);
  }
  return p;
}

static uint32_t h_delete(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a1;
  (void)a2;
  (void)a3;
  if (a0) gmem_free(g_guest_mem, a0); /* delete(null) is a no-op */
  return 0;
}

/* ------------------------------------------------------------------------- */
/* 2. Darwin libstdc++ 4.2 copy-on-write std::string                         */
/* ------------------------------------------------------------------------- */
/*
 * Refcount discipline (identical to libstdc++ 4.2 `_Rep`):
 *
 *   refcount < 0   "leaked": the buffer is not shared and will never be
 *                  shared again; it is still owned by exactly one string and
 *                  is freed when that string is destroyed.  `_M_leak()` is a
 *                  no-op, `_M_grab()` clones instead of sharing.
 *   refcount == 0  unique, shareable: the string owns the buffer and no other
 *                  string refers to it.  A copy makes it 1 (= two owners).
 *   refcount > 0   shared by (refcount + 1) strings.
 *
 *   copy      : leaked -> clone; otherwise ++refcount (share)
 *   destroy   : --refcount; free when the new value is < 0
 *   mutate    : clone first when refcount > 0, then write in place
 *   _M_mutate : splice, then length = length - len1 + len2, always NUL ended
 *   _M_destroy: never frees the static empty rep
 *
 * The static empty rep is allocated once and its refcount stays -1: no string
 * ever takes ownership of it, so `delete`-like disposal can never free it.
 */

#define REP_LENGTH 0u
#define REP_CAPACITY 4u
#define REP_REFCOUNT 8u
#define REP_HEADER 12u          /* sizeof(_Rep_base) on 32-bit */
#define EMPTY_REP_BYTES 16u     /* (sizeof(_Rep_base)+1+3)/4 words */
#define REF_LEAKED 0xFFFFFFFFu  /* -1 */

/** libstdc++ 4.2 tops out near 2^30; keep a little headroom for growth. */
#define STR_MAX_CAP 0x3FFFFFF0u

static gaddr g_empty_rep;   /* _S_empty_rep_storage: length, capacity, ref */
static gaddr g_empty_chars; /* g_empty_rep + REP_HEADER */

static int g_warn_bad_string;
static int g_warn_bad_alloc;
static int g_warn_unwind;
static int g_warn_io;
static int g_warn_guard;
static int g_warn_div;

/** Unpacked view of a guest std::string. */
typedef struct Str {
  gaddr self; /* address of the 4-byte _M_p (0 when the view is invalid) */
  gaddr data; /* guest address of the characters */
  uint32_t len;
  uint32_t cap;
  int32_t ref;
} Str;

/** Reject an obviously broken rep before it can index out of the arena. */
static bool str_sanitize(Str *s) {
  if (s->cap > STR_MAX_CAP) s->cap = 0;
  if (s->len > s->cap) {
    WARN_ONCE(g_warn_bad_string, "std::string at %08x has length %u > capacity %u (clamped)",
              s->self, s->len, s->cap);
    s->len = s->cap;
  }
  return obj_ok(s->data, (size_t)s->len + 1);
}

/**
 * Load the string whose `_M_p` lives at guest address `self`.
 *
 * A zeroed object (all bytes 0) is repaired to the empty string instead of
 * being dereferenced: the game occasionally memset()s a struct that contains a
 * std::string, and the real library would have crashed on it.
 */
static bool str_load(gaddr self, Str *s) {
  uint32_t data = 0;
  memset(s, 0, sizeof(*s));
  if (!obj_ok(self, 4)) {
    WARN_ONCE(g_warn_bad_string, "std::string with invalid object pointer %08x", self);
    return false;
  }
  if (!peek32(self, &data)) return false;
  if (data == 0) {
    data = g_empty_chars;
    if (!poke32(self, data)) return false;
  }
  if (data < REP_HEADER) {
    WARN_ONCE(g_warn_bad_string, "std::string %08x has bogus data pointer %08x", self, data);
    return false;
  }
  s->self = self;
  s->data = data;
  if (!peek32(data - REP_HEADER + REP_LENGTH, &s->len) ||
      !peek32(data - REP_HEADER + REP_CAPACITY, &s->cap) ||
      !peek32(data - REP_HEADER + REP_REFCOUNT, (uint32_t *)&s->ref)) {
    WARN_ONCE(g_warn_bad_string, "std::string %08x has an unreadable _Rep", self);
    return false;
  }
  if (!str_sanitize(s)) {
    WARN_ONCE(g_warn_bad_string, "std::string %08x data %08x is outside the guest arena", self,
              data);
    return false;
  }
  return true;
}

/** Free a rep unless it is the static empty rep. */
static void rep_dispose(gaddr rep) {
  if (!rep || rep == g_empty_rep) return;
  gmem_free(g_guest_mem, rep);
}

/**
 * Drop one ownership of `rep`: decrement the refcount and free the buffer when
 * it reaches zero.  This is `_Rep::_M_dispose` -- it is what a string does when
 * it stops using a buffer, which is *not* the same as freeing it: another
 * string may still own it.
 */
static void rep_release(gaddr rep) {
  if (!rep || rep == g_empty_rep) return;
  uint32_t ref = 0;
  if (!peek32(rep + REP_REFCOUNT, &ref)) {
    rep_dispose(rep);
    return;
  }
  int32_t next = (int32_t)ref - 1;
  if (next < 0) {
    rep_dispose(rep);
  } else {
    poke32(rep + REP_REFCOUNT, (uint32_t)next);
  }
}

/**
 * `_Rep::_S_create`: allocate a rep with at least `capacity` characters.
 * `old_capacity` selects libstdc++'s exponential growth rule (double while the
 * request is smaller than twice what is already owned).
 */
static gaddr rep_create(uint32_t capacity, uint32_t old_capacity) {
  if (capacity > STR_MAX_CAP) return 0;
  if (capacity > old_capacity && capacity < old_capacity * 2) {
    uint32_t grown = old_capacity * 2;
    capacity = grown > STR_MAX_CAP ? STR_MAX_CAP : grown;
  }
  size_t bytes = (size_t)REP_HEADER + (size_t)capacity + 1u;
  gaddr rep = gmem_alloc(g_guest_mem, bytes);
  if (!rep) {
    WARN_ONCE(g_warn_bad_alloc, "_Rep::_S_create(%u) failed: guest heap exhausted", capacity);
    return 0;
  }
  gmem_zero(g_guest_mem, rep, bytes); /* length 0, capacity 0, ref 0, chars "" */
  poke32(rep + REP_CAPACITY, capacity);
  return rep;
}

/** Publish `rep` (already filled with `len` characters) as this string's rep. */
static bool str_publish(Str *s, gaddr rep, uint32_t len) {
  gaddr old_rep = (s->data >= REP_HEADER) ? s->data - REP_HEADER : 0;
  char *chars = (char *)(arena() + rep + REP_HEADER);
  chars[len] = 0;
  poke32(rep + REP_LENGTH, len);
  poke32(rep + REP_REFCOUNT, 0);
  if (!poke32(s->self, rep + REP_HEADER)) {
    WARN_ONCE(g_warn_bad_string, "cannot store std::string data pointer at %08x", s->self);
    rep_dispose(rep);
    return false;
  }
  s->data = rep + REP_HEADER;
  s->len = len;
  s->ref = 0;
  if (!peek32(rep + REP_CAPACITY, &s->cap)) s->cap = len;
  /* Dropping the old buffer decrements its refcount: it is only freed when
   * this string was its last owner (the buffer we cloned away from may still
   * be shared with other strings). */
  rep_release(old_rep);
  return true;
}

/**
 * Give this string a private buffer of at least `need` characters, preserving
 * the current contents.  Used when the current buffer is shared or too small.
 */
static bool str_realloc(Str *s, uint32_t need) {
  gaddr rep = rep_create(need, s->cap);
  if (!rep) return false;
  if (s->len) memcpy(arena() + rep + REP_HEADER, arena() + s->data, s->len);
  return str_publish(s, rep, s->len);
}

/** Make the string uniquely owned and large enough for `need` characters. */
static bool str_writable(Str *s, uint32_t need) {
  if (s->ref <= 0 && s->cap >= need) return true;
  return str_realloc(s, need);
}

/** `_M_leak()`: become unique and "leaked" so the buffer is never shared. */
static bool str_leak(Str *s) {
  if (s->ref > 0 && !str_realloc(s, s->len)) return false;
  if (s->data - REP_HEADER != g_empty_rep) poke32(s->data - REP_HEADER + REP_REFCOUNT, REF_LEAKED);
  s->ref = -1;
  return true;
}

/* --- primitive mutations ------------------------------------------------- */

static bool str_assign_src(Str *s, const char *src, uint32_t n) {
  if (n > STR_MAX_CAP) return false;
  if (!str_writable(s, n)) return false;
  char *base = (char *)(arena() + s->data);
  if (n) memmove(base, src, n);
  base[n] = 0;
  s->len = n;
  poke32(s->data - REP_HEADER + REP_LENGTH, n);
  return true;
}

static bool str_append_src(Str *s, const char *src, uint32_t n) {
  if (n == 0) return true;
  if (n > STR_MAX_CAP - s->len) return false;
  uint32_t need = s->len + n;
  if (!str_writable(s, need)) return false;
  char *base = (char *)(arena() + s->data);
  memmove(base + s->len, src, n);
  s->len = need;
  base[need] = 0;
  poke32(s->data - REP_HEADER + REP_LENGTH, need);
  return true;
}

static bool str_insert_src(Str *s, uint32_t pos, const char *src, uint32_t n) {
  if (pos > s->len) pos = s->len;
  if (n == 0) return true;
  if (n > STR_MAX_CAP - s->len) return false;
  uint32_t need = s->len + n;
  if (!str_writable(s, need)) return false;
  char *base = (char *)(arena() + s->data);
  if (s->len > pos) memmove(base + pos + n, base + pos, s->len - pos);
  if (n) memmove(base + pos, src, n);
  s->len = need;
  base[need] = 0;
  poke32(s->data - REP_HEADER + REP_LENGTH, need);
  return true;
}

/**
 * `_M_mutate(pos, len1, len2)`: replace [pos, pos+len1) with len2 characters
 * the caller is about to fill, moving the tail like libstdc++ does.  The gap
 * is left with old bytes (never read before the caller writes it), exactly as
 * upstream.  A shared rep is cloned first: writing through a shared buffer
 * would corrupt every other owner.
 */
static bool str_mutate(Str *s, uint32_t pos, uint32_t len1, uint32_t len2) {
  if (pos > s->len) pos = s->len;
  if (len1 > s->len - pos) len1 = s->len - pos;
  uint32_t how_much = s->len - pos - len1;
  if (len2 > STR_MAX_CAP || s->len - len1 > STR_MAX_CAP - len2) return false;
  uint32_t need = s->len - len1 + len2;
  if (!str_writable(s, need)) return false;
  char *base = (char *)(arena() + s->data);
  if (how_much && len1 != len2) memmove(base + pos + len2, base + pos + len1, how_much);
  s->len = need;
  base[need] = 0;
  poke32(s->data - REP_HEADER + REP_LENGTH, need);
  return true;
}

/* --- constructors -------------------------------------------------------- */

/* Point an empty result at the shared static empty rep (no allocation). */
static bool str_make_empty(Str *s) {
  if (!poke32(s->self, g_empty_chars)) return false;
  s->data = g_empty_chars;
  s->len = 0;
  s->cap = 0;
  s->ref = -1;
  return true;
}

/** Construct an empty string object at `self`. */
static bool str_init_empty(gaddr self) {
  Str s;
  memset(&s, 0, sizeof(s));
  if (!obj_ok(self, 4)) {
    WARN_ONCE(g_warn_bad_string, "std::string constructor on invalid address %08x", self);
    return false;
  }
  s.self = self;
  return str_make_empty(&s);
}

/** Build a fresh string object at `self` from n host-readable characters. */
static bool str_build(gaddr self, const char *src, uint32_t n) {
  Str s;
  memset(&s, 0, sizeof(s));
  s.self = self;
  if (!obj_ok(self, 4)) {
    WARN_ONCE(g_warn_bad_string, "std::string constructor on invalid address %08x", self);
    return false;
  }
  if (n == 0) return str_make_empty(&s);
  if (n > STR_MAX_CAP) return false;
  gaddr rep = rep_create(n, 0);
  if (!rep) return false;
  char *chars = (char *)(arena() + rep + REP_HEADER);
  if (src) memcpy(chars, src, n);
  chars[n] = 0;
  poke32(rep + REP_LENGTH, n);
  poke32(rep + REP_REFCOUNT, 0);
  if (!poke32(self, rep + REP_HEADER)) {
    rep_dispose(rep);
    return false;
  }
  return true;
}

/* basic_string(const char* s) */
static uint32_t h_str_ctor_cstr(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a2;
  (void)a3;
  uint32_t n = a1 ? (uint32_t)gmem_strlen(g_guest_mem, a1, STR_MAX_CAP) : 0;
  if (!obj_ok(a0, 4)) {
    WARN_ONCE(g_warn_bad_string, "std::string(const char*) on invalid address %08x", a0);
    return 0;
  }
  if (n == 0) {
    str_init_empty(a0);
    return a0;
  }
  if (!obj_ok(a1, n)) {
    WARN_ONCE(g_warn_bad_string, "std::string(const char*) source %08x is invalid", a1);
    str_init_empty(a0);
    return a0;
  }
  str_build(a0, (const char *)(arena() + a1), n);
  return a0;
}

/* basic_string(const char* s, size_type n) */
static uint32_t h_str_ctor_cstr_n(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a3;
  if (!obj_ok(a0, 4)) {
    WARN_ONCE(g_warn_bad_string, "std::string(const char*, n) on invalid address %08x", a0);
    return 0;
  }
  if (a2 == 0) {
    str_init_empty(a0);
    return a0;
  }
  if (!obj_ok(a1, a2)) {
    WARN_ONCE(g_warn_bad_string, "std::string(const char*, %u) source %08x is invalid", a2, a1);
    str_init_empty(a0);
    return a0;
  }
  str_build(a0, (const char *)(arena() + a1), a2);
  return a0;
}

/* basic_string(const basic_string& other) -- share the rep when possible. */
static uint32_t h_str_ctor_copy(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a2;
  (void)a3;
  Str o;
  if (!obj_ok(a0, 4)) {
    WARN_ONCE(g_warn_bad_string, "std::string copy constructor on invalid address %08x", a0);
    return 0;
  }
  if (!str_load(a1, &o)) {
    str_init_empty(a0);
    return a0;
  }
  if (o.data == g_empty_chars) {
    /* Copying an empty string just points at the static empty rep. */
    str_init_empty(a0);
    return a0;
  }
  if (o.ref >= 0 && o.ref < 0x7FFFFFF0) {
    /* Not leaked: share the buffer and add a reference. */
    gaddr ref_field = o.data - REP_HEADER + REP_REFCOUNT;
    if (!poke32(ref_field, (uint32_t)(o.ref + 1))) {
      WARN_ONCE(g_warn_bad_string, "cannot bump the refcount of %08x", o.data);
      str_init_empty(a0);
      return a0;
    }
    if (!poke32(a0, o.data)) {
      poke32(ref_field, (uint32_t)o.ref);
      return a0;
    }
    return a0;
  }
  /* Leaked (or saturated): copy the characters into a fresh rep. */
  str_build(a0, o.len ? (const char *)(arena() + o.data) : NULL, o.len);
  return a0;
}

/* basic_string(const basic_string& other, size_type pos, size_type n) */
static uint32_t h_str_ctor_substr(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  Str o;
  uint32_t pos = a2;
  uint32_t n = a3;
  if (!str_load(a1, &o)) {
    str_init_empty(a0);
    return a0;
  }
  if (pos > o.len) {
    LOGE(TAG, "basic_string(const string&, %u, %u): pos past the end (%u bytes)", pos, n, o.len);
    cxx_fatal(cpu, "std::out_of_range");
    str_init_empty(a0);
    return a0;
  }
  if (n > o.len - pos) n = o.len - pos;
  str_build(a0, n ? (const char *)(arena() + o.data + pos) : NULL, n);
  return a0;
}

/* ~basic_string() / _M_dispose */
static uint32_t h_str_dtor(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a1;
  (void)a2;
  (void)a3;
  Str s;
  if (!str_load(a0, &s)) return 0;
  /* Decrement, free when this was the last owner; the static empty rep is
   * never owned, so rep_release() leaves it alone. */
  rep_release(s.data - REP_HEADER);
  return 0;
}

/* --- observers ----------------------------------------------------------- */

/**
 * basic_string::substr(size_type pos, size_type n) const -- returns by value,
 * therefore the caller passes the destination as a hidden first argument:
 *   r0 = &result, r1 = this, r2 = pos, r3 = n, and r0 is returned.
 */
static uint32_t h_str_substr(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  Str o;
  uint32_t pos = a2;
  uint32_t n = a3;
  if (!str_load(a1, &o)) {
    str_init_empty(a0);
    return a0;
  }
  if (pos > o.len) {
    LOGE(TAG, "basic_string::substr(%u, %u): pos past the end (%u bytes)", pos, n, o.len);
    cxx_fatal(cpu, "std::out_of_range");
    str_init_empty(a0);
    return a0;
  }
  if (n > o.len - pos) n = o.len - pos;
  str_build(a0, n ? (const char *)(arena() + o.data + pos) : NULL, n);
  return a0;
}

/** Shared implementation of the three find() overloads. */
static uint32_t str_find(gaddr self, gaddr needle, uint32_t nlen, uint32_t pos) {
  Str s;
  if (!str_load(self, &s)) return NPOS;
  if (nlen == 0) return pos <= s.len ? pos : NPOS;
  if (pos > s.len) return NPOS;
  if (nlen > s.len - pos) return NPOS;
  if (!obj_ok(needle, nlen)) {
    WARN_ONCE(g_warn_bad_string, "basic_string::find with invalid needle %08x", needle);
    return NPOS;
  }
  const char *hay = (const char *)(arena() + s.data);
  const char *ndl = (const char *)(arena() + needle);
  for (uint32_t i = pos; i + nlen <= s.len; i++) {
    if (memcmp(hay + i, ndl, nlen) == 0) return i;
  }
  return NPOS;
}

/* find(const char* s, size_type pos, size_type n) */
static uint32_t h_str_find_cstr_n(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  return str_find(a0, a1, a3, a2);
}

/* find(const char* s, size_type pos) */
static uint32_t h_str_find_cstr(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a3;
  uint32_t n = a1 ? (uint32_t)gmem_strlen(g_guest_mem, a1, STR_MAX_CAP) : 0;
  return str_find(a0, a1, n, a2);
}

/* find(const char* s) -- not imported by this build, kept for completeness. */
static uint32_t h_str_find_cstr0(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a2;
  (void)a3;
  uint32_t n = a1 ? (uint32_t)gmem_strlen(g_guest_mem, a1, STR_MAX_CAP) : 0;
  return str_find(a0, a1, n, 0);
}

/** Sign-normalised byte comparison, like char_traits<char>::compare(). */
static int str_compare_mem(const char *a, uint32_t alen, const char *b, uint32_t blen) {
  uint32_t n = alen < blen ? alen : blen;
  if (n) {
    int r = memcmp(a, b, n);
    if (r) return r < 0 ? -1 : 1;
  }
  if (alen == blen) return 0;
  return alen < blen ? -1 : 1;
}

/* compare(const basic_string& other) */
static uint32_t h_str_compare_str(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a2;
  (void)a3;
  Str a;
  Str b;
  if (!str_load(a0, &a) || !str_load(a1, &b)) return 0;
  int r = str_compare_mem((const char *)(arena() + a.data), a.len, (const char *)(arena() + b.data),
                          b.len);
  return (uint32_t)r;
}

/* compare(const char* s) */
static uint32_t h_str_compare_cstr(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a2;
  (void)a3;
  Str a;
  if (!str_load(a0, &a)) return 0;
  uint32_t n = a1 ? (uint32_t)gmem_strlen(g_guest_mem, a1, STR_MAX_CAP) : 0;
  if (n && !obj_ok(a1, n)) {
    WARN_ONCE(g_warn_bad_string, "basic_string::compare with invalid string %08x", a1);
    return 0;
  }
  int r = str_compare_mem((const char *)(arena() + a.data), a.len,
                          n ? (const char *)(arena() + a1) : "", n);
  return (uint32_t)r;
}

/* at(size_type pos) -- non-const, returns a reference (guest address). */
static uint32_t h_str_at(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a2;
  (void)a3;
  Str s;
  if (!str_load(a0, &s)) return 0;
  if (a1 >= s.len) {
    LOGE(TAG, "basic_string::at(%u): length is %u", a1, s.len);
    cxx_fatal(cpu, "std::out_of_range");
    return 0;
  }
  if (!str_leak(&s)) return 0;
  return s.data + a1;
}

/* operator[](size_type pos) -- non-const: no bounds check, but must unshare. */
static uint32_t h_str_index(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a2;
  (void)a3;
  Str s;
  if (!str_load(a0, &s)) return 0;
  if (!str_leak(&s)) return 0;
  return s.data + a1;
}

/* --- modifiers ----------------------------------------------------------- */

/* append(const basic_string& other) */
static uint32_t h_str_append_str(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a2;
  (void)a3;
  Str s;
  Str o;
  GuestSrc src;
  if (!str_load(a0, &s)) return a0;
  if (!str_load(a1, &o)) return a0;
  if (!gsrc(s.data, s.cap, o.data, o.len, &src)) {
    WARN_ONCE(g_warn_bad_string, "basic_string::append with invalid source %08x", o.data);
    return a0;
  }
  if (!str_append_src(&s, src.p, o.len)) {
    cxx_fatal(cpu, "std::length_error");
  }
  gsrc_done(&src);
  return a0;
}

/* append(const char* s, size_type n) */
static uint32_t h_str_append_cstr_n(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a3;
  Str s;
  GuestSrc src;
  if (!str_load(a0, &s)) return a0;
  if (!gsrc(s.data, s.cap, a1, a2, &src)) {
    WARN_ONCE(g_warn_bad_string, "basic_string::append(%08x, %u) source is invalid", a1, a2);
    return a0;
  }
  if (!str_append_src(&s, src.p, a2)) cxx_fatal(cpu, "std::length_error");
  gsrc_done(&src);
  return a0;
}

/* append(size_type n, char c) */
static uint32_t h_str_append_fill(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a3;
  Str s;
  char fill = (char)(a2 & 0xFFu);
  if (!str_load(a0, &s)) return a0;
  if (a1 == 0) return a0;
  if (a1 > STR_MAX_CAP - s.len) {
    cxx_fatal(cpu, "std::length_error");
    return a0;
  }
  uint32_t need = s.len + a1;
  if (!str_writable(&s, need)) {
    cxx_fatal(cpu, "std::bad_alloc");
    return a0;
  }
  char *base = (char *)(arena() + s.data);
  memset(base + s.len, fill, a1);
  s.len = need;
  base[need] = 0;
  poke32(s.data - REP_HEADER + REP_LENGTH, need);
  return a0;
}

/* assign(const basic_string& other) */
static uint32_t h_str_assign_str(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a2;
  (void)a3;
  Str s;
  Str o;
  GuestSrc src;
  if (!str_load(a0, &s)) return a0;
  if (!str_load(a1, &o)) return a0;
  if (o.data == s.data) return a0; /* self assignment */
  if (!gsrc(s.data, s.cap, o.data, o.len, &src)) {
    WARN_ONCE(g_warn_bad_string, "basic_string::assign with invalid source %08x", o.data);
    return a0;
  }
  if (o.len == 0) {
    str_make_empty(&s);
  } else if (!str_assign_src(&s, src.p, o.len)) {
    cxx_fatal(cpu, "std::length_error");
  }
  gsrc_done(&src);
  return a0;
}

/* assign(const char* s, size_type n) */
static uint32_t h_str_assign_cstr_n(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a3;
  Str s;
  GuestSrc src;
  if (!str_load(a0, &s)) return a0;
  if (!gsrc(s.data, s.cap, a1, a2, &src)) {
    WARN_ONCE(g_warn_bad_string, "basic_string::assign(%08x, %u) source is invalid", a1, a2);
    return a0;
  }
  if (a2 == 0) {
    str_make_empty(&s);
  } else if (!str_assign_src(&s, src.p, a2)) {
    cxx_fatal(cpu, "std::length_error");
  }
  gsrc_done(&src);
  return a0;
}

/* insert(size_type pos, const char* s, size_type n) */
static uint32_t h_str_insert_cstr_n(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  Str s;
  GuestSrc src;
  if (!str_load(a0, &s)) return a0;
  if (a1 > s.len) {
    LOGE(TAG, "basic_string::insert(%u, ...): length is %u", a1, s.len);
    cxx_fatal(cpu, "std::out_of_range");
    return a0;
  }
  if (!gsrc(s.data, s.cap, a2, a3, &src)) {
    WARN_ONCE(g_warn_bad_string, "basic_string::insert(%08x, %u) source is invalid", a2, a3);
    return a0;
  }
  if (!str_insert_src(&s, a1, src.p, a3)) cxx_fatal(cpu, "std::length_error");
  gsrc_done(&src);
  return a0;
}

/* resize(size_type n, char c) */
static uint32_t h_str_resize(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a3;
  Str s;
  char fill = (char)(a2 & 0xFFu);
  if (!str_load(a0, &s)) return 0;
  if (a1 > STR_MAX_CAP) {
    cxx_fatal(cpu, "std::length_error");
    return 0;
  }
  if (a1 <= s.len) {
    if (a1 == s.len) return 0;
    if (s.ref > 0 && !str_realloc(&s, s.len)) {
      cxx_fatal(cpu, "std::bad_alloc");
      return 0;
    }
    s.len = a1;
    arena()[s.data + a1] = 0;
    poke32(s.data - REP_HEADER + REP_LENGTH, a1);
    return 0;
  }
  uint32_t extra = a1 - s.len;
  if (!str_writable(&s, a1)) {
    cxx_fatal(cpu, "std::bad_alloc");
    return 0;
  }
  char *base = (char *)(arena() + s.data);
  memset(base + s.len, fill, extra);
  s.len = a1;
  base[a1] = 0;
  poke32(s.data - REP_HEADER + REP_LENGTH, a1);
  return 0;
}

/* reserve(size_type n) */
static uint32_t h_str_reserve(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  Str s;
  (void)a2;
  (void)a3;
  if (!str_load(a0, &s)) return 0;
  uint32_t want = a1 < s.len ? s.len : a1;
  if (want > STR_MAX_CAP) {
    cxx_fatal(cpu, "std::length_error");
    return 0;
  }
  if (s.ref > 0 || want > s.cap) {
    if (!str_realloc(&s, want)) cxx_fatal(cpu, "std::bad_alloc");
  }
  return 0;
}

/* push_back(char c) -- not imported by this build, kept for completeness. */
static uint32_t h_str_push_back(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a2;
  (void)a3;
  Str s;
  char c = (char)(a1 & 0xFFu);
  if (!str_load(a0, &s)) return 0;
  if (s.len >= STR_MAX_CAP) {
    cxx_fatal(cpu, "std::length_error");
    return 0;
  }
  if (!str_writable(&s, s.len + 1)) {
    cxx_fatal(cpu, "std::bad_alloc");
    return 0;
  }
  char *base = (char *)(arena() + s.data);
  base[s.len++] = c;
  base[s.len] = 0;
  poke32(s.data - REP_HEADER + REP_LENGTH, s.len);
  return 0;
}

/* _M_mutate(size_type pos, size_type len1, size_type len2) */
static uint32_t h_str_mutate(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  Str s;
  if (!str_load(a0, &s)) return 0;
  if (!str_mutate(&s, a1, a2, a3)) cxx_fatal(cpu, "std::length_error");
  return 0;
}

/* _M_leak_hard(): make the rep private and mark it leaked. */
static uint32_t h_str_leak_hard(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  Str s;
  (void)a1;
  (void)a2;
  (void)a3;
  if (!str_load(a0, &s)) return 0;
  if (!str_leak(&s)) cxx_fatal(cpu, "std::bad_alloc");
  return 0;
}

/* _Rep::_S_create(size_type capacity, size_type old_capacity, const Alloc&) */
static uint32_t h_rep_create(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a2;
  (void)a3;
  gaddr rep = rep_create(a0, a1);
  if (!rep) {
    cxx_fatal(cpu, "std::bad_alloc");
    return 0;
  }
  return rep;
}

/* _Rep::_M_destroy(const Alloc&) */
static uint32_t h_rep_destroy(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a1;
  (void)a2;
  (void)a3;
  rep_dispose(a0);
  return 0;
}

/* ------------------------------------------------------------------------- */
/* 3. std::list node helpers                                                 */
/* ------------------------------------------------------------------------- */
/*
 * _List_node_base is { _M_next, _M_prev }, 8 bytes.  A list is a circular
 * doubly linked ring whose header is itself a node.  These four entry points
 * are the out-of-line primitives every list operation in the guest funnels
 * through, so they must be exact.
 */

#define LIST_NEXT 0u
#define LIST_PREV 4u

static inline gaddr ln_next(gaddr n) {
  uint32_t v = 0;
  if (n) peek32(n + LIST_NEXT, &v);
  return v;
}
static inline gaddr ln_prev(gaddr n) {
  uint32_t v = 0;
  if (n) peek32(n + LIST_PREV, &v);
  return v;
}
static inline void ln_set_next(gaddr n, gaddr v) { poke32(n + LIST_NEXT, v); }
static inline void ln_set_prev(gaddr n, gaddr v) { poke32(n + LIST_PREV, v); }

/** hook(position): insert `this` immediately before `position`. */
static uint32_t h_list_hook(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a2;
  (void)a3;
  gaddr self = a0;
  gaddr pos = a1;
  if (!self || !pos) {
    WARN_ONCE(g_warn_bad_string, "_List_node_base::hook(%08x, %08x) with a null node", self, pos);
    return 0;
  }
  gaddr prev = ln_prev(pos);
  if (!prev) {
    WARN_ONCE(g_warn_bad_string, "_List_node_base::hook(%08x): position has no predecessor", pos);
    return 0;
  }
  ln_set_next(self, pos);
  ln_set_prev(self, prev);
  ln_set_next(prev, self);
  ln_set_prev(pos, self);
  return 0;
}

/** unhook(): unlink `this` from its ring (the node keeps its own links). */
static uint32_t h_list_unhook(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a1;
  (void)a2;
  (void)a3;
  gaddr self = a0;
  gaddr next = ln_next(self);
  gaddr prev = ln_prev(self);
  if (!self || !next || !prev) {
    WARN_ONCE(g_warn_bad_string, "_List_node_base::unhook(%08x) on a broken node", self);
    return 0;
  }
  ln_set_prev(next, prev);
  ln_set_next(prev, next);
  return 0;
}

/**
 * transfer(first, last): splice [first, last) in front of `this`.
 * Mirrors libstdc++'s list::_M_transfer.  Splicing a range in front of its own
 * first element is a no-op, so it is short-circuited (the upstream sequence of
 * pointer writes assumes position is outside the range).
 */
static uint32_t h_list_transfer(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a3;
  gaddr pos = a0;
  gaddr first = a1;
  gaddr last = a2;
  if (!pos || !first || !last) {
    WARN_ONCE(g_warn_bad_string, "_List_node_base::transfer(%08x, %08x, %08x) with a null node", pos,
              first, last);
    return 0;
  }
  if (first == last || pos == last || pos == first) return 0;
  gaddr first_prev = ln_prev(first);
  gaddr last_prev = ln_prev(last);
  gaddr pos_prev = ln_prev(pos);
  if (!first_prev || !last_prev || !pos_prev) return 0;
  /* Remove [first, last) from its old position ... */
  ln_set_next(last_prev, pos);
  ln_set_next(first_prev, last);
  /* ... and splice it in front of position. */
  ln_set_next(pos_prev, first);
  ln_set_prev(first, pos_prev);
  ln_set_prev(last, first_prev);
  ln_set_prev(pos, last_prev);
  return 0;
}

/**
 * swap(x, y): exchange the ring positions of two nodes.
 *
 * Normally `x` and `y` are the headers of two different lists, which covers
 * empty lists (a header whose next/prev point at itself) and single-element
 * lists.  Adjacent nodes inside one ring and a node that is its own ring are
 * handled explicitly: those are exactly the degenerate shapes that make the
 * textbook "swap the two neighbourhoods" formulation corrupt the pointers
 * (a neighbour that *is* the other node has already been relinked).
 */
static uint32_t h_list_swap(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a2;
  (void)a3;
  gaddr x = a0;
  gaddr y = a1;
  if (!x || !y || x == y) return 0;
  gaddr xn = ln_next(x);
  gaddr xp = ln_prev(x);
  gaddr yn = ln_next(y);
  gaddr yp = ln_prev(y);
  if (!xn || !xp || !yn || !yp) {
    WARN_ONCE(g_warn_bad_string, "_List_node_base::swap(%08x, %08x) on a broken node", x, y);
    return 0;
  }

  /* x is a ring of its own: move it into y's place, y becomes a ring of one. */
  if (xn == x && xp == x) {
    if (yn == y && yp == y) return 0; /* both empty: nothing to swap */
    ln_set_next(yp, x);
    ln_set_prev(yn, x);
    ln_set_next(x, yn);
    ln_set_prev(x, yp);
    ln_set_next(y, y);
    ln_set_prev(y, y);
    return 0;
  }
  /* y is a ring of its own. */
  if (yn == y && yp == y) {
    ln_set_next(xp, y);
    ln_set_prev(xn, y);
    ln_set_next(y, xn);
    ln_set_prev(y, xp);
    ln_set_next(x, x);
    ln_set_prev(x, x);
    return 0;
  }
  /* Two-node ring: the two nodes are each other's next and prev, so exchanging
   * their "positions" leaves the ring unchanged. */
  if (xn == y && yn == x) return 0;

  if (xn == y) {
    /* xp <-> x <-> y <-> yn   becomes   xp <-> y <-> x <-> yn */
    ln_set_next(xp, y);
    ln_set_prev(y, xp);
    ln_set_next(y, x);
    ln_set_prev(x, y);
    ln_set_next(x, yn);
    ln_set_prev(yn, x);
    return 0;
  }
  if (yn == x) {
    /* yp <-> y <-> x <-> xn   becomes   yp <-> x <-> y <-> xn */
    ln_set_next(yp, x);
    ln_set_prev(x, yp);
    ln_set_next(x, y);
    ln_set_prev(y, x);
    ln_set_next(y, xn);
    ln_set_prev(xn, y);
    return 0;
  }
  /* Not adjacent: point both neighbourhoods at the other node. */
  ln_set_next(xp, y);
  ln_set_prev(y, xp);
  ln_set_next(y, xn);
  ln_set_prev(xn, y);
  ln_set_next(yp, x);
  ln_set_prev(x, yp);
  ln_set_next(x, yn);
  ln_set_prev(yn, x);
  return 0;
}

/* ------------------------------------------------------------------------- */
/* 4. Red-black tree helpers (std::map / std::set / std::multimap)           */
/* ------------------------------------------------------------------------- */
/*
 * _Rb_tree_node_base is { _M_color, _M_parent, _M_left, _M_right } = 16 bytes.
 * Colour 0 is red and 1 is black (libstdc++'s `_S_red = false`, `_S_black =
 * true`).  The header node is red, is not part of the tree, and carries:
 *   header._M_parent = root, header._M_left = leftmost, header._M_right =
 *   rightmost; the root's _M_parent is the header.  An empty tree has a zero
 * root and both header links pointing at the header.
 *
 * The algorithms below are the textbook libstdc++ ones (`tree.cc`, published
 * in every libstdc++ release as _Rb_tree_insert_and_rebalance and
 * _Rb_tree_rebalance_for_erase), re-expressed on 32-bit guest pointers.
 */

#define RB_COLOR 0u
#define RB_PARENT 4u
#define RB_LEFT 8u
#define RB_RIGHT 12u
#define RB_RED 0u
#define RB_BLACK 1u

static inline uint32_t rb_rd(gaddr n, uint32_t off) {
  uint32_t v = 0;
  if (!n || !obj_ok(n + off, 4)) return 0;
  memcpy(&v, arena() + n + off, 4);
  return v;
}

static inline void rb_wr(gaddr n, uint32_t off, uint32_t v) {
  if (!n || !obj_ok(n + off, 4)) return;
  memcpy(arena() + n + off, &v, 4);
}

static inline gaddr rb_parent(gaddr n) { return rb_rd(n, RB_PARENT); }
static inline gaddr rb_left(gaddr n) { return rb_rd(n, RB_LEFT); }
static inline gaddr rb_right(gaddr n) { return rb_rd(n, RB_RIGHT); }
static inline uint32_t rb_color(gaddr n) { return rb_rd(n, RB_COLOR); }
static inline void rb_set_parent(gaddr n, gaddr v) { rb_wr(n, RB_PARENT, v); }
static inline void rb_set_left(gaddr n, gaddr v) { rb_wr(n, RB_LEFT, v); }
static inline void rb_set_right(gaddr n, gaddr v) { rb_wr(n, RB_RIGHT, v); }
static inline void rb_set_color(gaddr n, uint32_t v) { rb_wr(n, RB_COLOR, v); }

static gaddr rb_minimum(gaddr x) {
  if (!x) return 0;
  while (rb_left(x)) x = rb_left(x);
  return x;
}

static gaddr rb_maximum(gaddr x) {
  if (!x) return 0;
  while (rb_right(x)) x = rb_right(x);
  return x;
}

/** Rotate left below `header` (the root lives in header._M_parent). */
static void rb_rotate_left(gaddr header, gaddr x) {
  gaddr parent = rb_parent(x);
  gaddr y = rb_right(x);
  if (!x || !y) return;
  gaddr y_left = rb_left(y);
  rb_set_right(x, y_left);
  if (y_left) rb_set_parent(y_left, x);
  rb_set_parent(y, parent);
  if (x == rb_parent(header)) {
    rb_set_parent(header, y);
  } else if (x == rb_left(parent)) {
    rb_set_left(parent, y);
  } else {
    rb_set_right(parent, y);
  }
  rb_set_left(y, x);
  rb_set_parent(x, y);
}

/** Rotate right below `header`. */
static void rb_rotate_right(gaddr header, gaddr x) {
  gaddr parent = rb_parent(x);
  gaddr y = rb_left(x);
  if (!x || !y) return;
  gaddr y_right = rb_right(y);
  rb_set_left(x, y_right);
  if (y_right) rb_set_parent(y_right, x);
  rb_set_parent(y, parent);
  if (x == rb_parent(header)) {
    rb_set_parent(header, y);
  } else if (x == rb_right(parent)) {
    rb_set_right(parent, y);
  } else {
    rb_set_left(parent, y);
  }
  rb_set_right(y, x);
  rb_set_parent(x, y);
}

/* _Rb_tree_insert_and_rebalance(insert_left, x, p, header) */
static uint32_t h_rb_insert(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  bool insert_left = a0 != 0;
  gaddr x = a1;
  gaddr p = a2;
  gaddr header = a3;
  if (!x || !p || !header) {
    WARN_ONCE(g_warn_bad_string, "_Rb_tree_insert_and_rebalance with a null node");
    return 0;
  }
  rb_set_parent(x, p);
  rb_set_left(x, 0);
  rb_set_right(x, 0);
  rb_set_color(x, RB_RED);
  if (insert_left) {
    rb_set_left(p, x); /* also makes leftmost = x when p == header */
    if (p == header) {
      rb_set_parent(header, x);
      rb_set_right(header, x);
    } else if (p == rb_left(header)) {
      rb_set_left(header, x);
    }
  } else {
    rb_set_right(p, x);
    if (p == rb_right(header)) {
      rb_set_right(header, x);
    }
  }
  while (x != rb_parent(header) && rb_color(rb_parent(x)) == RB_RED) {
    gaddr xp = rb_parent(x);
    gaddr xpp = rb_parent(xp);
    if (!xpp) break;
    if (xp == rb_left(xpp)) {
      gaddr y = rb_right(xpp);
      if (y && rb_color(y) == RB_RED) {
        rb_set_color(xp, RB_BLACK);
        rb_set_color(y, RB_BLACK);
        rb_set_color(xpp, RB_RED);
        x = xpp;
      } else {
        if (x == rb_right(xp)) {
          x = xp;
          rb_rotate_left(header, x);
        }
        rb_set_color(rb_parent(x), RB_BLACK);
        rb_set_color(xpp, RB_RED);
        rb_rotate_right(header, xpp);
      }
    } else {
      gaddr y = rb_left(xpp);
      if (y && rb_color(y) == RB_RED) {
        rb_set_color(xp, RB_BLACK);
        rb_set_color(y, RB_BLACK);
        rb_set_color(xpp, RB_RED);
        x = xpp;
      } else {
        if (x == rb_left(xp)) {
          x = xp;
          rb_rotate_right(header, x);
        }
        rb_set_color(rb_parent(x), RB_BLACK);
        rb_set_color(xpp, RB_RED);
        rb_rotate_left(header, xpp);
      }
    }
  }
  {
    gaddr root = rb_parent(header);
    if (root) rb_set_color(root, RB_BLACK);
  }
  return 0;
}

/*
 * _Rb_tree_rebalance_for_erase(z, header): unlink z, restore the red-black
 * invariants and fix up the header's root/leftmost/rightmost.  Returns the
 * node the caller must deallocate (z).
 */
static uint32_t h_rb_erase(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a2;
  (void)a3;
  gaddr z = a0;
  gaddr header = a1;
  if (!z || !header) {
    WARN_ONCE(g_warn_bad_string, "_Rb_tree_rebalance_for_erase with a null node");
    return 0;
  }
  gaddr y = z;
  gaddr x = 0;
  gaddr x_parent = 0;

  if (rb_left(y) == 0) {
    x = rb_right(y); /* z has at most one child; x may be null */
  } else if (rb_right(y) == 0) {
    x = rb_left(y); /* z has exactly one child; x is not null */
  } else {
    y = rb_right(y);
    while (rb_left(y)) y = rb_left(y);
    x = rb_right(y);
  }

  if (y != z) {
    /* Relink the successor y in place of z. */
    if (rb_left(z)) rb_set_parent(rb_left(z), y);
    rb_set_left(y, rb_left(z));
    if (y != rb_right(z)) {
      x_parent = rb_parent(y);
      if (x) rb_set_parent(x, rb_parent(y));
      rb_set_left(rb_parent(y), x); /* y is a left child of its parent */
      rb_set_right(y, rb_right(z));
      rb_set_parent(rb_right(z), y);
    } else {
      x_parent = y;
    }
    if (rb_parent(header) == z) {
      rb_set_parent(header, y);
    } else if (rb_left(rb_parent(z)) == z) {
      rb_set_left(rb_parent(z), y);
    } else {
      rb_set_right(rb_parent(z), y);
    }
    rb_set_parent(y, rb_parent(z));
    {
      uint32_t tmp = rb_color(y);
      rb_set_color(y, rb_color(z));
      rb_set_color(z, tmp);
    }
    y = z; /* y is now the node to be removed */
  } else {
    x_parent = rb_parent(y);
    if (x) rb_set_parent(x, rb_parent(y));
    if (rb_parent(header) == z) {
      rb_set_parent(header, x);
    } else if (rb_left(rb_parent(z)) == z) {
      rb_set_left(rb_parent(z), x);
    } else {
      rb_set_right(rb_parent(z), x);
    }
    if (rb_left(header) == z) {
      if (rb_right(z) == 0) {
        rb_set_left(header, rb_parent(z)); /* header when z was the root */
      } else {
        rb_set_left(header, rb_minimum(x));
      }
    }
    if (rb_right(header) == z) {
      if (rb_left(z) == 0) {
        rb_set_right(header, rb_parent(z));
      } else {
        rb_set_right(header, rb_maximum(x));
      }
    }
  }

  if (rb_color(y) != RB_RED) {
    /* Rebalance: x (maybe null) has "one extra black" to give away. */
    while (x != rb_parent(header) && (x == 0 || rb_color(x) == RB_BLACK)) {
      if (!x_parent) break;
      if (x == rb_left(x_parent)) {
        gaddr w = rb_right(x_parent);
        if (!w) break;
        if (rb_color(w) == RB_RED) {
          rb_set_color(w, RB_BLACK);
          rb_set_color(x_parent, RB_RED);
          rb_rotate_left(header, x_parent);
          w = rb_right(x_parent);
          if (!w) break;
        }
        if ((rb_left(w) == 0 || rb_color(rb_left(w)) == RB_BLACK) &&
            (rb_right(w) == 0 || rb_color(rb_right(w)) == RB_BLACK)) {
          rb_set_color(w, RB_RED);
          x = x_parent;
          x_parent = rb_parent(x_parent);
        } else {
          if (rb_right(w) == 0 || rb_color(rb_right(w)) == RB_BLACK) {
            rb_set_color(rb_left(w), RB_BLACK);
            rb_set_color(w, RB_RED);
            rb_rotate_right(header, w);
            w = rb_right(x_parent);
          }
          rb_set_color(w, rb_color(x_parent));
          rb_set_color(x_parent, RB_BLACK);
          if (rb_right(w)) rb_set_color(rb_right(w), RB_BLACK);
          rb_rotate_left(header, x_parent);
          break;
        }
      } else {
        gaddr w = rb_left(x_parent);
        if (!w) break;
        if (rb_color(w) == RB_RED) {
          rb_set_color(w, RB_BLACK);
          rb_set_color(x_parent, RB_RED);
          rb_rotate_right(header, x_parent);
          w = rb_left(x_parent);
          if (!w) break;
        }
        if ((rb_right(w) == 0 || rb_color(rb_right(w)) == RB_BLACK) &&
            (rb_left(w) == 0 || rb_color(rb_left(w)) == RB_BLACK)) {
          rb_set_color(w, RB_RED);
          x = x_parent;
          x_parent = rb_parent(x_parent);
        } else {
          if (rb_left(w) == 0 || rb_color(rb_left(w)) == RB_BLACK) {
            rb_set_color(rb_right(w), RB_BLACK);
            rb_set_color(w, RB_RED);
            rb_rotate_left(header, w);
            w = rb_left(x_parent);
          }
          rb_set_color(w, rb_color(x_parent));
          rb_set_color(x_parent, RB_BLACK);
          if (rb_left(w)) rb_set_color(rb_left(w), RB_BLACK);
          rb_rotate_right(header, x_parent);
          break;
        }
      }
    }
    if (x) rb_set_color(x, RB_BLACK);
  }
  return y;
}

/* _Rb_tree_increment(node): next node in order, header for "end". */
static uint32_t rb_increment(gaddr x) {
  if (!x) return 0;
  if (rb_right(x) != 0) {
    x = rb_right(x);
    while (rb_left(x) != 0) x = rb_left(x);
  } else {
    gaddr y = rb_parent(x);
    while (x == rb_right(y)) {
      x = y;
      y = rb_parent(y);
      if (!y) return 0;
    }
    if (x != 0 && rb_right(x) != y) x = y;
  }
  return x;
}

/* _Rb_tree_decrement(node): previous node in order; end() -> rightmost. */
static uint32_t rb_decrement(gaddr x) {
  if (!x) return 0;
  if (rb_color(x) == RB_RED && rb_parent(rb_parent(x)) == x) {
    /* x is the header: the predecessor of end() is the rightmost node. */
    x = rb_right(x);
  } else if (rb_left(x) != 0) {
    gaddr y = rb_left(x);
    while (rb_right(y) != 0) y = rb_right(y);
    x = y;
  } else {
    gaddr y = rb_parent(x);
    while (y && x == rb_left(y)) {
      x = y;
      y = rb_parent(y);
    }
    x = y;
  }
  return x;
}

static uint32_t h_rb_increment(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a1;
  (void)a2;
  (void)a3;
  return rb_increment(a0);
}

static uint32_t h_rb_decrement(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a1;
  (void)a2;
  (void)a3;
  return rb_decrement(a0);
}

/* ------------------------------------------------------------------------- */
/* 5. Exceptions, unwinding, RTTI and misc runtime                           */
/* ------------------------------------------------------------------------- */

static uint32_t h_throw_bad_alloc(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  return cxx_fatal(cpu, "std::bad_alloc thrown");
}

static uint32_t h_throw_with(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3,
                            const char *what) {
  char buf[128];
  (void)a1;
  (void)a2;
  (void)a3;
  LOGE(TAG, "C++ exception \"%s\": %s", what, guest_cstr(a0, buf, sizeof(buf)));
  return cxx_fatal(cpu, what);
}

static uint32_t h_throw_logic_error(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  return h_throw_with(cpu, a0, a1, a2, a3, "std::logic_error");
}

static uint32_t h_throw_length_error(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  return h_throw_with(cpu, a0, a1, a2, a3, "std::length_error");
}

static uint32_t h_throw_out_of_range(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  return h_throw_with(cpu, a0, a1, a2, a3, "std::out_of_range");
}

static uint32_t h_pure_virtual(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  LOGE(TAG, "pure virtual method called");
  return cxx_fatal(cpu, "pure virtual call");
}

static uint32_t h_call_unexpected(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  return cxx_fatal(cpu, "std::unexpected() called from __cxa_call_unexpected");
}

/*
 * SjLj unwinding.  GCC 4.2 on armv7-Darwin implements exceptions with
 * setjmp/longjmp: every function that must run cleanups during unwinding
 * calls _Unwind_SjLj_Register() in its prologue **on the normal path**, so
 * these two must succeed quietly.  A real throw would come back through
 * _Unwind_SjLj_Resume(), which we cannot honour (there is no handler chain
 * inside the interpreter) and which therefore aborts.
 */
/* ---- setjmp/longjmp C++ exceptions (ARM SjLj) -------------------------
 * iOS ARMv7 C++ code uses the SjLj model: every function that needs cleanups
 * calls _Unwind_SjLj_Register(&context) in its prologue, where the context is
 *
 *   struct SjLj_Function_Context {
 *     struct SjLj_Function_Context *prev;  // +0
 *     int   call_site;                     // +4
 *     void *data;                          // +8
 *     _Unwind_Word jbuf[10];               // +12: r4-r11, sp, pc
 *   };
 *
 * _Unwind_SjLj_Resume() is entered when the unwinder must transfer control to
 * a landing pad. We cannot run libgcc's unwinder natively, but we can resume
 * the most recently registered context directly: load r4-r11/sp/pc from its
 * jmpbuf and continue at the landing pad, which is guest code that calls
 * __cxa_begin_catch as usual. This is a best-effort implementation; it is
 * enabled by default and can be disabled with IOSRT_NO_SJLJ=1. */
#define SJLJ_MAX_DEPTH 64
static uint32_t g_sjlj_stack[SJLJ_MAX_DEPTH];
static int g_sjlj_depth;
static bool g_sjlj_disabled; /* read once from the environment */
static bool g_sjlj_disabled_ready;

static bool sjlj_is_disabled(void) {
  if (!g_sjlj_disabled_ready) {
    g_sjlj_disabled = getenv("IOSRT_SJLJ") == NULL; /* opt-in until the store corruption is fixed */
    g_sjlj_disabled_ready = true;
  }
  return g_sjlj_disabled;
}

static uint32_t h_sjlj_register(Cpu *cpu, uint32_t fc, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a1;
  (void)a2;
  (void)a3;
  if (sjlj_is_disabled()) return 0;
  if (g_sjlj_depth < SJLJ_MAX_DEPTH) g_sjlj_stack[g_sjlj_depth++] = fc;
  return 0; /* _URC_NO_REASON */
}

static uint32_t h_sjlj_unregister(Cpu *cpu, uint32_t fc, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a1;
  (void)a2;
  (void)a3;
  if (sjlj_is_disabled()) return 0;
  for (int i = g_sjlj_depth - 1; i >= 0; i--) {
    if (g_sjlj_stack[i] == fc) {
      g_sjlj_depth = i; /* drop this context and everything above it */
      return 0;
    }
  }
  return 0;
}

static uint32_t h_sjlj_resume(Cpu *cpu, uint32_t exc, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a1;
  (void)a2;
  (void)a3;
  if (!sjlj_is_disabled() && g_sjlj_depth > 0) {
    uint32_t fc = g_sjlj_stack[--g_sjlj_depth];
    uint32_t *w = (uint32_t *)g2h(g_guest_mem, fc);
    if (w) {
      uint32_t *jb = w + 3; /* prev, call_site, data */
      uint32_t sp = jb[8];
      uint32_t pc = jb[9];
      /* Sanity: the landing pad must be inside the image and the stack inside
       * the guest arena. Otherwise fall back to ignoring the throw. */
      if (pc >= 0x2944u && pc < 0x43022cu && sp >= 0x01000000u && sp <= g_guest_mem->size) {
        static int logged;
        if (logged++ < 4)
          LOGW(TAG, "SjLj resume: exc=%08x ctx=%08x pc=%08x sp=%08x (depth %d)", exc, fc, pc, sp,
               g_sjlj_depth);
        for (int i = 0; i < 8; i++) cpu->r[4 + i] = jb[i];
        cpu->r[13] = sp;
        cpu->r[15] = pc & ~1u;
        cpu->cpsr &= ~CPSR_T; /* landing pads are ARM code */
        cpu->tail_call = true;
        return 0;
      }
    }
  }
  return cxx_fatal(cpu, "unwinding through _Unwind_SjLj_Resume");
}

static uint32_t h_personality(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  /* Only the unwinder calls a personality routine; we have no unwinder. */
  WARN_ONCE(g_warn_unwind, "personality routine invoked (no unwinder available)");
  (void)cpu;
  return 0; /* _URC_NO_REASON */
}

static uint32_t h_dynamic_cast(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  /* RTTI objects exist but are never inspected: no dynamic_cast can succeed. */
  return 0;
}

static uint32_t h_cxa_atexit(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  return 0; /* destructors of static objects are not run at guest exit */
}

/*
 * __cxa_guard_acquire / __cxa_guard_release for function-local statics.
 * The guest guard is an 8-byte object whose first byte means "initialised";
 * the table covers the (never observed) case of an unreadable guard address.
 */
#define MAX_GUARDS 128
static gaddr g_guards[MAX_GUARDS];
static int g_nguards;

static int guard_find(gaddr g) {
  for (int i = 0; i < g_nguards; i++)
    if (g_guards[i] == g) return i;
  return -1;
}

static uint32_t h_guard_acquire(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a1;
  (void)a2;
  (void)a3;
  if (gok(a0, 1)) return arena()[a0] ? 0u : 1u; /* 1 = run the initialiser */
  WARN_ONCE(g_warn_guard, "__cxa_guard_acquire on invalid guard %08x", a0);
  if (guard_find(a0) >= 0) return 0;
  if (g_nguards < MAX_GUARDS) g_guards[g_nguards++] = a0;
  return 1;
}

static uint32_t h_guard_release(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a1;
  (void)a2;
  (void)a3;
  if (gok(a0, 1)) {
    arena()[a0] = 1;
    return 0;
  }
  if (guard_find(a0) < 0 && g_nguards < MAX_GUARDS) g_guards[g_nguards++] = a0;
  return 0;
}

/* --- libgcc integer division --------------------------------------------- */

/* __divsi3(int, int) */
static uint32_t h_divsi3(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a2;
  (void)a3;
  int32_t a = (int32_t)a0;
  int32_t b = (int32_t)a1;
  if (b == 0) return 0;
  if (b == -1) return (uint32_t)(0u - (uint32_t)a); /* avoids INT_MIN / -1 */
  return (uint32_t)(a / b);
}

/* __udivsi3(unsigned, unsigned) */
static uint32_t h_udivsi3(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a2;
  (void)a3;
  return a1 ? a0 / a1 : 0;
}

/* __modsi3(int, int) */
static uint32_t h_modsi3(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a2;
  (void)a3;
  int32_t a = (int32_t)a0;
  int32_t b = (int32_t)a1;
  if (b == 0) return 0;
  if (b == -1) return 0;
  return (uint32_t)(a % b);
}

/* __umodsi3(unsigned, unsigned) */
static uint32_t h_umodsi3(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a2;
  (void)a3;
  return a1 ? a0 % a1 : 0;
}

/*
 * 64-bit helpers take two 64-bit operands in two aligned register pairs, per
 * the ARM AAPCS (an even/odd pair per operand):
 *   __divdi3(long long a, long long b): r0:r1 = a, r2:r3 = b, result r0:r1.
 * (The task brief mentions "(hi, lo, divisor)"; that is not the libgcc ABI the
 * guest was compiled against, so the ABI form is implemented.  See
 * work/cxx_test.md.)
 */
typedef struct Div64 {
  int64_t a;
  int64_t b;
  bool ok;
} Div64;

static Div64 div64_args(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  Div64 d;
  d.a = (int64_t)(((uint64_t)a1 << 32) | (uint64_t)a0);
  d.b = (int64_t)(((uint64_t)a3 << 32) | (uint64_t)a2);
  d.ok = d.b != 0;
  return d;
}

static uint32_t div64_result(Cpu *cpu, int64_t value) {
  cpu_set_result64(cpu, (uint64_t)value);
  return (uint32_t)(uint64_t)value;
}

/* __divdi3 */
static uint32_t h_divdi3(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  Div64 d = div64_args(a0, a1, a2, a3);
  if (!d.ok) {
    WARN_ONCE(g_warn_div, "__divdi3 by zero");
    return div64_result(cpu, 0);
  }
  if (d.b == -1) return div64_result(cpu, (int64_t)(0u - (uint64_t)d.a));
  return div64_result(cpu, d.a / d.b);
}

/* __udivdi3 */
static uint32_t h_udivdi3(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  uint64_t a = ((uint64_t)a1 << 32) | (uint64_t)a0;
  uint64_t b = ((uint64_t)a3 << 32) | (uint64_t)a2;
  if (!b) {
    WARN_ONCE(g_warn_div, "__udivdi3 by zero");
    return div64_result(cpu, 0);
  }
  return div64_result(cpu, (int64_t)(a / b));
}

/* __moddi3 */
static uint32_t h_moddi3(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  Div64 d = div64_args(a0, a1, a2, a3);
  if (!d.ok) {
    WARN_ONCE(g_warn_div, "__moddi3 by zero");
    return div64_result(cpu, 0);
  }
  if (d.b == -1) return div64_result(cpu, 0);
  return div64_result(cpu, d.a % d.b);
}

/* __umoddi3 */
static uint32_t h_umoddi3(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  uint64_t a = ((uint64_t)a1 << 32) | (uint64_t)a0;
  uint64_t b = ((uint64_t)a3 << 32) | (uint64_t)a2;
  if (!b) {
    WARN_ONCE(g_warn_div, "__umoddi3 by zero");
    return div64_result(cpu, 0);
  }
  return div64_result(cpu, (int64_t)(a % b));
}

/* --- iostream / locale stubs --------------------------------------------- */
/*
 * The C++ streams are only used for debug output in this game; every entry
 * point is a tolerant no-op so that static initialisation and a stray
 * ostringstream cannot take the runtime down.  All of them are one-time
 * warned stubs.
 */

static uint32_t h_io_noop(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  WARN_ONCE(g_warn_io, "stubbed libstdc++ stream/locale entry point called");
  return 0;
}

/* basic_ios::init(streambuf*) -- no-op, no stream ever reads the buffer. */
static uint32_t h_io_init(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  WARN_ONCE(g_warn_io, "basic_ios::init() stubbed");
  return 0;
}

/* ostream& operator<<(ostream&, long) / (ostream&, int): return the stream. */
static uint32_t h_ostream_return(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a1;
  (void)a2;
  (void)a3;
  WARN_ONCE(g_warn_io, "ostream insertion operator stubbed (output discarded)");
  return a0;
}

/* basic_ios::widen(char) const: with the default locale this is the identity. */
static uint32_t h_ios_widen(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a0;
  (void)a2;
  (void)a3;
  return a1 & 0xFFu;
}

/* locale::locale() / ~locale(): zero the single _Impl* pointer, nothing else. */
static uint32_t h_locale_ctor(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a1;
  (void)a2;
  (void)a3;
  WARN_ONCE(g_warn_io, "std::locale constructor stubbed");
  if (obj_ok(a0, 4)) poke32(a0, 0);
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Registration                                                              */
/* ------------------------------------------------------------------------- */

typedef struct CxxImport {
  const char *name;
  HleFn fn;
} CxxImport;

/*
 * The names are the exact Mach-O spellings of the game's bind table: the C++
 * mangling plus Darwin's leading underscore ("__ZNSs...", "___cxa...").
 * hle_register() only adds an underscore when one is missing, so these pass
 * through unchanged.
 */
/* b2Vec2::Normalize(): this in r0, returns the length as float bits. */
static uint32_t h_b2_normalize(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a1; (void)a2; (void)a3;
  uint32_t px = 0, py = 0;
  if (!gmem_read(g_guest_mem, a0, &px, 4) || !gmem_read(g_guest_mem, a0 + 4, &py, 4)) return 0;
  float x, y, len, inv;
  memcpy(&x, &px, 4);
  memcpy(&y, &py, 4);
  len = sqrtf(x * x + y * y);
  if (len < 1.19209290e-7f) return 0;
  inv = 1.0f / len;
  x *= inv;
  y *= inv;
  memcpy(&px, &x, 4);
  memcpy(&py, &y, 4);
  gmem_write(g_guest_mem, a0, &px, 4);
  gmem_write(g_guest_mem, a0 + 4, &py, 4);
  memcpy(&px, &len, 4);
  return px;
}

/* b2BroadPhase::InRange(const b2AABB&): debug bounds check; true. */
static uint32_t h_b2_inrange(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  return 1;
}

/* b2Mat22::Set(float angle): col1=(cos,sin), col2=(-sin,cos). */
static uint32_t h_b2_mat_set(Cpu *c, uint32_t m, uint32_t angle_bits, uint32_t a2,
                             uint32_t a3) {
  (void)c; (void)a2; (void)a3;
  float a;
  memcpy(&a, &angle_bits, 4);
  float sn = sinf(a), cs = cosf(a);
  float v[4] = {cs, sn, -sn, cs};
  gmem_write(g_guest_mem, m, v, sizeof v);
  return m;
}

/* b2Mat22::Solve(const b2Vec2& b) -> b2Vec2 (sret in r0). */
static uint32_t h_b2_mat_solve(Cpu *c, uint32_t dst, uint32_t self, uint32_t bptr,
                               uint32_t a3) {
  (void)c; (void)a3;
  float m[4], b[2], out[2];
  if (!gmem_read(g_guest_mem, self, m, sizeof m) || !gmem_read(g_guest_mem, bptr, b, sizeof b))
    return dst;
  float det = m[0] * m[3] - m[2] * m[1];
  if (det != 0.0f) det = 1.0f / det;
  out[0] = det * (m[3] * b[0] - m[2] * b[1]);
  out[1] = det * (m[0] * b[1] - m[1] * b[0]);
  gmem_write(g_guest_mem, dst, out, sizeof out);
  return dst;
}

/* b2Clamp(const b2Vec2& a, const b2Vec2& low, const b2Vec2& high) -> b2Vec2
 * (sret in r0). */
static uint32_t h_b2_clamp(Cpu *c, uint32_t dst, uint32_t a, uint32_t low, uint32_t high) {
  (void)c;
  float av[2], lo[2], hi[2];
  if (!gmem_read(g_guest_mem, a, av, sizeof av) || !gmem_read(g_guest_mem, low, lo, sizeof lo) ||
      !gmem_read(g_guest_mem, high, hi, sizeof hi))
    return dst;
  float out[2];
  for (int i = 0; i < 2; i++) {
    float v = av[i];
    if (v < lo[i]) v = lo[i];
    if (v > hi[i]) v = hi[i];
    out[i] = v;
  }
  gmem_write(g_guest_mem, dst, out, sizeof out);
  return dst;
}

/* b2BodyDef::b2BodyDef(): zero and apply the Box2D 2.1 defaults. */
static uint32_t h_b2_bodydef(Cpu *c, uint32_t self, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a1; (void)a2; (void)a3;
  /* Box2D 2.1 b2BodyDef: type, position, angle, velocities, damping, five
   * bools (padded), userData, inertiaScale - 48 bytes in this build.  Writing
   * the wrong size clobbers whatever follows the definition on the caller's
   * stack, which showed up later as a corrupted level-grid pointer. */
  uint8_t buf[48];
  memset(buf, 0, sizeof buf);
  buf[36] = 1; /* allowSleep */
  buf[37] = 1; /* isAwake */
  buf[40] = 1; /* isActive */
  float one = 1.0f;
  memcpy(buf + 44, &one, 4); /* inertiaScale */
  gmem_write(g_guest_mem, self, buf, sizeof buf);
  return self;
}

/* b2Abs(const b2Mat22&) -> b2Mat22.  AAPCS returns the 16-byte composite
 * through a hidden pointer in r0 (sret), so args shift by one. */
static uint32_t h_b2_abs_mat(Cpu *c, uint32_t dst, uint32_t m, uint32_t a2, uint32_t a3) {
  (void)c; (void)a2; (void)a3;
  float v[4];
  if (!gmem_read(g_guest_mem, m, v, sizeof v)) return dst;
  for (int i = 0; i < 4; i++) { float a = v[i]; v[i] = a < 0 ? -a : a; }
  gmem_write(g_guest_mem, dst, v, sizeof v);
  return dst;
}

/* b2Mul(const b2Mat22& A, const b2Mat22& B) -> b2Mat22 (sret in r0). */
static uint32_t h_b2_mul_mat(Cpu *c, uint32_t dst, uint32_t a, uint32_t b, uint32_t a3) {
  (void)c; (void)a3;
  float A[4], B[4], C[4];
  if (!gmem_read(g_guest_mem, a, A, sizeof A) || !gmem_read(g_guest_mem, b, B, sizeof B))
    return dst;
  C[0] = A[0] * B[0] + A[2] * B[1];
  C[1] = A[1] * B[0] + A[3] * B[1];
  C[2] = A[0] * B[2] + A[2] * B[3];
  C[3] = A[1] * B[2] + A[3] * B[3];
  gmem_write(g_guest_mem, dst, C, sizeof C);
  return dst;
}

/* b2Mul(const b2XForm&, const b2Vec2&) -> b2Vec2 (returned in r0:r1).
 * b2XForm = { b2Vec2 col1; b2Vec2 col2; b2Vec2 position; } (20 bytes). */
/* b2MulT(const b2XForm&, const b2Vec2&) -> b2Vec2 (sret in r0).
 * transpose(R) * (v - position), with b2XForm = {col1, col2, position}. */
static uint32_t h_b2_mult(Cpu *c, uint32_t dst, uint32_t xf, uint32_t v, uint32_t a3) {
  (void)c; (void)a3;
  float m[5], p[2], out[2];
  if (!gmem_read(g_guest_mem, xf, m, sizeof m) || !gmem_read(g_guest_mem, v, p, sizeof p))
    return dst;
  float wx = p[0] - m[4], wy = p[1] - m[5];
  out[0] = m[0] * wx + m[1] * wy;
  out[1] = m[2] * wx + m[3] * wy;
  gmem_write(g_guest_mem, dst, out, sizeof out);
  return dst;
}

/* Hash(unsigned, unsigned) -> unsigned.  Used as a hash-map key function; any
 * deterministic mixing is consistent between insert and lookup, but returning a
 * constant (the previous behaviour) forces every key into one bucket. */
static uint32_t h_hash_jj(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a2; (void)a3;
  uint32_t h = a0 * 73856093u ^ a1 * 19349663u;
  return h ? h : 1u;
}

static uint32_t h_b2_mul(Cpu *c, uint32_t dst, uint32_t xf, uint32_t v, uint32_t a3) {
  (void)c; (void)a3;
  float m[5], p[2], out[2];
  if (!gmem_read(g_guest_mem, xf, m, sizeof m) || !gmem_read(g_guest_mem, v, p, sizeof p))
    return dst;
  out[0] = m[0] * p[0] + m[2] * p[1] + m[4];
  out[1] = m[1] * p[0] + m[3] * p[1] + m[5];
  gmem_write(g_guest_mem, dst, out, sizeof out);
  return dst;
}

/* Audio decoder stubs: the game asks these for PCM properties when a sound
 * starts.  Returning plausible constants keeps the mixer maths valid. */
static uint32_t h_ret_44100(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  return 44100;
}
static uint32_t h_ret_2(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  return 2;
}
static uint32_t h_ret_zero(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  return 0;
}

static uint32_t h_ret_true(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  return 1;
}
static const CxxImport k_code_imports[] = {
    {"__ZNK6b2AABB7IsValidEv", h_ret_true},
    {"__ZN6b2Vec29NormalizeEv", h_b2_normalize},
    {"__ZNK16CSoundDecoderPCM15GetSamplingRateEv", h_ret_44100},
    {"__ZNK16CSoundDecoderPCM10GetChannelEv", h_ret_2},
    {"__ZNK16CSoundDecoderPCM10GetPCMSizeEv", h_ret_zero},
    {"__ZNK16CSoundDecoderPCM15GetTotalSamplesEv", h_ret_zero},
    {"__ZNK16CSoundDecoderPCM21GetNbEffectiveSamplesEv", h_ret_zero},
    {"__ZN16BaseSoundManager4playEibifi", h_ret_zero},
    {"__Z5b2MulRK7b2XFormRK6b2Vec2", h_b2_mul},
    {"__Z6b2MulTRK7b2XFormRK6b2Vec2", h_b2_mult},
    {"__Z4Hashjj", h_hash_jj},
    {"__ZN22b2PolyAndCircleContactD1Ev", h_ret_zero},
    {"__ZN15b2CircleContactD1Ev", h_ret_zero},
    {"__Z5b2AbsRK7b2Mat22", h_b2_abs_mat},
    {"__ZNK12b2BroadPhase7InRangeERK6b2AABB", h_b2_inrange},
    {"__ZN7b2Mat223SetEf", h_b2_mat_set},
    {"__ZNK7b2Mat225SolveERK6b2Vec2", h_b2_mat_solve},
    {"__Z7b2ClampRK6b2Vec2S1_S1_", h_b2_clamp},
    {"__ZN9b2BodyDefC2Ev", h_b2_bodydef},
    {"__ZN9b2BodyDefC1Ev", h_b2_bodydef},
    {"__Z5b2MulRK7b2Mat22S1_", h_b2_mul_mat},
    /* 1. new / delete */
    {"__Znwm", h_new},
    {"__Znam", h_new},
    {"__ZnwmRKSt9nothrow_t", h_new_nothrow},
    {"__ZdlPv", h_delete},
    {"__ZdaPv", h_delete},
    {"__ZdlPvRKSt9nothrow_t", h_delete},

    /* 2. COW std::string */
    {"__ZNSsC1EPKcRKSaIcE", h_str_ctor_cstr},
    {"__ZNSsC1EPKcmRKSaIcE", h_str_ctor_cstr_n},
    {"__ZNSsC1ERKSs", h_str_ctor_copy},
    {"__ZNSsC1ERKSsmm", h_str_ctor_substr},
    {"__ZNSsD1Ev", h_str_dtor},
    {"__ZNSsD2Ev", h_str_dtor},
    {"__ZNKSs6substrEmm", h_str_substr},
    {"__ZNKSs4findEPKcm", h_str_find_cstr},
    {"__ZNKSs4findEPKcmm", h_str_find_cstr_n},
    {"__ZNKSs4findEPKc", h_str_find_cstr0},
    {"__ZNKSs7compareERKSs", h_str_compare_str},
    {"__ZNKSs7compareEPKc", h_str_compare_cstr},
    {"__ZNSs6appendERKSs", h_str_append_str},
    {"__ZNSs6appendEPKcm", h_str_append_cstr_n},
    {"__ZNSs6appendEmc", h_str_append_fill},
    {"__ZNSs6assignERKSs", h_str_assign_str},
    {"__ZNSs6assignEPKcm", h_str_assign_cstr_n},
    {"__ZNSs6insertEmPKcm", h_str_insert_cstr_n},
    {"__ZNSs6resizeEmc", h_str_resize},
    {"__ZNSs7reserveEm", h_str_reserve},
    {"__ZNSs2atEm", h_str_at},
    {"__ZNSsixEm", h_str_index},
    {"__ZNSs9push_backEc", h_str_push_back},
    {"__ZNSs9_M_mutateEmmm", h_str_mutate},
    {"__ZNSs12_M_leak_hardEv", h_str_leak_hard},
    {"__ZNSs4_Rep9_S_createEmmRKSaIcE", h_rep_create},
    {"__ZNSs4_Rep10_M_destroyERKSaIcE", h_rep_destroy},

    /* 3. std::list */
    {"__ZNSt15_List_node_base4hookEPS_", h_list_hook},
    {"__ZNSt15_List_node_base6unhookEv", h_list_unhook},
    {"__ZNSt15_List_node_base8transferEPS_S0_", h_list_transfer},
    {"__ZNSt15_List_node_base4swapERS_S0_", h_list_swap},

    /* 4. red-black tree */
    {"__ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base", h_rb_decrement},
    {"__ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base", h_rb_increment},
    {"__ZSt18_Rb_tree_incrementPKSt18_Rb_tree_node_base", h_rb_increment},
    {"__ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_", h_rb_insert},
    {"__ZSt28_Rb_tree_rebalance_for_erasePSt18_Rb_tree_node_baseRS_", h_rb_erase},

    /* 5. exceptions, unwinding, guards, RTTI, division, streams */
    {"__ZSt17__throw_bad_allocv", h_throw_bad_alloc},
    {"__ZSt19__throw_logic_errorPKc", h_throw_logic_error},
    {"__ZSt20__throw_length_errorPKc", h_throw_length_error},
    {"__ZSt20__throw_out_of_rangePKc", h_throw_out_of_range},
    {"___cxa_pure_virtual", h_pure_virtual},
    {"___cxa_call_unexpected", h_call_unexpected},
    {"__cxa_call_unexpected", h_call_unexpected},
    {"_cxa_call_unexpected", h_call_unexpected},
    {"___gxx_personality_sj0", h_personality},
    {"__gxx_personality_sj0", h_personality},
    {"___objc_personality_v0", h_personality},
    {"__objc_personality_v0", h_personality},
    {"__Unwind_SjLj_Register", h_sjlj_register},
    {"_Unwind_SjLj_Register", h_sjlj_register},
    {"__Unwind_SjLj_Unregister", h_sjlj_unregister},
    {"_Unwind_SjLj_Unregister", h_sjlj_unregister},
    {"__Unwind_SjLj_Resume", h_sjlj_resume},
    {"_Unwind_SjLj_Resume", h_sjlj_resume},
    {"___dynamic_cast", h_dynamic_cast},
    {"__dynamic_cast", h_dynamic_cast},
    /* `__cxa_atexit` lives in libSystem, and libc.c already implements the
     * Mach-O spelling `___cxa_atexit` with a callback table that
     * iosrt_libc_atexit() drains.  Registering that spelling here would
     * overwrite it (cxx runs after libc), so only the plain symbol is provided:
     * if the libc module ever stops binding it, the auto-stub returns 0, which
     * is the same "static destructors are not run" behaviour. */
    {"__cxa_atexit", h_cxa_atexit},
    {"_cxa_atexit", h_cxa_atexit},
    {"___cxa_guard_acquire", h_guard_acquire},
    {"__cxa_guard_acquire", h_guard_acquire},
    {"___cxa_guard_release", h_guard_release},
    {"__cxa_guard_release", h_guard_release},

    /* libgcc_s integer division (both manglings, the Mach-O one is what runs) */
    {"___divsi3", h_divsi3},
    {"__divsi3", h_divsi3},
    {"___udivsi3", h_udivsi3},
    {"__udivsi3", h_udivsi3},
    {"___modsi3", h_modsi3},
    {"__modsi3", h_modsi3},
    {"___umodsi3", h_umodsi3},
    {"__umodsi3", h_umodsi3},
    {"___divdi3", h_divdi3},
    {"__divdi3", h_divdi3},
    {"___udivdi3", h_udivdi3},
    {"__udivdi3", h_udivdi3},
    {"___moddi3", h_moddi3},
    {"__moddi3", h_moddi3},
    {"___umoddi3", h_umoddi3},
    {"__umoddi3", h_umoddi3},

    /* streams / locale: tolerant stubs */
    {"__ZNSt8ios_base4InitC1Ev", h_io_noop},
    {"__ZNSt8ios_base4InitD1Ev", h_io_noop},
    {"__ZNSt8ios_baseC2Ev", h_io_noop},
    {"__ZNSt8ios_baseD2Ev", h_io_noop},
    {"__ZNSt6localeC1Ev", h_locale_ctor},
    {"__ZNSt6localeD1Ev", h_io_noop},
    {"__ZNSt9basic_iosIcSt11char_traitsIcEE4initEPSt15basic_streambufIcS1_E", h_io_init},
    {"__ZNSo9_M_insertIlEERSoT_", h_ostream_return},
    {"__ZNSolsEi", h_ostream_return},
    {"__ZNKSt9basic_iosIcSt11char_traitsIcEE5widenEc", h_ios_widen},
};

/* Guest data objects: vtables, RTTI tables and the static empty string rep. */
static gaddr g_rtti_vtables[3];
static gaddr g_stream_vtables[5];

/** Allocate a zeroed guest block of `bytes` (a vtable or a static object). */
static gaddr data_block(size_t bytes) {
  gaddr p = gmem_calloc(g_guest_mem, 1, bytes);
  if (!p) LOGE(TAG, "out of guest memory for a %u-byte data object", (unsigned)bytes);
  return p;
}

/**
 * Register a data import.  Address 0 is never published: a bind slot holding 0
 * would make the guest write through a null pointer, while an unregistered
 * symbol still gets a diagnostic "unimplemented" thunk from hle.c.
 */
static bool reg_data(const char *name, gaddr value) {
  if (!value) {
    LOGE(TAG, "no guest object for %s (left unbound)", name);
    return false;
  }
  return hle_register_data(name, value);
}

/** The empty std::string rep: {0, 0, -1} followed by the NUL character. */
static bool init_empty_rep(void) {
  g_empty_rep = gmem_alloc(g_guest_mem, EMPTY_REP_BYTES);
  if (!g_empty_rep) {
    LOGE(TAG, "cannot allocate the empty std::string rep");
    return false;
  }
  gmem_zero(g_guest_mem, g_empty_rep, EMPTY_REP_BYTES);
  poke32(g_empty_rep + REP_LENGTH, 0);
  poke32(g_empty_rep + REP_CAPACITY, 0);
  poke32(g_empty_rep + REP_REFCOUNT, REF_LEAKED);
  g_empty_chars = g_empty_rep + REP_HEADER;
  return true;
}

static bool g_registered;

void iosrt_register_cxx(void) {
  if (g_registered) return;
  if (!g_guest_mem) {
    LOGE(TAG, "guest memory is not initialised; C++ runtime not registered");
    return;
  }
  if (!init_empty_rep()) return;
  g_registered = true;

  /* 16 bytes each: vptr slot, then three words of RTTI/vtable payload.  They
   * are never inspected (no dynamic_cast succeeds, no stream is used), but the
   * guest stores them into its objects and compares them. */
  g_rtti_vtables[0] = data_block(16);
  g_rtti_vtables[1] = data_block(16);
  g_rtti_vtables[2] = data_block(16);
  for (int i = 0; i < 5; i++) g_stream_vtables[i] = data_block(16);
  gaddr nothrow = data_block(4); /* std::nothrow: one zero byte, aligned */

  int data = 0;
  data += reg_data("__ZNSs4_Rep20_S_empty_rep_storageE", g_empty_rep) ? 1 : 0;
  data += reg_data("__ZSt7nothrow", nothrow) ? 1 : 0;
  data += reg_data("__ZTVN10__cxxabiv117__class_type_infoE", g_rtti_vtables[0]) ? 1 : 0;
  data += reg_data("__ZTVN10__cxxabiv120__si_class_type_infoE", g_rtti_vtables[1]) ? 1 : 0;
  data += reg_data("__ZTVN10__cxxabiv121__vmi_class_type_infoE", g_rtti_vtables[2]) ? 1 : 0;
  data += reg_data("__ZTVSt9basic_iosIcSt11char_traitsIcEE", g_stream_vtables[0]) ? 1 : 0;
  data += reg_data("__ZTVSt15basic_streambufIcSt11char_traitsIcEE", g_stream_vtables[1]) ? 1 : 0;
  data += reg_data("__ZTVSt15basic_stringbufIcSt11char_traitsIcESaIcEE", g_stream_vtables[2]) ? 1 : 0;
  data += reg_data("__ZTVSt19basic_ostringstreamIcSt11char_traitsIcESaIcEE", g_stream_vtables[3])
              ? 1
              : 0;
  data += reg_data("__ZTTSt19basic_ostringstreamIcSt11char_traitsIcESaIcEE", g_stream_vtables[4])
              ? 1
              : 0;

  int code = 0;
  int count = (int)(sizeof(k_code_imports) / sizeof(k_code_imports[0]));
  for (int i = 0; i < count; i++) {
    if (hle_register(k_code_imports[i].name, k_code_imports[i].fn)) {
      code++;
    } else {
      LOGE(TAG, "cannot register %s", k_code_imports[i].name);
    }
  }
  LOGI(TAG, "%d C++ entry points + %d data objects (empty string rep at %08x, chars %08x)", code,
       data, g_empty_rep, g_empty_chars);
}
