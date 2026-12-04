/**
 * @file libc.c
 * @brief Darwin libSystem HLE: memory, strings, stdio, time, math and misc.
 *
 * The guest is a 32-bit iOS (ARMv7) binary running inside the interpreter, so
 * every libSystem import has to be reimplemented here. The rules that shape
 * this file:
 *
 *  - Guest pointers are 32-bit offsets into the arena managed by mem.c. Nothing
 *    is dereferenced before `gmem_valid()` accepts it: a corrupt pointer must
 *    never take the host down.
 *  - Anything the guest can see lives in the guest heap (`gmem_*`). Host
 *    pointers (FILE*, DIR*) are never exposed; the guest gets a small opaque
 *    handle holding an index into a host-side table instead.
 *  - Every path goes through `plat_path()` so the .app bundle and the writable
 *    Documents directory map onto the host filesystem.
 *  - The ABI is the Darwin ARM (AAPCS, softfp) one: `float`/`double` arrive as
 *    raw bits in registers, 64-bit values need an even register pair and are
 *    8-byte aligned on the stack, and a `va_list` is a single 32-bit word
 *    pointing at the next argument (see the notes in work/libc_test.md).
 *
 * The formatter is hand-written: `%s`/`%@` receive guest addresses, so the host
 * `printf` cannot be used for them. Numeric conversions are delegated to
 * `snprintf()` with a *host* format string built from the parsed spec, which
 * keeps rounding/formatting identical to the C library.
 */
#include "iosrt/hle.h"
#include "iosrt/cpu.h"
#include "iosrt/log.h"
#include "iosrt/mem.h"
#include "iosrt/objc.h"
#include "iosrt/platform.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define TAG "libc"

extern GuestMem *g_guest_mem;
extern Cpu *g_cpu;

/* ------------------------------------------------------------------------- */
/* Tunables                                                                   */
/* ------------------------------------------------------------------------- */

#define LC_MAX_FILES 64         /**< Simultaneous guest FILE handles. */
#define LC_MAX_DIRS 16          /**< Simultaneous guest DIR handles. */
#define LC_MAX_ATEXIT 64        /**< __cxa_atexit registrations. */
#define LC_HOST_PATH 1024       /**< plat_path() requires a 1024-byte buffer. */
#define LC_MAX_STR 4096         /**< Longest guest string we copy (bytes). */
#define LC_MAX_OUT (4u << 20)   /**< Hard cap for one formatted result. */
#define LC_NUM_TMP 1024         /**< Scratch for one numeric conversion. */
#define LC_MAX_FIELD 800        /**< Clamp for width/precision from the guest. */
#define LC_DIRENT_SIZE 1048     /**< Darwin 32-bit struct dirent (d_name@21). */

/* Darwin errno values (the guest's libSystem numbers, not the host's). */
#define LC_EPERM 1
#define LC_ENOENT 2
#define LC_EIO 5
#define LC_EBADF 9
#define LC_ENOMEM 12
#define LC_EACCES 13
#define LC_EEXIST 17
#define LC_ENOTDIR 20
#define LC_EISDIR 21
#define LC_EINVAL 22
#define LC_ENOSPC 28
#define LC_EPIPE 32
#define LC_ENOSYS 78

/* ------------------------------------------------------------------------- */
/* Guest memory helpers                                                       */
/* ------------------------------------------------------------------------- */

/** Bounds-checked guest address -> host pointer (NULL when not accessible). */
static void *q_ptr(gaddr addr, size_t len) {
  GuestMem *m = g_guest_mem;
  if (!m || !addr || !len) return NULL;
  if (!gmem_valid(m, addr, len)) return NULL;
  return g2h(m, addr);
}

static bool q_read(gaddr addr, void *dst, size_t len) {
  void *p = q_ptr(addr, len);
  if (!p) return false;
  memcpy(dst, p, len);
  return true;
}

static bool q_write(gaddr addr, const void *src, size_t len) {
  void *p = q_ptr(addr, len);
  if (!p) return false;
  memcpy(p, src, len);
  return true;
}

static uint32_t q_rd32(gaddr addr) {
  uint32_t v = 0;
  q_read(addr, &v, 4);
  return v;
}

static bool q_get32(gaddr addr, uint32_t *out) {
  if (!out) return false;
  return q_read(addr, out, 4);
}

static void q_wr32(gaddr addr, uint32_t value) { q_write(addr, &value, 4); }

static void q_wr16(gaddr addr, uint16_t value) { q_write(addr, &value, 2); }

static uint8_t q_rd8(gaddr addr) {
  uint8_t v = 0;
  q_read(addr, &v, 1);
  return v;
}

static void q_wr8(gaddr addr, uint8_t value) { q_write(addr, &value, 1); }

/**
 * Copy a guest C string into `out` (always NUL terminated). Returns false when
 * the pointer or the first byte is not accessible. The scan is bounded by the
 * arena, so an unterminated string cannot walk off the end.
 */
static bool q_cstr(gaddr addr, char *out, size_t out_size) {
  GuestMem *m = g_guest_mem;
  size_t i = 0;
  if (!out || out_size == 0) return false;
  out[0] = '\0';
  if (!m || !addr || addr >= m->size) return false;
  for (; i + 1 < out_size; i++) {
    if (addr + i >= m->size) break;
    char c = (char)m->arena[addr + i];
    out[i] = c;
    if (!c) return true;
  }
  out[i] = '\0';
  return true;
}

/** strlen() of a guest string, clamped to the arena and to `maxlen`. */
static size_t q_strnlen(gaddr addr, size_t maxlen) {
  GuestMem *m = g_guest_mem;
  size_t n = 0;
  if (!m || !addr || addr >= m->size) return 0;
  while (n < maxlen && addr + n < m->size && m->arena[addr + n]) n++;
  return n;
}

/** True when [addr, addr+len) is inside the guest heap (not just the arena). */
static bool in_guest_heap(gaddr addr) {
  GuestMem *m = g_guest_mem;
  if (!m || !addr) return false;
  return addr >= m->heap_base && addr < m->heap_base + m->heap_size;
}

/* ------------------------------------------------------------------------- */
/* errno cell (__error)                                                       */
/* ------------------------------------------------------------------------- */

static gaddr g_errno_cell;

static gaddr lc_errno_cell(void) {
  if (!g_errno_cell && g_guest_mem) {
    g_errno_cell = gmem_alloc(g_guest_mem, 4);
    if (g_errno_cell) q_wr32(g_errno_cell, 0);
  }
  return g_errno_cell;
}

static void lc_errno_set(int value) {
  gaddr cell = lc_errno_cell();
  if (cell) q_wr32(cell, (uint32_t)value);
}

static uint32_t lc_error(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  return lc_errno_cell();
}

/* ------------------------------------------------------------------------- */
/* Growable output buffer (shared by every formatted-output entry point)      */
/* ------------------------------------------------------------------------- */

typedef struct LcBuf {
  char *p;
  size_t len;
  size_t cap;
  bool oom;
} LcBuf;

static void lc_buf_reserve(LcBuf *b, size_t extra) {
  size_t need;
  char *np;
  if (b->oom) return;
  need = b->len + extra + 1;
  if (need <= b->cap) return;
  {
    size_t ncap = b->cap ? b->cap : 256;
    while (ncap < need) {
      if (ncap >= LC_MAX_OUT) {
        b->oom = true;
        return;
      }
      ncap *= 2;
    }
    if (ncap > LC_MAX_OUT) ncap = LC_MAX_OUT;
    if (ncap < need) {
      b->oom = true;
      return;
    }
    np = (char *)realloc(b->p, ncap);
    if (!np) {
      b->oom = true;
      return;
    }
    b->p = np;
    b->cap = ncap;
  }
}

static void lc_buf_add(LcBuf *b, const char *s, size_t n) {
  if (!n) return;
  lc_buf_reserve(b, n);
  if (b->oom) return;
  memcpy(b->p + b->len, s, n);
  b->len += n;
  b->p[b->len] = '\0';
}

static void lc_buf_str(LcBuf *b, const char *s) {
  if (s) lc_buf_add(b, s, strlen(s));
}

static void lc_buf_ch(LcBuf *b, char c) { lc_buf_add(b, &c, 1); }

static void lc_buf_pad(LcBuf *b, char c, int count) {
  while (count-- > 0) lc_buf_ch(b, c);
}

static void lc_buf_free(LcBuf *b) {
  free(b->p);
  b->p = NULL;
  b->len = 0;
  b->cap = 0;
  b->oom = false;
}

/* ------------------------------------------------------------------------- */
/* Variadic argument cursor                                                   */
/* ------------------------------------------------------------------------- */

/*
 * AAPCS (Darwin ARM) rules implemented here:
 *   - the first `first` words of a0..a3 are fixed parameters, the remaining
 *     register words carry variadic arguments;
 *   - once the registers are exhausted, arguments come from [sp], [sp+4], ...;
 *   - a 64-bit argument needs an even register pair; if only one register is
 *     left it is skipped and the value goes to the stack;
 *   - on the stack a 64-bit argument is 8-byte aligned (sp is 8-byte aligned,
 *     so an even stack word index is enough).
 *
 * For a guest `va_list` the single 32-bit word at `va_slot` is the cursor:
 * Darwin's ARM va_list is just a char* into the caller's argument block, and
 * va_arg() advances it (aligning to 8 bytes for a 64-bit value).
 */
typedef struct LcArgs {
  Cpu *cpu;
  uint32_t regs[4];
  int next;       /**< Next register word (0..3). */
  uint32_t sp;    /**< Guest stack pointer at the call site. */
  int sp_next;    /**< Next stack word (0-based from sp). */
  bool va;        /**< Reading through a guest va_list. */
  gaddr va_slot;  /**< Guest address of the va_list word. */
  bool bad;       /**< A fetch failed (invalid memory or overrun). */
} LcArgs;

static void lc_args_regs(LcArgs *a, Cpu *cpu, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3,
                         int first) {
  memset(a, 0, sizeof(*a));
  a->cpu = cpu;
  a->regs[0] = r0;
  a->regs[1] = r1;
  a->regs[2] = r2;
  a->regs[3] = r3;
  a->next = first;
  a->sp = cpu ? cpu->r[13] : 0;
}

static void lc_args_va(LcArgs *a, Cpu *cpu, gaddr va_slot) {
  memset(a, 0, sizeof(*a));
  a->cpu = cpu;
  a->va = true;
  a->va_slot = va_slot;
  a->next = 4;
}

static bool lc_args_word(LcArgs *a, uint32_t *out) {
  if (a->bad) return false;
  if (a->va) {
    uint32_t p = 0;
    if (!q_get32(a->va_slot, &p) || !p || !q_read(p, out, 4)) {
      a->bad = true;
      return false;
    }
    q_wr32(a->va_slot, p + 4);
    return true;
  }
  if (a->next < 4) {
    *out = a->regs[a->next++];
    return true;
  }
  if (!q_read(a->sp + (gaddr)(a->sp_next * 4), out, 4)) {
    a->bad = true;
    return false;
  }
  a->sp_next++;
  return true;
}

static bool lc_args_dword(LcArgs *a, uint64_t *out) {
  uint32_t lo = 0, hi = 0;
  if (a->bad) return false;
  if (a->va) {
    uint32_t p = 0;
    if (!q_get32(a->va_slot, &p) || !p) {
      a->bad = true;
      return false;
    }
    p = (p + 7u) & ~7u;
    if (!q_read(p, &lo, 4) || !q_read(p + 4, &hi, 4)) {
      a->bad = true;
      return false;
    }
    q_wr32(a->va_slot, p + 8);
    *out = (uint64_t)lo | ((uint64_t)hi << 32);
    return true;
  }
  if (a->next < 4) {
    if (a->next & 1) a->next++; /* even register pair */
    if (a->next + 1 < 4) {
      *out = (uint64_t)a->regs[a->next] | ((uint64_t)a->regs[a->next + 1] << 32);
      a->next += 2;
      return true;
    }
    a->next = 4; /* no pair left: spill to the stack */
  }
  if (a->sp_next & 1) a->sp_next++;
  if (!q_read(a->sp + (gaddr)(a->sp_next * 4), &lo, 4) ||
      !q_read(a->sp + (gaddr)(a->sp_next * 4) + 4, &hi, 4)) {
    a->bad = true;
    return false;
  }
  a->sp_next += 2;
  *out = (uint64_t)lo | ((uint64_t)hi << 32);
  return true;
}

static uint32_t lc_args_u32(LcArgs *a) {
  uint32_t v = 0;
  lc_args_word(a, &v);
  return v;
}

/* ------------------------------------------------------------------------- */
/* Objective-C objects in %@                                                  */
/* ------------------------------------------------------------------------- */

static gaddr g_sel_description;
static gaddr g_sel_utf8;

static gaddr lc_selector(const char *name, gaddr *cache) {
  if (!*cache && g_guest_mem) *cache = objc_selector(name);
  return *cache;
}

/**
 * Send a 0-argument message. objc_msgSend() *tail calls* guest IMPs (it only
 * sets PC and returns), which is useless from inside a formatting routine, so
 * a tail call is detected, rolled back and turned into a nested `cpu_call()`.
 */
static uint32_t lc_send(Cpu *cpu, gaddr recv, gaddr sel) {
  bool saved_tail;
  gaddr saved_pc;
  uint32_t saved_cpsr;
  uint32_t result;
  if (!cpu || !recv || !sel) return 0;
  saved_tail = cpu->tail_call;
  saved_pc = cpu->r[15];
  saved_cpsr = cpu->cpsr;
  cpu->tail_call = false;
  result = objc_msgSend(cpu, recv, sel, 0, 0);
  if (cpu->tail_call) {
    gaddr imp = cpu->r[15] | ((cpu->cpsr & CPSR_T) ? 1u : 0u);
    uint32_t args[2];
    cpu->tail_call = saved_tail;
    cpu->r[15] = saved_pc;
    cpu->cpsr = saved_cpsr;
    args[0] = recv;
    args[1] = sel;
    result = cpu_call(cpu, imp, 2, args);
  } else {
    cpu->tail_call = saved_tail;
  }
  return result;
}

/** UTF-8 text of an Objective-C object for %@ (NULL when it cannot be had). */
static const char *lc_object_utf8(Cpu *cpu, gaddr obj, char *buf, size_t n) {
  gaddr desc, cstr;
  if (!obj || !buf || n == 0) return NULL;
  if (!gmem_valid(g_guest_mem, obj, 4)) return NULL;
  desc = lc_send(cpu, obj, lc_selector("description", &g_sel_description));
  if (!desc || !gmem_valid(g_guest_mem, desc, 4)) return NULL;
  cstr = lc_send(cpu, desc, lc_selector("UTF8String", &g_sel_utf8));
  if (!cstr) return NULL;
  if (!q_cstr(cstr, buf, n)) return NULL;
  return buf;
}

/* ------------------------------------------------------------------------- */
/* Formatter                                                                  */
/* ------------------------------------------------------------------------- */

typedef enum LcLen {
  LC_LEN_NONE = 0,
  LC_LEN_HH,
  LC_LEN_H,
  LC_LEN_L,
  LC_LEN_LL,
  LC_LEN_Z,
  LC_LEN_J,
  LC_LEN_T,
  LC_LEN_CAP_L,
} LcLen;

