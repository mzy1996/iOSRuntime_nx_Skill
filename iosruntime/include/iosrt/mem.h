/**
 * @file mem.h
 * @brief Guest address space and guest heap.
 *
 * The guest address space is one host allocation ("arena") of `size` bytes.
 * Guest address A maps to `arena + A` for A < size; every other address is
 * invalid and trapped by the CPU/loader. This keeps 32-bit guest pointers
 * valid without a page table while still allowing very fast access.
 */
#ifndef IOSRT_MEM_H
#define IOSRT_MEM_H

#include <stddef.h>
#include <stdint.h>
#include "iosrt/iosrt.h"

typedef struct GuestMem {
  uint8_t *arena;     /**< Host base of the guest address space. */
  size_t size;        /**< Backed bytes (guest addresses below this exist). */
  size_t heap_used;   /**< Current guest heap bytes in use. */
  size_t heap_peak;   /**< Peak guest heap usage. */
  size_t heap_limit;  /**< Allocator hard limit (stack guard subtracted). */
  gaddr heap_base;    /**< First heap address. */
  gaddr stack_top;    /**< Guest initial SP (exclusive bottom of stack area). */
  uint8_t *heap;      /**< Host pointer of the heap window (arena + heap_base). */
  size_t heap_size;   /**< Bytes managed by the guest allocator. */
  void *alloc_state;  /**< Internal allocator state. */
} GuestMem;

/** Reserve and zero the guest arena. Returns false on allocation failure. */
bool gmem_init(GuestMem *m, uint32_t requested_size);
/** Release the arena. */
void gmem_shutdown(GuestMem *m);

/** Guest address -> host pointer. NULL when `a` is outside the arena. */
static inline void *g2h(const GuestMem *m, gaddr a) {
  return (a < m->size) ? (void *)(m->arena + a) : NULL;
}
/** Host pointer inside the arena -> guest address (0 when outside). */
static inline gaddr h2g(const GuestMem *m, const void *p) {
  const uint8_t *b = (const uint8_t *)p;
  if (b < m->arena || b >= m->arena + m->size) return 0;
  return (gaddr)(b - m->arena);
}
/** True when [addr, addr+len) is inside the arena. */
static inline bool gmem_valid(const GuestMem *m, gaddr addr, size_t len) {
  return len <= m->size && addr <= m->size && len <= (size_t)(m->size - addr);
}

/** Zero `len` bytes of guest memory (no-op when out of range). */
void gmem_zero(GuestMem *m, gaddr addr, size_t len);
/** Copy host -> guest, returns false when the destination is out of range. */
bool gmem_write(GuestMem *m, gaddr addr, const void *src, size_t len);
/** Copy guest -> host, returns false when the source is out of range. */
bool gmem_read(const GuestMem *m, gaddr addr, void *dst, size_t len);

/**
 * Guest heap allocator (TLSF-style segregated fit, 8-byte alignment).
 * Returns 0 when out of memory. `gmem_free(NULL)` is a no-op.
 * `gmem_usable_size` returns the requested size rounded up, i.e. the number of
 * bytes the caller may use.
 */
gaddr gmem_alloc(GuestMem *m, size_t size);
gaddr gmem_calloc(GuestMem *m, size_t count, size_t size);
gaddr gmem_realloc(GuestMem *m, gaddr ptr, size_t size);
void gmem_free(GuestMem *m, gaddr ptr);
size_t gmem_usable_size(GuestMem *m, gaddr ptr);
/** Allocate a guest copy of a host C string. */
gaddr gmem_strdup(GuestMem *m, const char *s);
/** Read a NUL-terminated guest C string into `buf`; returns buf or NULL. */
char *gmem_cstr(const GuestMem *m, gaddr addr, char *buf, size_t bufsize);
/** Length of a guest C string, capped at `maxlen` (returns maxlen if unterminated). */
size_t gmem_strlen(const GuestMem *m, gaddr addr, size_t maxlen);

#endif /* IOSRT_MEM_H */