/** Decode one UTF-32 code point into UTF-8; returns the byte count (1..4). */
static size_t lc_u32_to_u8(uint32_t cp, char *out) {
  if (cp < 0x80) {
    out[0] = (char)cp;
    return 1;
  }
  if (cp < 0x800) {
    out[0] = (char)(0xC0 | (cp >> 6));
    out[1] = (char)(0x80 | (cp & 0x3F));
    return 2;
  }
  if (cp < 0x10000) {
    out[0] = (char)(0xE0 | (cp >> 12));
    out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[2] = (char)(0x80 | (cp & 0x3F));
    return 3;
  }
  out[0] = (char)(0xF0 | (cp >> 18));
  out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
  out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
  out[3] = (char)(0x80 | (cp & 0x3F));
  return 4;
}

/** Copy a guest UTF-32 (Darwin wchar_t) string into `out` as UTF-8. */
static bool q_wcstr(gaddr addr, char *out, size_t out_size) {
  size_t o = 0;
  bool ok = false;
  if (!out || out_size == 0) return false;
  out[0] = '\0';
  if (!g_guest_mem || !addr) return false;
  for (;;) {
    uint32_t cp = 0;
    char tmp[4];
    size_t n;
    if (!q_read(addr, &cp, 4)) break;
    if (!cp) {
      ok = true;
      break;
    }
    n = lc_u32_to_u8(cp, tmp);
    if (o + n + 1 > out_size) break;
    memcpy(out + o, tmp, n);
    o += n;
    addr += 4;
  }
  out[o] = '\0';
  return ok;
}

/** Collect up to `n` arguments as `l` flag/width/precision, for snprintf(). */
static void lc_build_numfmt(char *hf, size_t hf_size, const char *flags, int width, int prec,
                            LcLen len, char conv) {
  size_t h = 0;
  hf[h++] = '%';
  for (const char *f = flags; *f && h + 1 < hf_size; f++) hf[h++] = *f;
  if (width > 0 && h + 12 < hf_size)
    h += (size_t)snprintf(hf + h, hf_size - h, "%d", width > LC_MAX_FIELD ? LC_MAX_FIELD : width);
  if (prec >= 0 && h + 12 < hf_size)
    h += (size_t)snprintf(hf + h, hf_size - h, ".%d", prec > LC_MAX_FIELD ? LC_MAX_FIELD : prec);
  if (len == LC_LEN_LL || len == LC_LEN_J) {
    hf[h++] = 'l';
    hf[h++] = 'l';
  } else if (len == LC_LEN_HH) {
    hf[h++] = 'h';
    hf[h++] = 'h';
  } else if (len == LC_LEN_H) {
    hf[h++] = 'h';
  }
  hf[h++] = conv;
  hf[h] = '\0';
}

/** Emit one string with width/precision and the '-' flag applied. */
static void lc_emit_string(LcBuf *out, const char *s, size_t len, int width, int prec, bool left) {
  size_t n = len;
  int pad;
  if (prec >= 0 && (size_t)prec < n) n = (size_t)prec;
  pad = (width > 0 && (size_t)width > n) ? width - (int)n : 0;
  if (!left) lc_buf_pad(out, ' ', pad);
  lc_buf_add(out, s, n);
  if (left) lc_buf_pad(out, ' ', pad);
}

/**
 * Format `fmt` with the arguments described by `as`.
 *
 * `wide` selects the wide-character dialect used by swprintf(): %s takes a
 * guest UTF-32 string and %c a UTF-32 code point.
 */
static void lc_format(LcArgs *as, LcBuf *out, const char *fmt, bool wide) {
  while (*fmt && !out->oom) {
    char flags[8];
    int nflags = 0, width = -1, prec = -1;
    bool left = false;
    LcLen len = LC_LEN_NONE;
    char conv;

    if (*fmt != '%') {
      lc_buf_ch(out, *fmt++);
      continue;
    }
    fmt++;
    if (*fmt == '%') {
      lc_buf_ch(out, '%');
      fmt++;
      continue;
    }

    /* Flags. */
    while (*fmt && nflags < 7) {
      char c = *fmt;
      if (c != '-' && c != '+' && c != ' ' && c != '0' && c != '#') break;
      if (c == '-') left = true;
      flags[nflags++] = c;
      fmt++;
    }
    flags[nflags] = '\0';

    /* Field width (number or '*'). */
    if (*fmt == '*') {
      int w = (int)lc_args_u32(as);
      fmt++;
      if (as->bad) return;
      if (w < 0) {
        left = true;
        w = -w;
      }
      width = w;
      if (nflags < 7 && left) flags[nflags++] = '-', flags[nflags] = '\0';
    } else if (isdigit((unsigned char)*fmt)) {
      width = 0;
      while (isdigit((unsigned char)*fmt)) {
        if (width < 100000) width = width * 10 + (*fmt - '0');
        fmt++;
      }
    }

    /* Precision. */
    if (*fmt == '.') {
      fmt++;
      if (*fmt == '*') {
        int p = (int)lc_args_u32(as);
        fmt++;
        if (as->bad) return;
        prec = p < 0 ? -1 : p;
      } else {
        prec = 0;
        while (isdigit((unsigned char)*fmt)) {
          if (prec < 100000) prec = prec * 10 + (*fmt - '0');
          fmt++;
        }
      }
    }

    /* Clamp before anything can allocate or loop on the guest's number. */
    if (width > LC_MAX_FIELD) width = LC_MAX_FIELD;
    if (prec > LC_MAX_FIELD) prec = LC_MAX_FIELD;

    /* Length modifier. */
    switch (*fmt) {
      case 'h':
        fmt++;
        if (*fmt == 'h') {
          fmt++;
          len = LC_LEN_HH;
        } else {
          len = LC_LEN_H;
        }
        break;
      case 'l':
        fmt++;
        if (*fmt == 'l') {
          fmt++;
          len = LC_LEN_LL;
        } else {
          len = LC_LEN_L;
        }
        break;
      case 'z':
        fmt++;
        len = LC_LEN_Z;
        break;
      case 'j':
        fmt++;
        len = LC_LEN_J;
        break;
      case 't':
        fmt++;
        len = LC_LEN_T;
        break;
      case 'q': /* BSD quad */
        fmt++;
        len = LC_LEN_LL;
        break;
      case 'L':
        fmt++;
        len = LC_LEN_CAP_L;
        break;
      default:
        break;
    }

    conv = *fmt;
    if (!conv) break; /* dangling '%' */
    fmt++;

    switch (conv) {
      case 'd':
      case 'i':
      case 'u':
      case 'x':
      case 'X':
      case 'o': {
        bool is64 = (len == LC_LEN_LL || len == LC_LEN_J);
        bool sgn = (conv == 'd' || conv == 'i');
        char hf[48];
        char tmp[LC_NUM_TMP];
        uint64_t bits = 0;
        if (is64) {
          if (!lc_args_dword(as, &bits)) return;
        } else {
          bits = lc_args_u32(as);
        }
        if (as->bad) return;
        tmp[0] = '\0';
        lc_build_numfmt(hf, sizeof(hf), flags, width, prec, len, conv);
        if (is64) {
          if (sgn) snprintf(tmp, sizeof(tmp), hf, (long long)(int64_t)bits);
          else snprintf(tmp, sizeof(tmp), hf, (unsigned long long)bits);
        } else {
          if (sgn) snprintf(tmp, sizeof(tmp), hf, (int)(int32_t)(uint32_t)bits);
          else snprintf(tmp, sizeof(tmp), hf, (unsigned)(uint32_t)bits);
        }
        lc_buf_str(out, tmp);
        break;
      }
      case 'c': {
        uint32_t v = lc_args_u32(as);
        int pad;
        if (as->bad) return;
        if (wide || len == LC_LEN_L) {
          char tmp[4];
          size_t n = lc_u32_to_u8(v, tmp);
          pad = (width > (int)n) ? width - (int)n : 0;
          if (!left) lc_buf_pad(out, ' ', pad);
          lc_buf_add(out, tmp, n);
          if (left) lc_buf_pad(out, ' ', pad);
        } else {
          char ch = (char)(v & 0xFF);
          pad = (width > 1) ? width - 1 : 0;
          if (!left) lc_buf_pad(out, ' ', pad);
          lc_buf_ch(out, ch);
          if (left) lc_buf_pad(out, ' ', pad);
        }
        break;
      }
      case 's':
      case 'S': {
        gaddr ptr = lc_args_u32(as);
        const char *s = NULL;
        size_t slen = 0;
        if (as->bad) return;
        if (wide || len == LC_LEN_L || conv == 'S') {
          char stackbuf[LC_MAX_STR];
          if (ptr && q_wcstr(ptr, stackbuf, sizeof(stackbuf))) {
            lc_emit_string(out, stackbuf, strlen(stackbuf), width, prec, left);
            break;
          }
        } else if (ptr) {
          /* Use the guest bytes directly: no copy, no truncation. An empty
           * string is a valid pointer with length 0 (q_ptr rejects len 0). */
          slen = q_strnlen(ptr, LC_MAX_OUT);
          if (q_ptr(ptr, slen ? slen : 1)) s = (const char *)g2h(g_guest_mem, ptr);
        }
        if (!s) {
          s = "(null)";
          slen = 6;
        }
        lc_emit_string(out, s, slen, width, prec, left);
        break;
      }
      case '@': {
        gaddr obj = lc_args_u32(as);
        char stackbuf[LC_MAX_STR];
        const char *s;
        if (as->bad) return;
        s = obj ? lc_object_utf8(as->cpu, obj, stackbuf, sizeof(stackbuf)) : NULL;
        if (!s) {
          static bool warned;
          if (!warned) {
            warned = true;
            LOGW(TAG, "%%@: cannot describe object %08x, printing (null)", (unsigned)obj);
          }
          s = "(null)";
        }
        lc_emit_string(out, s, strlen(s), width, prec, left);
        break;
      }
      case 'p': {
        uint32_t v = lc_args_u32(as);
        char tmp[40];
        if (as->bad) return;
        if (v) {
          snprintf(tmp, sizeof(tmp), "0x%x", (unsigned)v);
        } else {
          snprintf(tmp, sizeof(tmp), "0x0");
        }
        lc_emit_string(out, tmp, strlen(tmp), width, prec, left);
        break;
      }
      case 'f':
      case 'F':
      case 'e':
      case 'E':
      case 'g':
      case 'G':
      case 'a':
      case 'A': {
        char hf[48];
        char tmp[LC_NUM_TMP];
        uint64_t bits = 0;
        double d = 0.0;
        if (!lc_args_dword(as, &bits)) return; /* the raw bits ARE the double */
        memcpy(&d, &bits, sizeof(d));
        lc_build_numfmt(hf, sizeof(hf), flags, width, prec, LC_LEN_NONE, conv);
        snprintf(tmp, sizeof(tmp), hf, d);
        lc_buf_str(out, tmp);
        break;
      }
      case 'n': {
        /* Store nothing: writing a guest pointer from a hostile format string
         * is a great way to corrupt the guest, and the game never uses it. */
        (void)lc_args_u32(as);
        break;
      }
      default:
        lc_buf_ch(out, '%');
        lc_buf_ch(out, conv);
        break;
    }
  }
}

/* ------------------------------------------------------------------------- */
/* Guest FILE handles                                                         */
/* ------------------------------------------------------------------------- */

#define LC_FILE_MAGIC 0x4C434631u /* 'LCF1' */
#define LC_DIR_MAGIC 0x4C434431u  /* 'LCD1' */

enum { LC_FK_FILE = 0, LC_FK_STDOUT = 1, LC_FK_STDERR = 2 };

typedef struct LcFileSlot {
  FILE *fp;
  int kind;
  gaddr handle;
  bool used;
} LcFileSlot;

typedef struct LcDirSlot {
  DIR *dir;
  gaddr handle;
  gaddr dirent;
  char host_path[LC_HOST_PATH];
  bool used;
} LcDirSlot;

static LcFileSlot g_files[LC_MAX_FILES];
static LcDirSlot g_dirs[LC_MAX_DIRS];
static gaddr g_stdout_handle;
static gaddr g_stdout_slot;

static LcFileSlot *lc_file(gaddr handle) {
  uint32_t idx;
  if (!handle || q_rd32(handle) != LC_FILE_MAGIC) return NULL;
  idx = q_rd32(handle + 4);
  if (idx >= LC_MAX_FILES) return NULL;
  if (!g_files[idx].used || g_files[idx].handle != handle) return NULL;
  return &g_files[idx];
}

static gaddr lc_file_new(FILE *fp, int kind) {
  int i;
  gaddr handle;
  if (!g_guest_mem) return 0;
  for (i = 0; i < LC_MAX_FILES; i++)
    if (!g_files[i].used) break;
  if (i == LC_MAX_FILES) {
    static bool warned;
    if (!warned) {
      warned = true;
      LOGW(TAG, "too many open FILE handles (%d)", LC_MAX_FILES);
    }
    return 0;
  }
  handle = gmem_alloc(g_guest_mem, 8);
  if (!handle) return 0;
  g_files[i].fp = fp;
  g_files[i].kind = kind;
  g_files[i].handle = handle;
  g_files[i].used = true;
  q_wr32(handle, LC_FILE_MAGIC);
  q_wr32(handle + 4, (uint32_t)i);
  return handle;
}

static void lc_file_release(LcFileSlot *slot) {
  if (!slot) return;
  slot->fp = NULL;
  slot->kind = LC_FK_FILE;
  slot->handle = 0;
  slot->used = false;
}

/** Write through a guest FILE handle; returns the byte count or -1. */
static int32_t lc_file_write(LcFileSlot *slot, const char *data, size_t len) {
  if (!slot) return -1;
  if (slot->kind == LC_FK_STDOUT || slot->kind == LC_FK_STDERR) {
    plat_write_console(data, len);
    return (int32_t)len;
  }
  if (!slot->fp) return -1;
  return (int32_t)fwrite(data, 1, len, slot->fp);
}

static void lc_streams_init(void) {
  if (!g_guest_mem || g_stdout_slot) return;
  g_stdout_handle = lc_file_new(stdout, LC_FK_STDOUT);
  g_stdout_slot = gmem_alloc(g_guest_mem, 4);
  if (g_stdout_slot) q_wr32(g_stdout_slot, g_stdout_handle);
}

/* ------------------------------------------------------------------------- */
/* Path handling                                                              */
/* ------------------------------------------------------------------------- */

static char g_cwd[LC_HOST_PATH] = "/";

/** Concatenate up to three strings into a bounded buffer (always terminated). */
static void lc_concat(char *dst, size_t dst_size, const char *a, const char *b, const char *c) {
  const char *parts[3];
  size_t o = 0;
  parts[0] = a;
  parts[1] = b;
  parts[2] = c;
  if (!dst || !dst_size) return;
  for (int i = 0; i < 3; i++) {
    const char *p = parts[i];
    if (!p) continue;
    while (*p && o + 1 < dst_size) dst[o++] = *p++;
  }
  dst[o] = '\0';
}

/** Translate a guest path through the emulated cwd and plat_path(). */
static const char *lc_translate(gaddr gpath, char *out, size_t out_size) {
  char tmp[LC_HOST_PATH];
  if (!out || out_size == 0) return NULL;
  out[0] = '\0';
  if (!q_cstr(gpath, tmp, sizeof(tmp))) return NULL;
  if (tmp[0] != '/' && strcmp(g_cwd, "/") != 0) {
    char joined[LC_HOST_PATH * 2];
    size_t l = strlen(g_cwd);
    lc_concat(joined, sizeof(joined), g_cwd, (l && g_cwd[l - 1] == '/') ? "" : "/", tmp);
    return plat_path(joined, out, out_size);
  }
  return plat_path(tmp, out, out_size);
}

/* ------------------------------------------------------------------------- */
/* Memory management                                                          */
/* ------------------------------------------------------------------------- */

static uint32_t lc_malloc(Cpu *cpu, uint32_t size, uint32_t b, uint32_t c, uint32_t d) {
  gaddr p;
  (void)b;
  (void)c;
  (void)d;
  if (!g_guest_mem) return 0;
  if (size == 0) size = 1;
  p = gmem_alloc(g_guest_mem, size);
  if (!p) {
    static bool warned;
    lc_errno_set(LC_ENOMEM);
    if (!warned) {
      warned = true;
      LOGW(TAG, "malloc(%u) failed: guest heap exhausted", (unsigned)size);
    }
    return 0;
  }
  {
    static int amode = -1, acount;
    if (amode < 0) amode = getenv("ZI_TRACE_ALLOC") ? 1 : 0;
    if (amode && acount < 32 && size >= 8192) {
      acount++;
      LOGI(TAG, "alloc %u bytes -> %08x (lr=%08x)", size, p, cpu->r[14]);
    }
  }
  return p;
}

static uint32_t lc_calloc(Cpu *cpu, uint32_t count, uint32_t size, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)c;
  (void)d;
  if (!g_guest_mem) return 0;
  if (size && count > 0xFFFFFFFFu / size) {
    lc_errno_set(LC_ENOMEM);
    return 0;
  }
  {
    gaddr p = gmem_calloc(g_guest_mem, count ? count : 1, size ? size : 1);
    if (!p) lc_errno_set(LC_ENOMEM);
    return p;
  }
}

static uint32_t lc_realloc(Cpu *cpu, uint32_t ptr, uint32_t size, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)c;
  (void)d;
  if (!g_guest_mem) return 0;
  if (!ptr) return lc_malloc(cpu, size, 0, 0, 0);
  if (!in_guest_heap(ptr)) {
    static bool warned;
    lc_errno_set(LC_EINVAL);
    if (!warned) {
      warned = true;
      LOGW(TAG, "realloc(%08x): pointer is not inside the guest heap", (unsigned)ptr);
    }
    return 0;
  }
  {
    gaddr p = gmem_realloc(g_guest_mem, ptr, size ? size : 1);
    if (!p) lc_errno_set(LC_ENOMEM);
    return p;
  }
}

static uint32_t lc_free(Cpu *cpu, uint32_t ptr, uint32_t b, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (!ptr || !g_guest_mem) return 0;
  {
    /* ZI_NO_FREE: leak instead of freeing, to tell use-after-free bugs from
     * ownership bugs in the guest's own allocator. */
    static int mode = -1;
    if (mode < 0) mode = getenv("ZI_NO_FREE") ? 1 : 0;
    if (mode) return 0;
  }
  if (!in_guest_heap(ptr)) {
    static bool warned;
    if (!warned) {
      warned = true;
      LOGW(TAG, "free(%08x): pointer is not inside the guest heap (ignored)", (unsigned)ptr);
    }
    return 0;
  }
  gmem_free(g_guest_mem, ptr);
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Raw memory and strings                                                     */
/* ------------------------------------------------------------------------- */

static uint32_t lc_bzero(Cpu *cpu, uint32_t ptr, uint32_t len, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)c;
  (void)d;
  if (len && q_ptr(ptr, len)) memset(g2h(g_guest_mem, ptr), 0, len);
  return 0;
}


/* ZI_WATCH_WRITE=<hex>: log HLE memory writes that touch that address. */
static void trace_hle_write(const char *fn, gaddr dst, size_t n, gaddr src) {
  static gaddr waddr = 1;
  if (waddr == 1) {
    const char *e = getenv("ZI_WATCH_WRITE");
    waddr = e ? (gaddr)strtoul(e, NULL, 0) : 0;
  }
  if (!waddr) return;
  if (waddr >= dst && waddr < dst + n)
    LOGW(TAG, "HEL_WRITE %s dst=%08x len=%zu src=%08x hits watch (value %08x)", fn, dst, n, src,
         q_rd32(waddr));
}


/* std::vector<T*>::size() const, imported as a weak libstdc++ symbol. The
 * layout is {begin, end, end_of_storage} with 4-byte elements. */
static uint32_t lc_vector_size(Cpu *cpu, uint32_t self, uint32_t a1, uint32_t a2, uint32_t a3) {
  uint32_t b, e;
  (void)cpu; (void)a1; (void)a2; (void)a3;
  if (!self || !q_ptr(self, 12)) return 0;
  b = q_rd32(self);
  e = q_rd32(self + 4);
  if (e < b) return 0;
  return (e - b) >> 2;
}

static uint32_t lc_memcpy(Cpu *cpu, uint32_t dst, uint32_t src, uint32_t n, uint32_t d) {
  (void)cpu;
  (void)d;
  if (!n) return dst;
  if (!q_ptr(dst, n) || !q_ptr(src, n)) return 0;
  trace_hle_write("memcpy", dst, n, src);
  memcpy(g2h(g_guest_mem, dst), g2h(g_guest_mem, src), n);
  return dst;
}

static uint32_t lc_memmove(Cpu *cpu, uint32_t dst, uint32_t src, uint32_t n, uint32_t d) {
  (void)cpu;
  (void)d;
  if (!n) return dst;
  if (!q_ptr(dst, n) || !q_ptr(src, n)) return 0;
  memmove(g2h(g_guest_mem, dst), g2h(g_guest_mem, src), n);
  return dst;
}

static uint32_t lc_memset(Cpu *cpu, uint32_t dst, uint32_t value, uint32_t n, uint32_t d) {
  (void)cpu;
  (void)d;
  if (!n) return dst;
  if (!q_ptr(dst, n)) return 0;
  trace_hle_write("memset", dst, n, 0);
  memset(g2h(g_guest_mem, dst), (int)(value & 0xFF), n);
  return dst;
}

static uint32_t lc_memcmp(Cpu *cpu, uint32_t a, uint32_t b, uint32_t n, uint32_t d) {
  (void)cpu;
  (void)d;
  if (!n) return 0;
  if (!q_ptr(a, n) || !q_ptr(b, n)) return 0;
  return (uint32_t)(int32_t)memcmp(g2h(g_guest_mem, a), g2h(g_guest_mem, b), n);
}

static uint32_t lc_strlen(Cpu *cpu, uint32_t s, uint32_t b, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  return (uint32_t)q_strnlen(s, (size_t)-1);
}

/** Byte-at-a-time comparison of two guest strings. */
static int32_t lc_strcmp_n(gaddr a, gaddr b, size_t maxlen, bool fold) {
  size_t i;
  for (i = 0; i < maxlen; i++) {
    uint8_t ca = q_rd8(a + (gaddr)i);
    uint8_t cb = q_rd8(b + (gaddr)i);
    if (fold) {
      if (ca >= 'A' && ca <= 'Z') ca = (uint8_t)(ca + 32);
      if (cb >= 'A' && cb <= 'Z') cb = (uint8_t)(cb + 32);
    }
    if (ca != cb) return (int32_t)ca - (int32_t)cb;
    if (!ca) return 0;
  }
  return 0;
}


/* ZI_TRACE_CMP: log the strings passed to strcmp/strncmp (asset lookups). */
static void trace_cmp(Cpu *c, const char *fn, gaddr a, gaddr b) {
  static int mode = -1, count;
  if (mode < 0) mode = getenv("ZI_TRACE_CMP") ? 1 : 0;
  if (!mode) return;
  char sa[96], sb[96];
  q_cstr(a, sa, sizeof sa);
  q_cstr(b, sb, sizeof sb);
  for (char *p = sa; *p; p++) if ((unsigned char)*p < 32 || (unsigned char)*p > 126) *p = '.';
  for (char *p = sb; *p; p++) if ((unsigned char)*p < 32 || (unsigned char)*p > 126) *p = '.';
  /* The GL extension parser generates thousands of "GL_..." comparisons; do
   * not let them consume the log budget. */
  if (strncmp(sa, "GL_", 3) == 0 && strncmp(sb, "GL_", 3) == 0) return;
  if (count++ > 4000) return;
  LOGI(TAG, "%s(\"%s\", \"%s\")", fn, sa, sb);
  (void)c;
}

static uint32_t lc_strcmp(Cpu *cpu, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)c;
  (void)d;
  if (!q_ptr(a, 1) || !q_ptr(b, 1)) return 0;
  trace_cmp(cpu, "strcmp", a, b);
  return (uint32_t)lc_strcmp_n(a, b, (size_t)-1, false);
}

static uint32_t lc_strncmp(Cpu *cpu, uint32_t a, uint32_t b, uint32_t n, uint32_t d) {
  (void)cpu;
  (void)d;
  if (!n) return 0;
  if (!q_ptr(a, 1) || !q_ptr(b, 1)) return 0;
  trace_cmp(cpu, "strncmp", a, b);
  return (uint32_t)lc_strcmp_n(a, b, n, false);
}

static uint32_t lc_strcasecmp(Cpu *cpu, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
  if (q_ptr(a, 1) && q_ptr(b, 1)) trace_cmp(cpu, "strcasecmp", a, b);
  (void)cpu;
  (void)c;
  (void)d;
  if (!q_ptr(a, 1) || !q_ptr(b, 1)) return 0;
  return (uint32_t)lc_strcmp_n(a, b, (size_t)-1, true);
}

static uint32_t lc_strncasecmp(Cpu *cpu, uint32_t a, uint32_t b, uint32_t n, uint32_t d) {
  (void)cpu;
  (void)d;
  if (!n) return 0;
  if (!q_ptr(a, 1) || !q_ptr(b, 1)) return 0;
  return (uint32_t)lc_strcmp_n(a, b, n, true);
}

static uint32_t lc_strcpy(Cpu *cpu, uint32_t dst, uint32_t src, uint32_t c, uint32_t d) {
  size_t n;
  (void)cpu;
  (void)c;
  (void)d;
  if (!q_ptr(dst, 1) || !q_ptr(src, 1)) return 0;
  n = q_strnlen(src, (size_t)-1);
  if (!q_ptr(src, n + 1) || !q_ptr(dst, n + 1)) return 0;
  trace_hle_write("strcpy", dst, n + 1, src);
  memcpy(g2h(g_guest_mem, dst), g2h(g_guest_mem, src), n + 1);
  return dst;
}

static uint32_t lc_strncpy(Cpu *cpu, uint32_t dst, uint32_t src, uint32_t n, uint32_t d) {
  size_t i = 0, len;
  (void)cpu;
  (void)d;
  if (!n) return dst;
  if (!q_ptr(dst, n) || !q_ptr(src, 1)) return 0;
  len = q_strnlen(src, n);
  for (; i < len; i++) q_wr8(dst + (gaddr)i, q_rd8(src + (gaddr)i));
  for (; i < n; i++) q_wr8(dst + (gaddr)i, 0);
  return dst;
}

static uint32_t lc_strcat(Cpu *cpu, uint32_t dst, uint32_t src, uint32_t c, uint32_t d) {
  size_t dl, sl;
  (void)cpu;
  (void)c;
  (void)d;
  if (!q_ptr(dst, 1) || !q_ptr(src, 1)) return 0;
  dl = q_strnlen(dst, (size_t)-1);
  sl = q_strnlen(src, (size_t)-1);
  if (!q_ptr(src, sl + 1) || !q_ptr(dst, dl + sl + 1)) return 0;
  memcpy(g2h(g_guest_mem, dst + (gaddr)dl), g2h(g_guest_mem, src), sl + 1);
  return dst;
}

static uint32_t lc_strchr(Cpu *cpu, uint32_t s, uint32_t ch, uint32_t c, uint32_t d) {
  size_t i = 0;
  uint8_t want = (uint8_t)(ch & 0xFF);
  (void)cpu;
  (void)c;
  (void)d;
  if (!q_ptr(s, 1)) return 0;
  for (;;) {
    uint8_t cur;
    if (!q_read(s + (gaddr)i, &cur, 1)) return 0;
    if (cur == want) return s + (gaddr)i;
    if (!cur) return 0;
    i++;
  }
}

static uint32_t lc_strrchr(Cpu *cpu, uint32_t s, uint32_t ch, uint32_t c, uint32_t d) {
  size_t i = 0;
  uint8_t want = (uint8_t)(ch & 0xFF);
  gaddr hit = 0;
  (void)cpu;
  (void)c;
  (void)d;
  if (!q_ptr(s, 1)) return 0;
  for (;;) {
    uint8_t cur;
    if (!q_read(s + (gaddr)i, &cur, 1)) return hit;
    if (cur == want) hit = s + (gaddr)i;
    if (!cur) return hit;
    i++;
  }
}

static uint32_t lc_strstr(Cpu *cpu, uint32_t hay, uint32_t needle, uint32_t c, uint32_t d) {
  size_t hl, nl, i;
  (void)cpu;
  (void)c;
  (void)d;
  if (!q_ptr(hay, 1) || !q_ptr(needle, 1)) return 0;
  nl = q_strnlen(needle, (size_t)-1);
  if (!nl) return hay;
  hl = q_strnlen(hay, (size_t)-1);
  if (nl > hl) return 0;
  if (!q_ptr(hay, hl + 1)) return 0;
  for (i = 0; i + nl <= hl; i++) {
    if (memcmp(g2h(g_guest_mem, hay + (gaddr)i), g2h(g_guest_mem, needle), nl) == 0)
      return hay + (gaddr)i;
  }
  return 0;
}

static uint32_t lc_strcspn(Cpu *cpu, uint32_t s, uint32_t reject, uint32_t c, uint32_t d) {
  size_t i;
  size_t rl;
  (void)cpu;
  (void)c;
  (void)d;
  if (!q_ptr(s, 1) || !q_ptr(reject, 1)) return 0;
  rl = q_strnlen(reject, (size_t)-1);
  if (!q_ptr(reject, rl + 1)) return 0;
  for (i = 0;; i++) {
    uint8_t cur;
    if (!q_read(s + (gaddr)i, &cur, 1)) return (uint32_t)i;
    if (!cur) return (uint32_t)i;
    if (memchr(g2h(g_guest_mem, reject), cur, rl)) return (uint32_t)i;
  }
}

static uint32_t lc_strlcpy(Cpu *cpu, uint32_t dst, uint32_t src, uint32_t size, uint32_t d) {
  size_t sl;
  (void)cpu;
  (void)d;
  if (!q_ptr(src, 1)) return 0;
  sl = q_strnlen(src, (size_t)-1);
  if (!size) return (uint32_t)sl;
  if (!q_ptr(dst, size)) return (uint32_t)sl;
  {
    size_t n = sl < (size - 1) ? sl : (size - 1);
    memcpy(g2h(g_guest_mem, dst), g2h(g_guest_mem, src), n);
    *(char *)g2h(g_guest_mem, dst + (gaddr)n) = '\0';
  }
  return (uint32_t)sl;
}

static gaddr g_strtok_next;

static uint32_t lc_strtok(Cpu *cpu, uint32_t s, uint32_t delim, uint32_t c, uint32_t d) {
  size_t rl;
  gaddr p;
  (void)cpu;
  (void)c;
  (void)d;
  if (!q_ptr(delim, 1)) return 0;
  rl = q_strnlen(delim, (size_t)-1);
  if (!q_ptr(delim, rl + 1)) return 0;
  p = s ? s : g_strtok_next;
  if (!p) return 0;
  /* Skip leading delimiters. */
  for (;;) {
    uint8_t ch;
    if (!q_read(p, &ch, 1)) return 0;
    if (!ch) {
      g_strtok_next = 0;
      return 0;
    }
    if (!memchr(g2h(g_guest_mem, delim), ch, rl)) break;
    p++;
  }
  {
    gaddr start = p;
    for (;;) {
      uint8_t ch;
      if (!q_read(p, &ch, 1)) {
        g_strtok_next = 0;
        return start;
      }
      if (!ch) {
        g_strtok_next = 0;
        return start;
      }
      if (memchr(g2h(g_guest_mem, delim), ch, rl)) {
        q_wr8(p, 0);
        g_strtok_next = p + 1;
        return start;
      }
      p++;
    }
  }
}

/* ------------------------------------------------------------------------- */
/* strtol / atoi / atol / atof                                                */
/* ------------------------------------------------------------------------- */

static int32_t lc_strtol_host(const char *s, const char **end, int base) {
  const char *p = s;
  bool neg = false;
  uint64_t acc = 0;
  bool any = false;
  bool overflow = false;

  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\f' || *p == '\v') p++;
  if (*p == '+' || *p == '-') {
    neg = (*p == '-');
    p++;
  }
  if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X') &&
      isxdigit((unsigned char)p[2])) {
    p += 2;
    base = 16;
  } else if (base == 0) {
    base = (p[0] == '0') ? 8 : 10;
  }
  if (base < 2 || base > 36) {
    if (end) *end = s;
    return 0;
  }
  for (;;) {
    int digit;
    unsigned char ch = (unsigned char)*p;
    if (ch >= '0' && ch <= '9') digit = ch - '0';
    else if (ch >= 'a' && ch <= 'z') digit = ch - 'a' + 10;
    else if (ch >= 'A' && ch <= 'Z') digit = ch - 'A' + 10;
    else break;
    if (digit >= base) break;
    any = true;
    if (acc > (0x7FFFFFFFFFFFFFFFull - (uint64_t)digit) / (uint64_t)base) overflow = true;
    acc = acc * (uint64_t)base + (uint64_t)digit;
    p++;
  }
  if (!any) {
    if (end) *end = s;
    return 0;
  }
  if (end) *end = p;
  /* Clamp against the 32-bit guest range *before* applying the sign. */
  if (overflow || (neg ? acc > 0x80000000ull : acc > 0x7FFFFFFFull)) {
    lc_errno_set(34); /* ERANGE */
    return neg ? (int32_t)0x80000000 : 0x7FFFFFFF;
  }
  if (neg) return (int32_t)(0u - (uint32_t)acc);
  return (int32_t)(uint32_t)acc;
}

static uint32_t lc_strtol(Cpu *cpu, uint32_t s, uint32_t endp, uint32_t base, uint32_t d) {
  char buf[LC_MAX_STR];
  const char *end = NULL;
  int32_t value;
  (void)cpu;
  (void)d;
  if (!q_cstr(s, buf, sizeof(buf))) {
    if (endp) q_wr32(endp, s);
    return 0;
  }
  value = lc_strtol_host(buf, &end, (int)base);
  if (endp) q_wr32(endp, s + (gaddr)(end ? (end - buf) : 0));
  return (uint32_t)value;
}

static uint32_t lc_atoi(Cpu *cpu, uint32_t s, uint32_t b, uint32_t c, uint32_t d) {
  return lc_strtol(cpu, s, 0, 10, d);
}

static uint32_t lc_atol(Cpu *cpu, uint32_t s, uint32_t b, uint32_t c, uint32_t d) {
  (void)b;
  (void)c;
  return lc_strtol(cpu, s, 0, 10, d);
}

static uint32_t lc_atof(Cpu *cpu, uint32_t s, uint32_t b, uint32_t c, uint32_t d) {
  char buf[LC_MAX_STR];
  double value = 0.0;
  uint64_t bits = 0;
  (void)b;
  (void)c;
  (void)d;
  if (q_cstr(s, buf, sizeof(buf))) value = strtod(buf, NULL);
  memcpy(&bits, &value, sizeof(bits));
  cpu_set_result64(cpu, bits);
  return (uint32_t)bits;
}

static uint32_t lc_tolower(Cpu *cpu, uint32_t ch, uint32_t b, uint32_t c, uint32_t d) {
  uint32_t v = ch & 0xFF;
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (v >= 'A' && v <= 'Z') v += 32;
  return v;
}

/* ------------------------------------------------------------------------- */
/* Formatted output                                                           */
/* ------------------------------------------------------------------------- */

static uint32_t lc_puts(Cpu *cpu, uint32_t s, uint32_t b, uint32_t c, uint32_t d) {
  size_t len;
  const char *p;
  (void)b;
  (void)c;
  (void)d;
  len = q_strnlen(s, LC_MAX_OUT);
  p = q_ptr(s, len ? len : 1) ? (const char *)g2h(g_guest_mem, s) : NULL;
  if (!p) return (uint32_t)-1;
  plat_write_console(p, len);
  plat_write_console("\n", 1);
  return 0;
}

static uint32_t lc_putchar(Cpu *cpu, uint32_t ch, uint32_t b, uint32_t c, uint32_t d) {
  char chr = (char)(ch & 0xFF);
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  plat_write_console(&chr, 1);
  return (uint32_t)(unsigned char)chr;
}

/**
 * Shared implementation of printf/fprintf/sprintf/snprintf and their v*
 * variants.
 *
 *   dest != 0            -> write into the guest buffer (bounded by dest_size,
 *                           dest_size == 0 means "sprintf, no bound"),
 *   file != 0            -> write through a guest FILE handle,
 *   console == true      -> write to the runtime console,
 *   none of the above    -> compute the length only (snprintf(buf, 0, ...)).
 *
 * The return value follows C99: the number of characters that *would* have
 * been written, or (uint32_t)-1 when the format string is unreadable.
 */
static uint32_t lc_format_to(Cpu *cpu, LcArgs *args, gaddr fmt_addr, bool wide, gaddr dest,
                             uint32_t dest_size, LcFileSlot *file, bool console) {
  char fmtbuf[LC_MAX_STR];
  LcBuf out;
  uint32_t result = (uint32_t)-1;
  memset(&out, 0, sizeof(out));
  if (!q_cstr(fmt_addr, fmtbuf, sizeof(fmtbuf))) return result;
  lc_format(args, &out, fmtbuf, wide);
  if (!out.p) {
    lc_buf_reserve(&out, 0);
    if (out.p) out.p[0] = '\0';
  }
  if (out.oom) {
    static bool warned;
    if (!warned) {
      warned = true;
      LOGW(TAG, "formatted output truncated at %u bytes", (unsigned)LC_MAX_OUT);
    }
  }
  if (dest && dest_size) {
    /* snprintf: at most size-1 characters plus the terminator. */
    size_t room = (size_t)dest_size - 1u;
    size_t n = out.len < room ? out.len : room;
    if (n && q_ptr(dest, n)) memcpy(g2h(g_guest_mem, dest), out.p ? out.p : "", n);
    if (q_ptr(dest + (gaddr)n, 1)) *(char *)g2h(g_guest_mem, dest + (gaddr)n) = '\0';
    result = (uint32_t)out.len;
  } else if (dest) {
    /* sprintf: unbounded, but never past the end of the arena. */
    size_t n = out.len;
    if (n && q_ptr(dest, n)) memcpy(g2h(g_guest_mem, dest), out.p ? out.p : "", n);
    if (q_ptr(dest + (gaddr)n, 1)) *(char *)g2h(g_guest_mem, dest + (gaddr)n) = '\0';
    result = (uint32_t)n;
  } else if (file) {
    int32_t wrote = lc_file_write(file, out.p ? out.p : "", out.len);
    result = wrote < 0 ? (uint32_t)-1 : (uint32_t)wrote;
  } else if (console) {
    if (out.len) plat_write_console(out.p, out.len);
    result = (uint32_t)out.len;
  } else {
    result = (uint32_t)out.len;
  }
  lc_buf_free(&out);
  return result;
}

static uint32_t lc_printf(Cpu *cpu, uint32_t fmt, uint32_t a1, uint32_t a2, uint32_t a3) {
  LcArgs args;
  lc_args_regs(&args, cpu, fmt, a1, a2, a3, 1);
  return lc_format_to(cpu, &args, fmt, false, 0, 0, NULL, true);
}

static uint32_t lc_fprintf(Cpu *cpu, uint32_t f, uint32_t fmt, uint32_t a2, uint32_t a3) {
  LcArgs args;
  LcFileSlot *slot = lc_file(f);
  if (!slot) return (uint32_t)-1;
  lc_args_regs(&args, cpu, f, fmt, a2, a3, 2);
  return lc_format_to(cpu, &args, fmt, false, 0, 0, slot, false);
}

static uint32_t lc_sprintf(Cpu *cpu, uint32_t buf, uint32_t fmt, uint32_t a2, uint32_t a3) {
  LcArgs args;
  lc_args_regs(&args, cpu, buf, fmt, a2, a3, 2);
  return lc_format_to(cpu, &args, fmt, false, buf, 0, NULL, false);
}

static uint32_t lc_snprintf(Cpu *cpu, uint32_t buf, uint32_t size, uint32_t fmt, uint32_t a3) {
  LcArgs args;
  lc_args_regs(&args, cpu, buf, size, fmt, a3, 3);
  if (!size) return lc_format_to(cpu, &args, fmt, false, 0, 0, NULL, false);
  return lc_format_to(cpu, &args, fmt, false, buf, size, NULL, false);
}

static uint32_t lc_vfprintf(Cpu *cpu, uint32_t f, uint32_t fmt, uint32_t ap, uint32_t d) {
  LcArgs args;
  LcFileSlot *slot = lc_file(f);
  (void)d;
  if (!slot) return (uint32_t)-1;
  lc_args_va(&args, cpu, ap);
  return lc_format_to(cpu, &args, fmt, false, 0, 0, slot, false);
}

static uint32_t lc_vsprintf(Cpu *cpu, uint32_t buf, uint32_t fmt, uint32_t ap, uint32_t d) {
  LcArgs args;
  (void)d;
  lc_args_va(&args, cpu, ap);
  return lc_format_to(cpu, &args, fmt, false, buf, 0, NULL, false);
}

static uint32_t lc_vsnprintf(Cpu *cpu, uint32_t buf, uint32_t size, uint32_t fmt, uint32_t ap) {
  LcArgs args;
  lc_args_va(&args, cpu, ap);
  if (!size) return lc_format_to(cpu, &args, fmt, false, 0, 0, NULL, false);
  return lc_format_to(cpu, &args, fmt, false, buf, size, NULL, false);
}

/* ------------------------------------------------------------------------- */
/* sscanf                                                                     */
/* ------------------------------------------------------------------------- */

static bool lc_skip_space(const char **pp) {
  bool any = false;
  while (**pp == ' ' || **pp == '\t' || **pp == '\n' || **pp == '\r' || **pp == '\f' ||
         **pp == '\v') {
    (*pp)++;
    any = true;
  }
  return any;
}

/** Minimal scanf over already-host-resident strings; writes results to guest. */
static int lc_scan(const char *src, const char *fmt, LcArgs *args) {
  int assigned = 0;
  const char *s = src;
  while (*fmt) {
    if (isspace((unsigned char)*fmt)) {
      lc_skip_space(&s);
      fmt++;
      continue;
    }
    if (*fmt != '%') {
      if (*s != *fmt) break;
      s++;
      fmt++;
      continue;
    }
    fmt++;
    if (*fmt == '%') {
      if (*s != '%') break;
      s++;
      fmt++;
      continue;
    }
    {
      bool suppress = false;
      int width = 0;
      LcLen len = LC_LEN_NONE;
      char conv;
      uint32_t dst = 0;

      if (*fmt == '*') {
        suppress = true;
        fmt++;
      }
      while (isdigit((unsigned char)*fmt)) {
        width = width * 10 + (*fmt - '0');
        fmt++;
      }
      switch (*fmt) {
        case 'h':
          fmt++;
          if (*fmt == 'h') {
            fmt++;
            len = LC_LEN_HH;
          } else {
            len = LC_LEN_H;
          }
          break;
        case 'l':
          fmt++;
          if (*fmt == 'l') {
            fmt++;
            len = LC_LEN_LL;
          } else {
            len = LC_LEN_L;
          }
          break;
        case 'z':
        case 't':
          fmt++;
          len = LC_LEN_Z;
          break;
        case 'j':
          fmt++;
          len = LC_LEN_J;
          break;
        case 'L':
          fmt++;
          len = LC_LEN_CAP_L;
          break;
        default:
          break;
      }
      conv = *fmt;
      if (!conv) break;
      fmt++;
      if (!suppress) dst = lc_args_u32(args);
      if (args->bad) break;

      if (conv == 'c') {
        int n = width ? width : 1;
        char buf[64];
        if (n > (int)sizeof(buf)) n = (int)sizeof(buf);
        for (int i = 0; i < n; i++) {
          if (!*s) return assigned;
          buf[i] = *s++;
        }
        if (!suppress && q_ptr(dst, (size_t)n)) {
          memcpy(g2h(g_guest_mem, dst), buf, (size_t)n);
          assigned++;
        }
        continue;
      }

      lc_skip_space(&s);

      if (conv == 's') {
        const char *start = s;
        int n = 0;
        char buf[LC_MAX_STR];
        while (*s && !isspace((unsigned char)*s) && (width == 0 || n < width) &&
               n < (int)sizeof(buf) - 1) {
          buf[n++] = *s++;
        }
        buf[n] = '\0';
        if (n == 0) {
          s = start;
          return assigned;
        }
        if (!suppress && q_ptr(dst, (size_t)n + 1)) {
          memcpy(g2h(g_guest_mem, dst), buf, (size_t)n + 1);
          assigned++;
        }
        continue;
      }

      if (conv == 'x' || conv == 'X' || conv == 'o' || conv == 'u' || conv == 'd' || conv == 'i') {
        char buf[128];
        int n = 0;
        int base = (conv == 'x' || conv == 'X') ? 16 : (conv == 'o' ? 8 : 10);
        if (conv == 'i') base = 0;
        if (*s == '+' || *s == '-') buf[n++] = *s++;
        if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
          buf[n++] = *s++;
          buf[n++] = *s++;
        }
        while (*s && n < (int)sizeof(buf) - 1 && (width == 0 || n < width) &&
               (isxdigit((unsigned char)*s) || *s == 'x' || *s == 'X')) {
          buf[n++] = *s++;
        }
        buf[n] = '\0';
        if (n == 0) return assigned;
        {
          const char *end = NULL;
          int32_t v = lc_strtol_host(buf, &end, base);
          if (end == buf) return assigned;
          if (!suppress) {
            if (len == LC_LEN_LL || len == LC_LEN_J) {
              if (q_ptr(dst, 8)) {
                int64_t wide64 = v;
                memcpy(g2h(g_guest_mem, dst), &wide64, 8);
                assigned++;
              }
            } else if (len == LC_LEN_HH) {
              q_wr8(dst, (uint8_t)v);
              assigned++;
            } else if (len == LC_LEN_H) {
              q_wr16(dst, (uint16_t)v);
              assigned++;
            } else {
              q_wr32(dst, (uint32_t)v);
              assigned++;
            }
          }
        }
        continue;
      }

      if (conv == 'f' || conv == 'e' || conv == 'E' || conv == 'g' || conv == 'G') {
        char buf[128];
        int n = 0;
        while (*s && n < (int)sizeof(buf) - 1 && (width == 0 || n < width) &&
               (isdigit((unsigned char)*s) || *s == '.' || *s == '+' || *s == '-' || *s == 'e' ||
                *s == 'E')) {
          buf[n++] = *s++;
        }
        buf[n] = '\0';
        if (n == 0) return assigned;
        if (!suppress) {
          double d = strtod(buf, NULL);
          if (len == LC_LEN_CAP_L || len == LC_LEN_L) {
            q_write(dst, &d, 8);
          } else {
            float f = (float)d;
            q_write(dst, &f, 4);
          }
          assigned++;
        }
        continue;
      }

      /* Unknown conversion: stop rather than misparse. */
      return assigned;
    }
  }
  return assigned;
}

static uint32_t lc_sscanf(Cpu *cpu, uint32_t str, uint32_t fmt, uint32_t a2, uint32_t a3) {
  char sbuf[LC_MAX_STR];
  char fbuf[LC_MAX_STR];
  LcArgs args;
  (void)fmt;
  if (!q_cstr(str, sbuf, sizeof(sbuf))) return 0;
  if (!q_cstr(fmt, fbuf, sizeof(fbuf))) return 0;
  lc_args_regs(&args, cpu, str, fmt, a2, a3, 2);
  return (uint32_t)lc_scan(sbuf, fbuf, &args);
}

/* ------------------------------------------------------------------------- */
/* stdio                                                                      */
/* ------------------------------------------------------------------------- */

static uint32_t lc_fopen(Cpu *cpu, uint32_t gpath, uint32_t gmode, uint32_t c, uint32_t d) {
  char path[LC_HOST_PATH];
  char mode[16];
  char hostmode[20];
  const char *host;
  FILE *fp;
  (void)cpu;
  (void)c;
  (void)d;
  if (!lc_translate(gpath, path, sizeof(path))) {
    lc_errno_set(LC_EINVAL);
    return 0;
  }
  if (!q_cstr(gmode, mode, sizeof(mode))) {
    lc_errno_set(LC_EINVAL);
    return 0;
  }
  /* Darwin ignores 'b'; on Windows binary is what keeps fread() byte exact. */
  snprintf(hostmode, sizeof(hostmode), "%s%s", mode, strchr(mode, 'b') ? "" : "b");
  host = path;
  {
    static int fsmode = -1;
    if (fsmode < 0) fsmode = getenv("ZI_TRACE_FS") ? 1 : 0;
    if (fsmode) {
      char guest[256];
      q_cstr(gpath, guest, sizeof(guest));
      LOGI(TAG, "fopen(\"%s\") mode=%s -> %s", guest, mode, host);
    }
  }
  fp = fopen(host, hostmode);
  if (!fp) {
    lc_errno_set(LC_ENOENT);
    return 0;
  }
  {
    gaddr handle = lc_file_new(fp, LC_FK_FILE);
    if (!handle) {
      fclose(fp);
      return 0;
    }
    return handle;
  }
}

static uint32_t lc_fclose(Cpu *cpu, uint32_t f, uint32_t b, uint32_t c, uint32_t d) {
  LcFileSlot *slot = lc_file(f);
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (!slot) {
    lc_errno_set(LC_EBADF);
    return (uint32_t)-1;
  }
  if (slot->kind != LC_FK_FILE) {
    if (slot->kind == LC_FK_STDERR) fflush(stderr);
    fflush(stdout);
  } else if (slot->fp) {
    fclose(slot->fp);
  }
  lc_file_release(slot);
  return 0;
}

static uint32_t lc_fread(Cpu *cpu, uint32_t ptr, uint32_t size, uint32_t count, uint32_t f) {
  LcFileSlot *slot = lc_file(f);
  size_t total;
  (void)cpu;
  if (!slot || slot->kind != LC_FK_FILE || !slot->fp) return 0;
  if (!size || !count) return 0;
  if (count > 0xFFFFFFFFu / size) return 0;
  total = (size_t)size * count;
  if (!q_ptr(ptr, total)) return 0;
  {
    size_t got = fread(g2h(g_guest_mem, ptr), size, count, slot->fp);
    if ((size_t)size * count >= 4096) {
      const unsigned char *b = (const unsigned char *)g2h(g_guest_mem, ptr);
      size_t n = (size_t)got * size;
      char hex[64];
      size_t k = 0;
      for (size_t i = 0; i < 12 && i < n && k + 3 < sizeof hex; i++)
        k += (size_t)snprintf(hex + k, sizeof hex - k, "%02x", b[i]);
      hex[k] = 0;
      LOGW(TAG, "big fread(%u x %u) -> %u (pos=%ld) ptr=%08x head=%s", size, count, (unsigned)got,
           ftell(slot->fp), ptr, hex);
    }
    {
      extern void step_trace_stores(gaddr addr, const void *data, size_t len);
      step_trace_stores(ptr, g2h(g_guest_mem, ptr), got * size);
    }
    {
      static int rmode = -1, rcount;
      if (rmode < 0) rmode = getenv("ZI_TRACE_READS") ? 1 : 0;
      if (rmode && rcount < 2 && got * size <= 64) {
        rcount++;
        extern void pc_history_dump(void);
        LOGI(TAG, "fread(%u x %u) -- recent PCs:", size, count);
        pc_history_dump();
      }
    }
    static int fsmode = -1;
    if (fsmode < 0) fsmode = getenv("ZI_TRACE_FS") ? 1 : 0;
    if (fsmode) {
      size_t n = got * size;
      char txt[80];
      size_t k = 0;
      for (size_t b = 0; b < n && k + 1 < sizeof txt; b++) {
        unsigned char ch = ((const unsigned char *)g2h(g_guest_mem, ptr))[b];
        txt[k++] = (ch >= 32 && ch < 127) ? (char)ch : '.';
      }
      txt[k] = 0;
      LOGI(TAG, "fread(%u x %u) -> %u : %s", size, count, (unsigned)got, txt);
    }
    return (uint32_t)got;
  }
}

static uint32_t lc_fwrite(Cpu *cpu, uint32_t ptr, uint32_t size, uint32_t count, uint32_t f) {
  LcFileSlot *slot = lc_file(f);
  size_t total;
  (void)cpu;
  if (!slot || !size || !count) return 0;
  if (count > 0xFFFFFFFFu / size) return 0;
  total = (size_t)size * count;
  if (!q_ptr(ptr, total)) return 0;
  if (slot->kind != LC_FK_FILE) {
    plat_write_console((const char *)g2h(g_guest_mem, ptr), total);
    return count;
  }
  if (!slot->fp) return 0;
  return (uint32_t)fwrite(g2h(g_guest_mem, ptr), size, count, slot->fp);
}

static uint32_t lc_fseek(Cpu *cpu, uint32_t f, uint32_t off, uint32_t whence, uint32_t d) {
  LcFileSlot *slot = lc_file(f);
  (void)cpu;
  (void)d;
  if (!slot || slot->kind != LC_FK_FILE || !slot->fp) {
    lc_errno_set(LC_EBADF);
    return (uint32_t)-1;
  }
  if (whence > 2) {
    lc_errno_set(LC_EINVAL);
    return (uint32_t)-1;
  }
  if (fseek(slot->fp, (long)(int32_t)off, (int)whence) != 0) return (uint32_t)-1;
  return 0;
}

static uint32_t lc_ftell(Cpu *cpu, uint32_t f, uint32_t b, uint32_t c, uint32_t d) {
  LcFileSlot *slot = lc_file(f);
  long pos;
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (!slot || slot->kind != LC_FK_FILE || !slot->fp) {
    lc_errno_set(LC_EBADF);
    return (uint32_t)-1;
  }
  pos = ftell(slot->fp);
  if (pos < 0) return (uint32_t)-1;
  {
    static int fsmode = -1;
    if (fsmode < 0) fsmode = getenv("ZI_TRACE_FS") ? 1 : 0;
    if (fsmode) LOGI(TAG, "ftell -> %ld", (long)pos);
  }
  return (uint32_t)pos;
}

static uint32_t lc_fgets(Cpu *cpu, uint32_t buf, uint32_t size, uint32_t f, uint32_t d) {
  LcFileSlot *slot = lc_file(f);
  char tmp[LC_MAX_STR];
  (void)cpu;
  (void)d;
  if (!slot || slot->kind != LC_FK_FILE || !slot->fp || size < 2) return 0;
  if (size > sizeof(tmp)) size = sizeof(tmp);
  if (!q_ptr(buf, size)) return 0;
  if (!fgets(tmp, (int)size, slot->fp)) return 0;
  {
    size_t n = strlen(tmp);
    if (!q_ptr(buf, n + 1)) return 0;
    memcpy(g2h(g_guest_mem, buf), tmp, n + 1);
  }
  return buf;
}

static uint32_t lc_remove(Cpu *cpu, uint32_t gpath, uint32_t b, uint32_t c, uint32_t d) {
  char path[LC_HOST_PATH];
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (!lc_translate(gpath, path, sizeof(path))) return (uint32_t)-1;
  if (remove(path) != 0) {
    lc_errno_set(LC_ENOENT);
    return (uint32_t)-1;
  }
  return 0;
}

static uint32_t lc_rename(Cpu *cpu, uint32_t gold, uint32_t gnew, uint32_t c, uint32_t d) {
  char oldp[LC_HOST_PATH];
  char newp[LC_HOST_PATH];
  char oldc[LC_HOST_PATH];
  char newc[LC_HOST_PATH];
  (void)cpu;
  (void)c;
  (void)d;
  if (!q_cstr(gold, oldc, sizeof(oldc)) || !q_cstr(gnew, newc, sizeof(newc))) return (uint32_t)-1;
  plat_path(oldc, oldp, sizeof(oldp));
  plat_path(newc, newp, sizeof(newp));
  if (rename(oldp, newp) != 0) {
    lc_errno_set(LC_ENOENT);
    return (uint32_t)-1;
  }
  return 0;
}

/* Darwin 32-bit `struct stat` (verified against the app's own dirent use):
 *   dev 0, mode 4, nlink 6, ino 8 (8 bytes), uid 16, gid 20, rdev 24,
 *   atimespec 32, mtimespec 40, ctimespec 48, birthtimespec 56,
 *   size 64 (8), blocks 72 (8), blksize 80, flags 84, gen 88, spare 92..103.
 * The pre-10.6 104-byte layout kept st_size at 56, so the size is mirrored
 * there (that slot is st_birthtimespec, which we cannot fill anyway). */
#define LC_ST_MODE 4
#define LC_ST_NLINK 6
#define LC_ST_INO 8
#define LC_ST_UID 16
#define LC_ST_GID 20
#define LC_ST_ATIME 32
#define LC_ST_MTIME 40
#define LC_ST_CTIME 48
#define LC_ST_BIRTH 56
#define LC_ST_SIZE 64
#define LC_ST_SIZE_LEGACY 56
#define LC_ST_BLOCKS 72
#define LC_ST_BLKSIZE 80
#define LC_ST_TOTAL 104

#define LC_S_IFMT 0170000
#define LC_S_IFDIR 0040000
#define LC_S_IFREG 0100000

static void lc_stat_timespec(gaddr base, int offset, time_t sec) {
  q_wr32(base + (gaddr)offset, (uint32_t)sec);
  q_wr32(base + (gaddr)offset + 4, 0);
}

static uint32_t lc_stat(Cpu *cpu, uint32_t gpath, uint32_t st, uint32_t c, uint32_t d) {
  char path[LC_HOST_PATH];
  struct stat hs;
  uint8_t zero[LC_ST_TOTAL];
  (void)cpu;
  (void)c;
  (void)d;
  if (!q_ptr(st, LC_ST_TOTAL)) {
    lc_errno_set(LC_EINVAL);
    return (uint32_t)-1;
  }
  memset(zero, 0, sizeof(zero));
  q_write(st, zero, sizeof(zero));
  if (!lc_translate(gpath, path, sizeof(path))) {
    lc_errno_set(LC_EINVAL);
    return (uint32_t)-1;
  }
  if (stat(path, &hs) != 0) {
    lc_errno_set(LC_ENOENT);
    return (uint32_t)-1;
  }
  {
    uint16_t mode = (uint16_t)(((hs.st_mode & S_IFMT) == S_IFDIR) ? (LC_S_IFDIR | 0755)
                                                                : (LC_S_IFREG | 0644));
    uint64_t size = (uint64_t)hs.st_size;
    q_wr32(st + 0, 1); /* st_dev */
    q_wr16(st + LC_ST_MODE, mode);
    q_wr16(st + LC_ST_NLINK, 1);
    q_wr32(st + LC_ST_INO, (uint32_t)hs.st_ino);
    q_wr32(st + LC_ST_INO + 4, 0);
    q_wr32(st + LC_ST_UID, 501);
    q_wr32(st + LC_ST_GID, 501);
    q_wr32(st + LC_ST_ATIME + 4, 0);
    q_wr32(st + LC_ST_CTIME + 4, 0);
    lc_stat_timespec(st, LC_ST_ATIME, hs.st_atime);
    lc_stat_timespec(st, LC_ST_MTIME, hs.st_mtime);
    lc_stat_timespec(st, LC_ST_CTIME, hs.st_ctime);
    lc_stat_timespec(st, LC_ST_BIRTH, hs.st_mtime);
    q_write(st + LC_ST_SIZE, &size, 8);
    q_write(st + LC_ST_SIZE_LEGACY, &size, 8);
    {
      uint64_t blocks = (uint64_t)(hs.st_size / 512 + 1);
      q_write(st + LC_ST_BLOCKS, &blocks, 8);
    }
    q_wr32(st + LC_ST_BLKSIZE, 4096);
  }
  return 0;
}

static uint32_t lc_chdir(Cpu *cpu, uint32_t gpath, uint32_t b, uint32_t c, uint32_t d) {
  char guest[LC_HOST_PATH];
  char host[LC_HOST_PATH];
  struct stat hs;
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (!q_cstr(gpath, guest, sizeof(guest))) return (uint32_t)-1;
  plat_path(guest, host, sizeof(host));
  if (stat(host, &hs) != 0 || (hs.st_mode & S_IFMT) != S_IFDIR) {
    lc_errno_set(LC_ENOENT);
    return (uint32_t)-1;
  }
  if (guest[0] == '/') {
    lc_concat(g_cwd, sizeof(g_cwd), guest, NULL, NULL);
  } else if (strcmp(guest, ".") == 0 || guest[0] == '\0') {
    /* stay where we are */
  } else if (strcmp(guest, "..") == 0) {
    char *slash;
    lc_concat(g_cwd, sizeof(g_cwd), g_cwd, NULL, NULL);
    slash = strrchr(g_cwd, '/');
    if (!slash || slash == g_cwd) lc_concat(g_cwd, sizeof(g_cwd), "/", NULL, NULL);
    else *slash = '\0';
  } else {
    char joined[LC_HOST_PATH * 2];
    size_t l = strlen(g_cwd);
    lc_concat(joined, sizeof(joined), g_cwd, (l && g_cwd[l - 1] == '/') ? "" : "/", guest);
    lc_concat(g_cwd, sizeof(g_cwd), joined, NULL, NULL);
  }
  return 0;
}

static uint32_t lc_getcwd(Cpu *cpu, uint32_t buf, uint32_t size, uint32_t c, uint32_t d) {
  size_t n = strlen(g_cwd) + 1;
  (void)cpu;
  (void)c;
  (void)d;
  if (!size || !q_ptr(buf, size)) {
    lc_errno_set(LC_EINVAL);
    return 0;
  }
  if (n > size) {
    lc_errno_set(34); /* ERANGE */
    return 0;
  }
  memcpy(g2h(g_guest_mem, buf), g_cwd, n);
  return buf;
}

static uint32_t lc_realpath(Cpu *cpu, uint32_t gpath, uint32_t resolved, uint32_t c, uint32_t d) {
  char guest[LC_HOST_PATH];
  char out[LC_HOST_PATH];
  size_t n;
  (void)cpu;
  (void)c;
  (void)d;
  if (!q_cstr(gpath, guest, sizeof(guest))) return 0;
  /* Canonicalise the *guest* path: a host path would not survive the next
   * plat_path() translation. */
  if (guest[0] != '/') lc_concat(out, sizeof(out), g_cwd, strcmp(g_cwd, "/") ? "/" : "", guest);
  else lc_concat(out, sizeof(out), guest, NULL, NULL);
  n = strlen(out) + 1;
  if (!resolved) {
    resolved = gmem_alloc(g_guest_mem, n);
    if (!resolved) return 0;
  }
  if (!q_ptr(resolved, n)) return 0;
  memcpy(g2h(g_guest_mem, resolved), out, n);
  return resolved;
}

/* ------------------------------------------------------------------------- */
/* Directories                                                                */
/* ------------------------------------------------------------------------- */

static LcDirSlot *lc_dir(gaddr handle) {
  uint32_t idx;
  if (!handle || q_rd32(handle) != LC_DIR_MAGIC) return NULL;
  idx = q_rd32(handle + 4);
  if (idx >= LC_MAX_DIRS) return NULL;
  if (!g_dirs[idx].used || g_dirs[idx].handle != handle) return NULL;
  return &g_dirs[idx];
}

static uint32_t lc_opendir(Cpu *cpu, uint32_t gpath, uint32_t b, uint32_t c, uint32_t d) {
  char path[LC_HOST_PATH];
  int i;
  DIR *dir;
  gaddr handle;
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (!lc_translate(gpath, path, sizeof(path))) {
    lc_errno_set(LC_EINVAL);
    return 0;
  }
  dir = opendir(path);
  if (!dir) {
    lc_errno_set(LC_ENOENT);
    return 0;
  }
  for (i = 0; i < LC_MAX_DIRS; i++)
    if (!g_dirs[i].used) break;
  if (i == LC_MAX_DIRS) {
    closedir(dir);
    return 0;
  }
  handle = gmem_alloc(g_guest_mem, 8);
  if (!handle) {
    closedir(dir);
    return 0;
  }
  g_dirs[i].dir = dir;
  g_dirs[i].handle = handle;
  g_dirs[i].used = true;
  snprintf(g_dirs[i].host_path, sizeof(g_dirs[i].host_path), "%s", path);
  g_dirs[i].dirent = gmem_calloc(g_guest_mem, 1, LC_DIRENT_SIZE);
  if (!g_dirs[i].dirent) {
    closedir(dir);
    g_dirs[i].used = false;
    g_dirs[i].dir = NULL;
    return 0;
  }
  q_wr32(handle, LC_DIR_MAGIC);
  q_wr32(handle + 4, (uint32_t)i);
  return handle;
}

static uint32_t lc_readdir(Cpu *cpu, uint32_t handle, uint32_t b, uint32_t c, uint32_t d) {
  LcDirSlot *slot = lc_dir(handle);
  struct dirent *de;
  gaddr buf;
  size_t namelen;
  char full[LC_HOST_PATH * 2];
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (!slot) return 0;
  de = readdir(slot->dir);
  if (!de) return 0;
  buf = slot->dirent;
  namelen = strlen(de->d_name);
  if (namelen > 1023) namelen = 1023;

  /* Darwin 32-bit struct dirent: ino@0, seekoff@8, reclen@16, namlen@18,
   * type@20, name@21 (verified: the app reads d_name as [dirent+0x15]). */
  {
    uint64_t ino = 0;
    uint64_t seekoff = 0;
    uint16_t reclen = (uint16_t)(21 + namelen + 1);
    uint16_t namlen = (uint16_t)namelen;
    uint8_t type = 0;

    snprintf(full, sizeof(full), "%s%s%s", slot->host_path,
             (slot->host_path[0] && slot->host_path[strlen(slot->host_path) - 1] == '/') ? "" : "/",
             de->d_name);
    {
      struct stat hs;
      if (stat(full, &hs) == 0) {
        if ((hs.st_mode & S_IFMT) == S_IFDIR) type = 4;      /* DT_DIR */
        else if ((hs.st_mode & S_IFMT) == S_IFREG) type = 8; /* DT_REG */
        ino = (uint64_t)hs.st_ino;
      }
    }
    q_write(buf + 0, &ino, 8);
    q_write(buf + 8, &seekoff, 8);
    q_write(buf + 16, &reclen, 2);
    q_write(buf + 18, &namlen, 2);
    q_wr8(buf + 20, type);
    q_write(buf + 21, de->d_name, namelen);
    q_wr8(buf + 21 + (gaddr)namelen, 0);
  }
  return buf;
}

static uint32_t lc_closedir(Cpu *cpu, uint32_t handle, uint32_t b, uint32_t c, uint32_t d) {
  LcDirSlot *slot = lc_dir(handle);
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (!slot) return (uint32_t)-1;
  closedir(slot->dir);
  if (slot->dirent) gmem_free(g_guest_mem, slot->dirent);
  slot->dir = NULL;
  slot->dirent = 0;
  slot->handle = 0;
  slot->used = false;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Descriptors, ioctl, signals (best effort)                                  */
/* ------------------------------------------------------------------------- */

static uint32_t lc_write(Cpu *cpu, uint32_t fd, uint32_t buf, uint32_t n, uint32_t d) {
  (void)cpu;
  (void)d;
  if (!n) return 0;
  if (!q_ptr(buf, n)) {
    lc_errno_set(LC_EBADF);
    return (uint32_t)-1;
  }
  if (fd == 1 || fd == 2) {
    plat_write_console((const char *)g2h(g_guest_mem, buf), n);
    return n;
  }
  lc_errno_set(LC_EBADF);
  return (uint32_t)-1;
}

static uint32_t lc_close(Cpu *cpu, uint32_t fd, uint32_t b, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (fd <= 2) return 0; /* never close the host's std streams */
  lc_errno_set(LC_EBADF);
  return (uint32_t)-1;
}

static uint32_t lc_fcntl(Cpu *cpu, uint32_t fd, uint32_t cmd, uint32_t arg, uint32_t d) {
  static bool warned;
  (void)cpu;
  (void)fd;
  (void)cmd;
  (void)arg;
  (void)d;
  if (!warned) {
    warned = true;
    LOGW(TAG, "fcntl(): not supported by the runtime, returning 0");
  }
  return 0;
}

static uint32_t lc_sigaction(Cpu *cpu, uint32_t sig, uint32_t act, uint32_t old, uint32_t d) {
  (void)cpu;
  (void)sig;
  (void)act;
  (void)old;
  (void)d;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Sockets: the game must stay offline, every call fails cleanly              */
/* ------------------------------------------------------------------------- */

#define LC_FAIL_STUB(fn, sym, value)                                                 \
  static uint32_t fn(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) { \
    static bool warned;                                                              \
    (void)cpu;                                                                       \
    (void)a0;                                                                        \
    (void)a1;                                                                        \
    (void)a2;                                                                        \
    (void)a3;                                                                        \
    if (!warned) {                                                                   \
      warned = true;                                                                 \
      LOGW(TAG, "%s: networking is disabled in this runtime", sym);                  \
    }                                                                                \
    return value;                                                                    \
  }

LC_FAIL_STUB(lc_sock_socket, "socket", (uint32_t)-1)
LC_FAIL_STUB(lc_sock_connect, "connect", (uint32_t)-1)
LC_FAIL_STUB(lc_sock_accept, "accept", (uint32_t)-1)
LC_FAIL_STUB(lc_sock_bind, "bind", (uint32_t)-1)
LC_FAIL_STUB(lc_sock_listen, "listen", (uint32_t)-1)
LC_FAIL_STUB(lc_sock_send, "send", (uint32_t)-1)
LC_FAIL_STUB(lc_sock_recv, "recv", (uint32_t)-1)
LC_FAIL_STUB(lc_sock_sendto, "sendto", (uint32_t)-1)
LC_FAIL_STUB(lc_sock_recvfrom, "recvfrom", (uint32_t)-1)
LC_FAIL_STUB(lc_sock_select, "select", (uint32_t)-1)
LC_FAIL_STUB(lc_sock_setsockopt, "setsockopt", (uint32_t)-1)
LC_FAIL_STUB(lc_sock_getsockopt, "getsockopt", (uint32_t)-1)
LC_FAIL_STUB(lc_sock_getsockname, "getsockname", (uint32_t)-1)
LC_FAIL_STUB(lc_sock_ioctl, "ioctl", (uint32_t)-1)
LC_FAIL_STUB(lc_sock_getprotobyname, "getprotobyname", 0)
LC_FAIL_STUB(lc_sock_gethostbyname, "gethostbyname", 0)
LC_FAIL_STUB(lc_sock_inet_addr, "inet_addr", 0xFFFFFFFFu)
LC_FAIL_STUB(lc_sock_inet_aton, "inet_aton", 0)
LC_FAIL_STUB(lc_sock_inet_ntoa, "inet_ntoa", 0)
LC_FAIL_STUB(lc_sock_gethostname, "gethostname", (uint32_t)-1)

/* ------------------------------------------------------------------------- */
/* Time                                                                       */
/* ------------------------------------------------------------------------- */

/**
 * Wall clock with microsecond resolution. The host may not have gettimeofday()
 * (Windows), so the wall clock is anchored once and advanced with the platform
 * monotonic timer: monotonic (frame timing cannot go backwards) and close
 * enough to the real clock for anything the guest does with it.
 */
static uint64_t lc_wall_us(void) {
  static uint64_t base_wall;
  static uint64_t base_mono;
  uint64_t now;
  if (!base_wall) {
    base_wall = (uint64_t)time(NULL) * 1000000ull;
    base_mono = plat_time_us();
  }
  now = plat_time_us();
  return base_wall + (now - base_mono);
}

static uint32_t lc_time(Cpu *cpu, uint32_t out, uint32_t b, uint32_t c, uint32_t d) {
  uint32_t secs = (uint32_t)(lc_wall_us() / 1000000ull);
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (out && q_ptr(out, 4)) q_wr32(out, secs);
  return secs;
}

static uint32_t lc_gettimeofday(Cpu *cpu, uint32_t tv, uint32_t tz, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)c;
  (void)d;
  if (tv) {
    uint64_t us = lc_wall_us();
    if (q_ptr(tv, 8)) {
      q_wr32(tv, (uint32_t)(us / 1000000ull));
      q_wr32(tv + 4, (uint32_t)(us % 1000000ull));
    }
  }
  if (tz && q_ptr(tz, 8)) {
    q_wr32(tz, 0);
    q_wr32(tz + 4, 0);
  }
  return 0;
}

/* Darwin 32-bit struct tm: 9 ints then long tm_gmtoff and char *tm_zone. */
#define LC_TM_SIZE 44

static void lc_tm_to_guest(gaddr out, const struct tm *t) {
  q_wr32(out + 0, (uint32_t)t->tm_sec);
  q_wr32(out + 4, (uint32_t)t->tm_min);
  q_wr32(out + 8, (uint32_t)t->tm_hour);
  q_wr32(out + 12, (uint32_t)t->tm_mday);
  q_wr32(out + 16, (uint32_t)t->tm_mon);
  q_wr32(out + 20, (uint32_t)t->tm_year);
  q_wr32(out + 24, (uint32_t)t->tm_wday);
  q_wr32(out + 28, (uint32_t)t->tm_yday);
  q_wr32(out + 32, (uint32_t)t->tm_isdst);
  q_wr32(out + 36, 0);
  q_wr32(out + 40, 0);
}

static void lc_tm_from_guest(gaddr in, struct tm *t) {
  memset(t, 0, sizeof(*t));
  t->tm_sec = (int)q_rd32(in + 0);
  t->tm_min = (int)q_rd32(in + 4);
  t->tm_hour = (int)q_rd32(in + 8);
  t->tm_mday = (int)q_rd32(in + 12);
  t->tm_mon = (int)q_rd32(in + 16);
  t->tm_year = (int)q_rd32(in + 20);
  t->tm_wday = (int)q_rd32(in + 24);
  t->tm_yday = (int)q_rd32(in + 28);
  t->tm_isdst = (int)q_rd32(in + 32);
}

static uint32_t lc_localtime_r(Cpu *cpu, uint32_t tp, uint32_t outp, uint32_t c, uint32_t d) {
  time_t t;
  struct tm tmv;
  struct tm *res;
  (void)cpu;
  (void)c;
  (void)d;
  if (!q_ptr(outp, LC_TM_SIZE)) return 0;
  t = (time_t)(int32_t)q_rd32(tp);
  res = localtime(&t);
  if (!res) return 0;
  tmv = *res;
  lc_tm_to_guest(outp, &tmv);
  return outp;
}

static uint32_t lc_mktime(Cpu *cpu, uint32_t tmp, uint32_t b, uint32_t c, uint32_t d) {
  struct tm tmv;
  time_t t;
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (!q_ptr(tmp, LC_TM_SIZE)) return (uint32_t)-1;
  lc_tm_from_guest(tmp, &tmv);
  t = mktime(&tmv);
  if (t == (time_t)-1) return (uint32_t)-1;
  lc_tm_to_guest(tmp, &tmv); /* mktime normalizes the struct in place */
  return (uint32_t)t;
}

static uint32_t lc_strftime(Cpu *cpu, uint32_t buf, uint32_t max, uint32_t fmt, uint32_t tmp) {
  char fbuf[512];
  char out[LC_MAX_STR];
  struct tm tmv;
  size_t n;
  (void)cpu;
  if (!max || !q_ptr(buf, max)) return 0;
  if (!q_cstr(fmt, fbuf, sizeof(fbuf))) return 0;
  if (!q_ptr(tmp, LC_TM_SIZE)) return 0;
  lc_tm_from_guest(tmp, &tmv);
  if (max > sizeof(out)) {
    n = strftime(out, sizeof(out), fbuf, &tmv);
  } else {
    n = strftime(out, max, fbuf, &tmv);
  }
  if (!n) return 0;
  if (!q_ptr(buf, n + 1)) return 0;
  memcpy(g2h(g_guest_mem, buf), out, n + 1);
  return (uint32_t)n;
}

static uint32_t lc_nanosleep(Cpu *cpu, uint32_t req, uint32_t rem, uint32_t c, uint32_t d) {
  uint32_t sec = 0, nsec = 0;
  (void)cpu;
  (void)c;
  (void)d;
  if (q_ptr(req, 8)) {
    sec = q_rd32(req);
    nsec = q_rd32(req + 4);
  }
  if (rem && q_ptr(rem, 8)) {
    q_wr32(rem, 0);
    q_wr32(rem + 4, 0);
  }
  if (sec > 3600) sec = 3600; /* never hang the host on a bogus timeout */
  {
    extern double g_iosrt_time_offset;
    extern bool iosrt_fast_time(void);
    double secs = (double)sec + (double)nsec / 1e9;
    if (iosrt_fast_time()) g_iosrt_time_offset += secs;
    else plat_sleep_ms((int)(secs * 1000.0));
  }
  return 0;
}

static uint32_t lc_usleep(Cpu *cpu, uint32_t usec, uint32_t b, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (usec > 3600000000u) usec = 3600000000u;
  {
    extern double g_iosrt_time_offset;
    extern bool iosrt_fast_time(void);
    if (iosrt_fast_time()) g_iosrt_time_offset += (double)usec / 1e6;
    else if (usec >= 1000) plat_sleep_ms((int)(usec / 1000));
  }
  return 0;
}

static uint32_t lc_sched_yield(Cpu *cpu, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
  (void)a;
  (void)b;
  (void)c;
  (void)d;
  if (cpu) hle_thread_yield(cpu);
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Process, environment, misc                                                 */
/* ------------------------------------------------------------------------- */

static uint32_t lc_exit(Cpu *cpu, uint32_t code, uint32_t b, uint32_t c, uint32_t d) {
  (void)b;
  (void)c;
  (void)d;
  LOGI(TAG, "exit(%d)", (int)code);
  hle_exit(cpu, (int)code);
  return 0;
}

static uint32_t lc_assert_rtn(Cpu *cpu, uint32_t func, uint32_t file, uint32_t line, uint32_t expr) {
  char fbuf[256];
  char nbuf[LC_HOST_PATH];
  char ebuf[256];
  q_cstr(func, fbuf, sizeof(fbuf));
  q_cstr(file, nbuf, sizeof(nbuf));
  q_cstr(expr, ebuf, sizeof(ebuf));
  LOGE(TAG, "Assertion failed: %s, function %s, file %s, line %d.", ebuf, fbuf, nbuf, (int)line);
  hle_exit(cpu, 134);
  return 0;
}

/* __cxa_atexit: remember the callback and run it from iosrt_libc_atexit(). */
typedef struct LcAtexit {
  gaddr fn;
  gaddr arg;
} LcAtexit;

static LcAtexit g_atexit[LC_MAX_ATEXIT];
static int g_natexit;

static uint32_t lc_cxa_atexit(Cpu *cpu, uint32_t fn, uint32_t arg, uint32_t dso, uint32_t d) {
  (void)cpu;
  (void)dso;
  (void)d;
  if (!fn) return (uint32_t)-1;
  if (g_natexit >= LC_MAX_ATEXIT) {
    static bool warned;
    if (!warned) {
      warned = true;
      LOGW(TAG, "__cxa_atexit: table full, dropping callback %08x", (unsigned)fn);
    }
    return 0;
  }
  g_atexit[g_natexit].fn = fn;
  g_atexit[g_natexit].arg = arg;
  g_natexit++;
  return 0;
}

void iosrt_libc_atexit(void) {
  Cpu *cpu = g_cpu;
  while (g_natexit > 0) {
    LcAtexit cb = g_atexit[--g_natexit];
    if (cpu && cb.fn) {
      uint32_t args[1];
      args[0] = cb.arg;
      cpu_call(cpu, cb.fn, 1, args);
    }
  }
  for (int i = 0; i < LC_MAX_FILES; i++) {
    if (g_files[i].used && g_files[i].kind == LC_FK_FILE && g_files[i].fp) {
      fclose(g_files[i].fp);
      lc_file_release(&g_files[i]);
    }
  }
  fflush(stdout);
}

/*
 * __cxa_guard_acquire/release guard a function-local static initializer. The
 * first byte of the 64-bit guard is the "already initialized" flag: acquire
 * returns 1 once (run the initializer), release sets the flag so later calls
 * return 0.
 */
static uint32_t lc_guard_acquire(Cpu *cpu, uint32_t guard, uint32_t b, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (!guard || !q_ptr(guard, 1)) return 1;
  return (q_rd8(guard) & 1) ? 0 : 1;
}

static uint32_t lc_guard_release(Cpu *cpu, uint32_t guard, uint32_t b, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (guard && q_ptr(guard, 1)) q_wr8(guard, (uint8_t)(q_rd8(guard) | 1));
  return 0;
}

/* ------------------------------------------------------------------------- */
/* sysctl / uname / Mach host info                                            */
/* ------------------------------------------------------------------------- */

typedef struct LcSysctl {
  const char *name;
  bool is_string;
  const char *text;
  uint32_t number;
} LcSysctl;

static const LcSysctl g_sysctls[] = {
    {"hw.machine", true, "iPad1,1", 0},
    {"hw.model", true, "iPad1,1", 0},
    {"hw.targettype", true, "iPad", 0},
    {"kern.ostype", true, "Darwin", 0},
    {"kern.osrelease", true, "10.3.1", 0},
    {"kern.osversion", true, "7B405", 0},
    {"kern.hostname", true, "zombieinfection", 0},
    {"hw.ncpu", false, NULL, 1},
    {"hw.physicalcpu", false, NULL, 1},
    {"hw.logicalcpu", false, NULL, 1},
    {"hw.physicalcpu_max", false, NULL, 1},
    {"hw.logicalcpu_max", false, NULL, 1},
    {"hw.pagesize", false, NULL, 4096},
    {"hw.pagesize32", false, NULL, 4096},
    {"hw.memsize", false, NULL, 512u * 1024u * 1024u},
    {"hw.cachelinesize", false, NULL, 64},
    {"hw.l1icachesize", false, NULL, 32768},
    {"hw.l1dcachesize", false, NULL, 32768},
    {"hw.l2cachesize", false, NULL, 262144},
    {"hw.cputype", false, NULL, 12},     /* CPU_TYPE_ARM */
    {"hw.cpusubtype", false, NULL, 9},   /* CPU_SUBTYPE_ARM_V7 */
    {"hw.cpu64bit_capable", false, NULL, 0},
    {"hw.vectorunit", false, NULL, 1},
    {"hw.byteorder", false, NULL, 0x12345678u},
    {"hw.optional.neon", false, NULL, 1},
    {"hw.optional.vfp", false, NULL, 1},
    {"hw.busfrequency", false, NULL, 1000000000u},
    {"hw.memsize_usable", false, NULL, 256u * 1024u * 1024u},
    {"kern.maxfiles", false, NULL, 10240},
    {"kern.maxproc", false, NULL, 1024},
    {"kern.argmax", false, NULL, 1048576},
    {"kern.secure_kernel", false, NULL, 0},
    {"security.mac.sandbox.sentinel", false, NULL, 0},
    {"vm.pagesize", false, NULL, 4096},
};

static uint32_t lc_sysctlbyname(Cpu *cpu, uint32_t name, uint32_t oldp, uint32_t oldlenp,
                                uint32_t newp) {
  char nbuf[128];
  const LcSysctl *hit = NULL;
  uint32_t need = 0;
  (void)cpu;
  (void)newp;
  if (!q_cstr(name, nbuf, sizeof(nbuf))) return (uint32_t)-1;
  for (size_t i = 0; i < sizeof(g_sysctls) / sizeof(g_sysctls[0]); i++) {
    if (strcmp(g_sysctls[i].name, nbuf) == 0) {
      hit = &g_sysctls[i];
      break;
    }
  }
  if (!hit) {
    static bool warned;
    if (!warned) {
      warned = true;
      LOGW(TAG, "sysctlbyname(\"%s\"): unknown name, reporting 0", nbuf);
    }
    need = 4;
    if (oldp && q_ptr(oldp, 4)) q_wr32(oldp, 0);
    if (oldlenp && q_ptr(oldlenp, 4)) q_wr32(oldlenp, 4);
    return 0;
  }
  if (hit->is_string) {
    need = (uint32_t)strlen(hit->text) + 1u;
  } else {
    need = 4;
  }
  /* oldp == NULL is the "how big is it" query; a buffer that is too small
   * leaves the caller's memory untouched and reports the required size. */
  if (oldp) {
    uint32_t room = need;
    if (oldlenp) q_get32(oldlenp, &room);
    if (room >= need && q_ptr(oldp, need)) {
      if (hit->is_string) memcpy(g2h(g_guest_mem, oldp), hit->text, need);
      else q_wr32(oldp, hit->number);
    }
  }
  if (oldlenp && q_ptr(oldlenp, 4)) q_wr32(oldlenp, need);
  return 0;
}

#define LC_UTS_LEN 256

static void lc_uts_field(gaddr base, int index, const char *text) {
  char field[LC_UTS_LEN];
  memset(field, 0, sizeof(field));
  snprintf(field, sizeof(field), "%s", text);
  q_write(base + (gaddr)(index * LC_UTS_LEN), field, sizeof(field));
}

static uint32_t lc_uname(Cpu *cpu, uint32_t uts, uint32_t b, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  if (!q_ptr(uts, 5 * LC_UTS_LEN)) return (uint32_t)-1;
  lc_uts_field(uts, 0, "Darwin");
  lc_uts_field(uts, 1, "zombieinfection");
  lc_uts_field(uts, 2, "10.3.1 Darwin Kernel Version 10.3.1: Fri Aug  6 19:30:00 PDT 2010; "
                       "root:xnu-1504.9.26~3/RELEASE_ARM_S5L8930X");
  lc_uts_field(uts, 3, "Darwin Kernel Version 10.3.1");
  lc_uts_field(uts, 4, "arm");
  return 0;
}

static uint32_t lc_host_page_size(Cpu *cpu, uint32_t host, uint32_t outp, uint32_t alt,
                                  uint32_t d) {
  (void)cpu;
  (void)host;
  (void)d;
  if (outp && q_ptr(outp, 4)) q_wr32(outp, 4096);
  else if (alt && q_ptr(alt, 4)) q_wr32(alt, 4096);
  return 0;
}

static uint32_t lc_host_statistics(Cpu *cpu, uint32_t host, uint32_t flavor, uint32_t info,
                                   uint32_t count) {
  uint32_t words = 0;
  uint8_t zero[256];
  (void)cpu;
  (void)host;
  (void)flavor;
  memset(zero, 0, sizeof(zero));
  if (count && q_get32(count, &words)) {
    if (words > sizeof(zero) / 4) words = sizeof(zero) / 4;
  }
  if (words && info && q_ptr(info, (size_t)words * 4)) q_write(info, zero, (size_t)words * 4);
  return 0;
}

static uint32_t lc_mach_host_self(Cpu *cpu, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)a;
  (void)b;
  (void)c;
  (void)d;
  return 1;
}

/* ------------------------------------------------------------------------- */
/* Wide strings (Darwin wchar_t is UTF-32)                                    */
/* ------------------------------------------------------------------------- */

static uint32_t lc_wcslen(Cpu *cpu, uint32_t s, uint32_t b, uint32_t c, uint32_t d) {
  uint32_t n = 0;
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  for (;;) {
    uint32_t cp = 0;
    if (!q_get32(s + n * 4, &cp) || !cp) break;
    n++;
  }
  return n;
}

static uint32_t lc_wcscmp(Cpu *cpu, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
  uint32_t i = 0;
  (void)cpu;
  (void)c;
  (void)d;
  for (;;) {
    uint32_t ca = 0, cb = 0;
    if (!q_get32(a + i * 4, &ca) || !q_get32(b + i * 4, &cb)) return 0;
    if (ca != cb) return ca < cb ? (uint32_t)-1 : 1u;
    if (!ca) return 0;
    i++;
  }
}

static uint32_t lc_wcscpy(Cpu *cpu, uint32_t dst, uint32_t src, uint32_t c, uint32_t d) {
  uint32_t i = 0;
  (void)cpu;
  (void)c;
  (void)d;
  for (;;) {
    uint32_t cp = 0;
    if (!q_get32(src + i * 4, &cp)) return 0;
    if (!q_ptr(dst + i * 4, 4)) return 0;
    q_wr32(dst + i * 4, cp);
    if (!cp) return dst;
    i++;
  }
}

static uint32_t lc_mbstowcs(Cpu *cpu, uint32_t dst, uint32_t src, uint32_t n, uint32_t d) {
  char buf[LC_MAX_STR];
  size_t written = 0, i = 0;
  (void)cpu;
  (void)d;
  if (!q_cstr(src, buf, sizeof(buf))) return (uint32_t)-1;
  while (buf[i]) {
    unsigned char c = (unsigned char)buf[i];
    uint32_t cp;
    size_t extra;
    if (c < 0x80) {
      cp = c;
      extra = 0;
    } else if ((c & 0xE0) == 0xC0) {
      cp = c & 0x1Fu;
      extra = 1;
    } else if ((c & 0xF0) == 0xE0) {
      cp = c & 0x0Fu;
      extra = 2;
    } else if ((c & 0xF8) == 0xF0) {
      cp = c & 0x07u;
      extra = 3;
    } else {
      return (uint32_t)-1;
    }
    i++;
    for (size_t k = 0; k < extra; k++, i++) {
      if (((unsigned char)buf[i] & 0xC0) != 0x80) return (uint32_t)-1;
      cp = (cp << 6) | ((unsigned char)buf[i] & 0x3Fu);
    }
    if (dst && written < n) q_wr32(dst + (gaddr)(written * 4), cp);
    written++;
  }
  if (dst && n > written) q_wr32(dst + (gaddr)(written * 4), 0);
  return (uint32_t)written;
}

static uint32_t lc_swprintf(Cpu *cpu, uint32_t dst, uint32_t n, uint32_t fmt, uint32_t a3) {
  char fbuf[LC_MAX_STR];
  LcArgs args;
  LcBuf out;
  uint32_t room = n; /* Darwin counts wide characters, like C99 */
  size_t i = 0, o = 0;
  (void)fmt;
  if (!q_wcstr(fmt, fbuf, sizeof(fbuf))) return (uint32_t)-1;
  memset(&out, 0, sizeof(out));
  lc_args_regs(&args, cpu, dst, n, fmt, a3, 3);
  lc_format(&args, &out, fbuf, true);
  while (i < out.len && o + 1 < room) {
    unsigned char c = (unsigned char)out.p[i];
    uint32_t cp;
    size_t extra;
    if (c < 0x80) {
      cp = c;
      extra = 0;
    } else if ((c & 0xE0) == 0xC0) {
      cp = c & 0x1Fu;
      extra = 1;
    } else if ((c & 0xF0) == 0xE0) {
      cp = c & 0x0Fu;
      extra = 2;
    } else {
      cp = c & 0x07u;
      extra = 3;
    }
    i++;
    for (size_t k = 0; k < extra && i < out.len; k++, i++)
      cp = (cp << 6) | ((unsigned char)out.p[i] & 0x3Fu);
    q_wr32(dst + (gaddr)(o * 4), cp);
    o++;
  }
  if (dst && room) q_wr32(dst + (gaddr)(o * 4), 0);
  lc_buf_free(&out);
  return (uint32_t)o;
}

static uint32_t lc_swscanf(Cpu *cpu, uint32_t wstr, uint32_t wfmt, uint32_t a2, uint32_t a3) {
  char sbuf[LC_MAX_STR];
  char fbuf[LC_MAX_STR];
  LcArgs args;
  if (!q_wcstr(wstr, sbuf, sizeof(sbuf))) return 0;
  if (!q_wcstr(wfmt, fbuf, sizeof(fbuf))) return 0;
  lc_args_regs(&args, cpu, wstr, wfmt, a2, a3, 2);
  return (uint32_t)lc_scan(sbuf, fbuf, &args);
}

/* ------------------------------------------------------------------------- */
/* Random numbers                                                             */
/* ------------------------------------------------------------------------- */

/* Darwin's rand()/srand() are the FreeBSD LCG:
 *     next = next * 1103515245 + 12345;  return (next / 65536) % 32768;
 * The host C library uses a different generator, and guest code that relies on
 * deterministic output (obfuscated data tables, key schedules) would diverge. */
static uint32_t g_darwin_rand_next = 1;

static uint32_t lc_rand(Cpu *cpu, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)a;
  (void)b;
  (void)c;
  (void)d;
  g_darwin_rand_next = g_darwin_rand_next * 1103515245u + 12345u;
  return (g_darwin_rand_next >> 16) & 0x7FFFu;
}

static uint32_t lc_srand(Cpu *cpu, uint32_t seed, uint32_t b, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)b;
  (void)c;
  (void)d;
  g_darwin_rand_next = seed;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Math                                                                       */
/* ------------------------------------------------------------------------- */

static double lc_bits_to_double(uint32_t lo, uint32_t hi) {
  uint64_t bits = (uint64_t)lo | ((uint64_t)hi << 32);
  double d;
  memcpy(&d, &bits, sizeof(d));
  return d;
}

static uint32_t lc_double_result(Cpu *cpu, double value) {
  uint64_t bits;
  memcpy(&bits, &value, sizeof(bits));
  cpu_set_result64(cpu, bits);
  return (uint32_t)bits;
}

static float lc_bits_to_float(uint32_t bits) {
  float f;
  memcpy(&f, &bits, sizeof(f));
  return f;
}

static uint32_t lc_float_result(float value) {
  uint32_t bits;
  memcpy(&bits, &value, sizeof(bits));
  return bits;
}

#define LC_MATH_D(fn)                                                              \
  static uint32_t lc_##fn(Cpu *cpu, uint32_t lo, uint32_t hi, uint32_t c, uint32_t d) { \
    (void)c;                                                                       \
    (void)d;                                                                       \
    return lc_double_result(cpu, fn(lc_bits_to_double(lo, hi)));                    \
  }

#define LC_MATH_F(fn)                                                              \
  static uint32_t lc_##fn(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) { \
    (void)cpu;                                                                     \
    (void)a1;                                                                      \
    (void)a2;                                                                      \
    (void)a3;                                                                      \
    return lc_float_result(fn(lc_bits_to_float(a0)));                               \
  }

LC_MATH_F(acosf)
LC_MATH_F(asinf)
LC_MATH_F(atanf)
LC_MATH_F(ceilf)
LC_MATH_F(floorf)
LC_MATH_F(cosf)
LC_MATH_F(sinf)
LC_MATH_F(tanf)
LC_MATH_F(sqrtf)
LC_MATH_D(acos)
LC_MATH_D(asin)
LC_MATH_D(atan)
LC_MATH_D(cos)
LC_MATH_D(sin)
LC_MATH_D(tan)
LC_MATH_D(sqrt)

static uint32_t lc_atan2(Cpu *cpu, uint32_t ylo, uint32_t yhi, uint32_t xlo, uint32_t xhi) {
  /* atan2(y, x): y in r0:r1, x in r2:r3. */
  return lc_double_result(cpu, atan2(lc_bits_to_double(ylo, yhi), lc_bits_to_double(xlo, xhi)));
}

static uint32_t lc_atan2f(Cpu *cpu, uint32_t y, uint32_t x, uint32_t b, uint32_t c) {
  (void)b;
  (void)c;
  return lc_float_result(atan2f(lc_bits_to_float(y), lc_bits_to_float(x)));
}

static uint32_t lc_pow(Cpu *cpu, uint32_t xlo, uint32_t xhi, uint32_t ylo, uint32_t yhi) {
  return lc_double_result(cpu, pow(lc_bits_to_double(xlo, xhi), lc_bits_to_double(ylo, yhi)));
}

static uint32_t lc_fmod(Cpu *cpu, uint32_t xlo, uint32_t xhi, uint32_t ylo, uint32_t yhi) {
  return lc_double_result(cpu, fmod(lc_bits_to_double(xlo, xhi), lc_bits_to_double(ylo, yhi)));
}

static uint32_t lc_fmodf(Cpu *cpu, uint32_t x, uint32_t y, uint32_t b, uint32_t c) {
  (void)b;
  (void)c;
  return lc_float_result(fmodf(lc_bits_to_float(x), lc_bits_to_float(y)));
}

/* ------------------------------------------------------------------------- */
/* CommonCrypto: CC_MD5                                                       */
/* ------------------------------------------------------------------------- */

static uint32_t lc_rotl32(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

static void lc_md5_block(uint32_t state[4], const uint8_t block[64]) {
  static const uint32_t k[64] = {
      0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u,
      0xfd469501u, 0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u,
      0xa679438eu, 0x49b40821u, 0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du,
      0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u, 0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
      0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au, 0xfffa3942u, 0x8771f681u, 0x6d9d6122u,
      0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u, 0x289b7ec6u, 0xeaa127fau,
      0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u, 0xf4292244u,
      0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
      0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu,
      0xeb86d391u};
  static const uint8_t s[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                                5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
  uint32_t x[16];
  uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
  for (int i = 0; i < 16; i++) {
    x[i] = (uint32_t)block[i * 4] | ((uint32_t)block[i * 4 + 1] << 8) |
           ((uint32_t)block[i * 4 + 2] << 16) | ((uint32_t)block[i * 4 + 3] << 24);
  }
  for (int i = 0; i < 64; i++) {
    uint32_t f;
    int g;
    if (i < 16) {
      f = (b & c) | (~b & d);
      g = i;
    } else if (i < 32) {
      f = (d & b) | (~d & c);
      g = (5 * i + 1) & 15;
    } else if (i < 48) {
      f = b ^ c ^ d;
      g = (3 * i + 5) & 15;
    } else {
      f = c ^ (b | ~d);
      g = (7 * i) & 15;
    }
    {
      uint32_t tmp = d;
      d = c;
      c = b;
      b = b + lc_rotl32(a + f + k[i] + x[g], s[i]);
      a = tmp;
    }
  }
  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
}

static void lc_md5(const uint8_t *data, size_t len, uint8_t out[16]) {
  uint32_t state[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
  uint8_t tail[128];
  size_t full = len / 64, rest = len % 64, tail_len;
  for (size_t i = 0; i < full; i++) lc_md5_block(state, data + i * 64);
  memset(tail, 0, sizeof(tail));
  if (rest) memcpy(tail, data + full * 64, rest);
  tail[rest] = 0x80;
  tail_len = (rest < 56) ? 64 : 128;
  {
    uint64_t bits = (uint64_t)len * 8u;
    for (int i = 0; i < 8; i++) tail[tail_len - 8 + i] = (uint8_t)(bits >> (8 * i));
  }
  for (size_t i = 0; i < tail_len; i += 64) lc_md5_block(state, tail + i);
  for (int i = 0; i < 4; i++) {
    out[i * 4 + 0] = (uint8_t)(state[i]);
    out[i * 4 + 1] = (uint8_t)(state[i] >> 8);
    out[i * 4 + 2] = (uint8_t)(state[i] >> 16);
    out[i * 4 + 3] = (uint8_t)(state[i] >> 24);
  }
}

static uint32_t lc_cc_md5(Cpu *cpu, uint32_t data, uint32_t len, uint32_t md, uint32_t d) {
  uint8_t digest[16];
  (void)cpu;
  (void)d;
  if (!md || !q_ptr(md, 16)) return 0;
  if (len && !q_ptr(data, len)) return 0;
  lc_md5(len ? (const uint8_t *)g2h(g_guest_mem, data) : (const uint8_t *)"", len, digest);
  q_write(md, digest, sizeof(digest));
  return md;
}

/* ------------------------------------------------------------------------- */
/* pthreads (cooperative runtime: run the entry point synchronously)          */
/* ------------------------------------------------------------------------- */

static uint32_t lc_pthread_create(Cpu *cpu, uint32_t thread_out, uint32_t attr, uint32_t start,
                                  uint32_t arg) {
  uint32_t args[1];
  (void)attr;
  if (thread_out && q_ptr(thread_out, 4)) q_wr32(thread_out, 1);
  if (!start) return (uint32_t)-1;
  args[0] = arg;
  cpu_call(cpu, start, 1, args);
  return 0;
}

static uint32_t lc_pthread_simple(Cpu *cpu, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
  (void)cpu;
  (void)a;
  (void)b;
  (void)c;
  (void)d;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Registration                                                               */
/* ------------------------------------------------------------------------- */

void iosrt_register_libc(void) {
  /* Data: __stdoutp is a guest word holding an opaque FILE* for stdout. */
  lc_streams_init();
  if (g_stdout_slot) hle_register_data("___stdoutp", g_stdout_slot);
  else LOGW(TAG, "__stdoutp: guest memory is not ready, stdout handle unavailable");

  /* Memory. */
  hle_register("malloc", lc_malloc);
  hle_register("calloc", lc_calloc);
  hle_register("realloc", lc_realloc);
  hle_register("free", lc_free);
  hle_register("bzero", lc_bzero);

  /* Strings and raw memory. */
  hle_register("memcpy", lc_memcpy);
  hle_register("__ZNKSt6vectorIP6CSoundSaIS1_EE4sizeEv", lc_vector_size);
  hle_register("__ZNKSt6vectorIiSaIiEE4sizeEv", lc_vector_size);
  hle_register("memmove", lc_memmove);
  hle_register("memset", lc_memset);
  hle_register("memcmp", lc_memcmp);
  hle_register("strlen", lc_strlen);
  hle_register("strcmp", lc_strcmp);
  hle_register("strncmp", lc_strncmp);
  hle_register("strcasecmp", lc_strcasecmp);
  hle_register("strncasecmp", lc_strncasecmp);
  hle_register("strcpy", lc_strcpy);
  hle_register("strncpy", lc_strncpy);
  hle_register("strcat", lc_strcat);
  hle_register("strchr", lc_strchr);
  hle_register("strrchr", lc_strrchr);
  hle_register("strstr", lc_strstr);
  hle_register("strcspn", lc_strcspn);
  hle_register("strlcpy", lc_strlcpy);
  hle_register("strtok", lc_strtok);
  hle_register("strtol", lc_strtol);
  hle_register("atoi", lc_atoi);
  hle_register("atol", lc_atol);
  hle_register("atof", lc_atof);
  hle_register("___tolower", lc_tolower);
  hle_register("___error", lc_error);

  /* Formatted output. */
  hle_register("printf", lc_printf);
  hle_register("fprintf", lc_fprintf);
  hle_register("sprintf", lc_sprintf);
  hle_register("snprintf", lc_snprintf);
  hle_register("vfprintf", lc_vfprintf);
  hle_register("vsprintf", lc_vsprintf);
  hle_register("vsnprintf", lc_vsnprintf);
  hle_register("puts", lc_puts);
  hle_register("putchar", lc_putchar);

  /* stdio and files. */
  hle_register("fopen", lc_fopen);
  hle_register("fclose", lc_fclose);
  hle_register("fread", lc_fread);
  hle_register("fwrite", lc_fwrite);
  hle_register("fseek", lc_fseek);
  hle_register("ftell", lc_ftell);
  hle_register("fgets", lc_fgets);
  hle_register("sscanf", lc_sscanf);
  hle_register("remove", lc_remove);
  hle_register("rename", lc_rename);
  hle_register("stat", lc_stat);
  hle_register("chdir", lc_chdir);
  hle_register("getcwd", lc_getcwd);
  hle_register("realpath$DARWIN_EXTSN", lc_realpath);
  hle_register("opendir", lc_opendir);
  hle_register("readdir", lc_readdir);
  hle_register("closedir", lc_closedir);
  hle_register("write", lc_write);
  hle_register("close", lc_close);
  hle_register("fcntl", lc_fcntl);
  hle_register("sigaction", lc_sigaction);

  /* Sockets: always offline. */
  hle_register("socket", lc_sock_socket);
  hle_register("connect", lc_sock_connect);
  hle_register("accept", lc_sock_accept);
  hle_register("bind", lc_sock_bind);
  hle_register("listen", lc_sock_listen);
  hle_register("send", lc_sock_send);
  hle_register("recv", lc_sock_recv);
  hle_register("sendto", lc_sock_sendto);
  hle_register("recvfrom", lc_sock_recvfrom);
  hle_register("select", lc_sock_select);
  hle_register("setsockopt", lc_sock_setsockopt);
  hle_register("getsockopt", lc_sock_getsockopt);
  hle_register("getsockname", lc_sock_getsockname);
  hle_register("ioctl", lc_sock_ioctl);
  hle_register("getprotobyname", lc_sock_getprotobyname);
  hle_register("gethostbyname", lc_sock_gethostbyname);
  hle_register("inet_addr", lc_sock_inet_addr);
  hle_register("inet_aton", lc_sock_inet_aton);
  hle_register("inet_ntoa", lc_sock_inet_ntoa);
  hle_register("gethostname", lc_sock_gethostname);

  /* Time. */
  hle_register("time", lc_time);
  hle_register("gettimeofday", lc_gettimeofday);
  hle_register("localtime_r", lc_localtime_r);
  hle_register("mktime", lc_mktime);
  hle_register("strftime", lc_strftime);
  hle_register("nanosleep", lc_nanosleep);
  hle_register("usleep", lc_usleep);
  hle_register("sched_yield", lc_sched_yield);

  /* Process / runtime. */
  hle_register("exit", lc_exit);
  hle_register("_exit", lc_exit);
  hle_register("___assert_rtn", lc_assert_rtn);
  hle_register("___cxa_atexit", lc_cxa_atexit);
  hle_register("___cxa_guard_acquire", lc_guard_acquire);
  hle_register("___cxa_guard_release", lc_guard_release);
  hle_register("sysctlbyname", lc_sysctlbyname);
  hle_register("uname", lc_uname);
  hle_register("host_page_size", lc_host_page_size);
  hle_register("host_statistics", lc_host_statistics);
  hle_register("mach_host_self", lc_mach_host_self);
  hle_register("rand", lc_rand);
  hle_register("srand", lc_srand);
  hle_register("pthread_create", lc_pthread_create);
  hle_register("pthread_cancel", lc_pthread_simple);
  hle_register("pthread_testcancel", lc_pthread_simple);
  hle_register("pthread_setcanceltype", lc_pthread_simple);

  /* Wide strings. */
  hle_register("mbstowcs", lc_mbstowcs);
  hle_register("wcscmp", lc_wcscmp);
  hle_register("wcscpy", lc_wcscpy);
  hle_register("wcslen", lc_wcslen);
  hle_register("swprintf", lc_swprintf);
  hle_register("swscanf", lc_swscanf);

  /* Math. */
  hle_register("acos", lc_acos);
  hle_register("acosf", lc_acosf);
  hle_register("asin", lc_asin);
  hle_register("asinf", lc_asinf);
  hle_register("atan", lc_atan);
  hle_register("atanf", lc_atanf);
  hle_register("atan2", lc_atan2);
  hle_register("atan2f", lc_atan2f);
  hle_register("ceilf", lc_ceilf);
  hle_register("floorf", lc_floorf);
  hle_register("cos", lc_cos);
  hle_register("cosf", lc_cosf);
  hle_register("sin", lc_sin);
  hle_register("sinf", lc_sinf);
  hle_register("tan", lc_tan);
  hle_register("tanf", lc_tanf);
  hle_register("pow", lc_pow);
  hle_register("fmod", lc_fmod);
  hle_register("fmodf", lc_fmodf);
  hle_register("sqrt", lc_sqrt);
  hle_register("sqrtf", lc_sqrtf);

  /* Crypto. */
  hle_register("CC_MD5", lc_cc_md5);

  LOGI(TAG, "libSystem HLE registered (%d imports)", hle_count());
}

