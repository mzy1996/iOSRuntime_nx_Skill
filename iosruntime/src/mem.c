/**
 * @file mem.c
 * @brief Guest address space and guest heap allocator.
 *
 * The guest address space is a single host allocation ("arena"); guest address
 * A is valid when A < arena_size and maps to arena[A]. Guest pointers therefore
 * stay 32-bit while the host sees ordinary pointers, which keeps the interpreter
 * fast and the HLE layer simple.
 *
 * The guest heap uses a boundary-tagged allocator with size-class free lists:
 * sixteen exact-size bins for blocks up to 256 bytes (the common case for game
 * objects) and a first-fit list for larger blocks. Free blocks coalesce with
 * their neighbours, and both allocation and free are O(1) for small sizes.
 *
 * Block layout (8-byte aligned, header is 8 bytes):
 *   +0  uint32 size_flags : block size in bytes (multiple of 8) | FREE
 *   +4  uint32 prev_size  : size of the previous block (0 for the first block)
 *   +8  payload
 */
#include "iosrt/mem.h"
#include "iosrt/log.h"

#include <stdlib.h>
#include <string.h>

#define TAG "mem"

#define BLK_FREE 1u
#define HDR_SIZE 8u
#define MIN_BLOCK 16u
#define ALIGN8(x) (((x) + 7u) & ~7u)

#define SMALL_BIN_COUNT 16   /* 16..256 bytes, step 16 */
#define SMALL_STEP 16u
#define LARGE_BIN_COUNT 24   /* 512B .. 8GB, doubling */
#define BIN_COUNT (SMALL_BIN_COUNT + LARGE_BIN_COUNT)

typedef struct Block {
  uint32_t size_flags;
  uint32_t prev_size;
} Block;

typedef struct AllocState {
  uint8_t *heap;        /* first byte of the managed window (host) */
  size_t heap_size;
  gaddr base;           /* guest address of `heap` */
  /* Singly-linked free lists (offsets from `heap`, 0 = end). */
  uint32_t bins[BIN_COUNT];
  size_t used;
  size_t peak;
} AllocState;

static inline uint32_t blk_size(const Block *b) { return b->size_flags & ~7u; }
static inline bool blk_free(const Block *b) { return (b->size_flags & BLK_FREE) != 0; }
static inline void blk_set(Block *b, uint32_t size, bool free) {
  b->size_flags = size | (free ? BLK_FREE : 0u);
}
static inline uint8_t *blk_mem(Block *b) { return (uint8_t *)b; }
static inline Block *blk_at(AllocState *as, uint32_t off) { return (Block *)(as->heap + off); }
static inline uint32_t blk_off(AllocState *as, Block *b) { return (uint32_t)(blk_mem(b) - as->heap); }
static inline Block *blk_next(AllocState *as, Block *b) {
  uint32_t off = blk_off(as, b) + blk_size(b);
  if (off >= as->heap_size) return NULL;
  return blk_at(as, off);
}
static inline Block *blk_prev(AllocState *as, Block *b) {
  if (b->prev_size == 0 || b->prev_size > blk_off(as, b)) return NULL;
  return blk_at(as, blk_off(as, b) - b->prev_size);
}
static inline void *blk_payload(Block *b) { return (uint8_t *)b + HDR_SIZE; }
static inline Block *payload_blk(void *p) { return (Block *)((uint8_t *)p - HDR_SIZE); }

static int bin_for(uint32_t size) {
  if (size <= SMALL_BIN_COUNT * SMALL_STEP) {
    int idx = (int)((size + SMALL_STEP - 1) / SMALL_STEP) - 1;
    return idx < 0 ? 0 : idx;
  }
  uint32_t s = size >> 9; /* 512-byte units */
  int lg = 0;
  while (s > 1) { s >>= 1; lg++; }
  int idx = SMALL_BIN_COUNT + lg;
  return idx >= BIN_COUNT ? BIN_COUNT - 1 : idx;
}

static void list_push(AllocState *as, Block *b) {
  int bin = bin_for(blk_size(b));
  /* Store the next link in the block's payload. Offsets are biased by one so
   * that offset 0 (the first block of the heap) is not the end-of-list marker. */
  *(uint32_t *)blk_payload(b) = as->bins[bin];
  as->bins[bin] = blk_off(as, b) + 1;
}

static void list_remove(AllocState *as, Block *b) {
  int bin = bin_for(blk_size(b));
  uint32_t off1 = blk_off(as, b) + 1;
  uint32_t *link = &as->bins[bin];
  while (*link) {
    if (*link == off1) {
      *link = *(uint32_t *)blk_payload(b);
      return;
    }
    link = (uint32_t *)blk_payload(blk_at(as, *link - 1));
  }
  LOGE(TAG, "free-list corruption at %08x", off1 - 1);
}

/* Split `b` so that the first part is `size` bytes. Returns the remainder. */
static Block *split(AllocState *as, Block *b, uint32_t size) {
  uint32_t old = blk_size(b);
  if (old - size < MIN_BLOCK) return NULL;
  Block *rest = (Block *)((uint8_t *)b + size);
  blk_set(rest, old - size, true);
  rest->prev_size = size;
  Block *nxt = blk_next(as, rest);
  if (nxt) nxt->prev_size = old - size;
  blk_set(b, size, false);
  list_push(as, rest);
  return rest;
}

static Block *find_block(AllocState *as, uint32_t need) {
  int start = bin_for(need);
  for (int bin = start; bin < BIN_COUNT; bin++) {
    uint32_t off1 = as->bins[bin];
    while (off1) {
      Block *b = blk_at(as, off1 - 1);
      if (blk_size(b) >= need) return b;
      off1 = *(uint32_t *)blk_payload(b);
    }
  }
  return NULL;
}

gaddr gmem_alloc(GuestMem *m, size_t size) {
  if (!m->alloc_state) return 0;
  AllocState *as = (AllocState *)m->alloc_state;
  uint32_t need = (uint32_t)ALIGN8(size + HDR_SIZE);
  if (need < MIN_BLOCK) need = MIN_BLOCK;
  if (need > as->heap_size) {
    LOGW(TAG, "guest allocation of %zu bytes exceeds heap (%zu)", size, as->heap_size);
    return 0;
  }
  Block *b = find_block(as, need);
  if (!b) return 0;
  list_remove(as, b);
  if (blk_size(b) - need >= MIN_BLOCK) {
    split(as, b, need);
  } else {
    blk_set(b, blk_size(b), false);
    Block *nxt = blk_next(as, b);
    (void)nxt;
  }
  as->used += blk_size(b);
  if (as->used > as->peak) as->peak = as->used;
  m->heap_used = as->used;
  m->heap_peak = as->peak;
  return as->base + blk_off(as, b) + HDR_SIZE;
}

gaddr gmem_calloc(GuestMem *m, size_t count, size_t size) {
  if (size && count > (size_t)-1 / size) return 0;
  size_t total = count * size;
  gaddr p = gmem_alloc(m, total);
  if (p) memset(g2h(m, p), 0, total);
  return p;
}

void gmem_free(GuestMem *m, gaddr ptr) {
  if (!ptr || !m->alloc_state) return;
  AllocState *as = (AllocState *)m->alloc_state;
  if (ptr < as->base || ptr >= as->base + as->heap_size) {
    LOGE(TAG, "free of out-of-heap pointer %08x", ptr);
    return;
  }
  Block *b = payload_blk(as->heap + (ptr - as->base));
  if (blk_free(b) || blk_size(b) < MIN_BLOCK || blk_size(b) > as->heap_size) {
    LOGE(TAG, "free of invalid block %08x (size %u)", ptr, blk_size(b));
    return;
  }
  as->used -= blk_size(b);
  uint32_t total = blk_size(b);
  Block *prv = blk_prev(as, b);
  if (prv && blk_free(prv)) {
    list_remove(as, prv);
    total += blk_size(prv);
    b = prv;
  }
  Block *nxt = (Block *)((uint8_t *)b + total);
  if ((uint8_t *)nxt < as->heap + as->heap_size && blk_free(nxt)) {
    list_remove(as, nxt);
    total += blk_size(nxt);
  }
  blk_set(b, total, true);
  Block *after = blk_next(as, b);
  if (after) after->prev_size = total;
  list_push(as, b);
  m->heap_used = as->used;
}

size_t gmem_usable_size(GuestMem *m, gaddr ptr) {
  if (!ptr || !m->alloc_state) return 0;
  AllocState *as = (AllocState *)m->alloc_state;
  if (ptr < as->base || ptr >= as->base + as->heap_size) return 0;
  Block *b = payload_blk(as->heap + (ptr - as->base));
  return blk_size(b) - HDR_SIZE;
}

gaddr gmem_realloc(GuestMem *m, gaddr ptr, size_t size) {
  if (!ptr) return gmem_alloc(m, size);
  if (size == 0) { gmem_free(m, ptr); return 0; }
  size_t have = gmem_usable_size(m, ptr);
  if (have >= size) return ptr;
  gaddr np = gmem_alloc(m, size);
  if (!np) return 0;
  memcpy(g2h(m, np), g2h(m, ptr), have);
  gmem_free(m, ptr);
  return np;
}

gaddr gmem_strdup(GuestMem *m, const char *s) {
  size_t n = strlen(s) + 1;
  gaddr p = gmem_alloc(m, n);
  if (p) memcpy(g2h(m, p), s, n);
  return p;
}

char *gmem_cstr(const GuestMem *m, gaddr addr, char *buf, size_t bufsize) {
  if (!buf || !bufsize) return NULL;
  size_t i = 0;
  for (; i + 1 < bufsize; i++) {
    if (!gmem_valid(m, addr + (gaddr)i, 1)) break;
    char c = (char)m->arena[addr + i];
    buf[i] = c;
    if (!c) return buf;
  }
  buf[i] = 0;
  return buf;
}

size_t gmem_strlen(const GuestMem *m, gaddr addr, size_t maxlen) {
  size_t i = 0;
  for (; i < maxlen; i++) {
    if (!gmem_valid(m, addr + (gaddr)i, 1)) break;
    if (m->arena[addr + i] == 0) break;
  }
  return i;
}

bool gmem_write(GuestMem *m, gaddr addr, const void *src, size_t len) {
  if (!gmem_valid(m, addr, len)) return false;
  memcpy(m->arena + addr, src, len);
  return true;
}

bool gmem_read(const GuestMem *m, gaddr addr, void *dst, size_t len) {
  if (!gmem_valid(m, addr, len)) return false;
  memcpy(dst, m->arena + addr, len);
  return true;
}

void gmem_zero(GuestMem *m, gaddr addr, size_t len) {
  if (!gmem_valid(m, addr, len)) return;
  memset(m->arena + addr, 0, len);
}

bool gmem_init(GuestMem *m, uint32_t requested_size) {
  memset(m, 0, sizeof(*m));
  if (requested_size < GUEST_ARENA_MIN) requested_size = GUEST_ARENA_MIN;
  requested_size = (uint32_t)ALIGN8((size_t)requested_size);
  uint8_t *arena = (uint8_t *)calloc(1, requested_size);
  if (!arena) {
    LOGE(TAG, "cannot reserve %u MiB of guest address space", requested_size >> 20);
    return false;
  }
  m->arena = arena;
  m->size = requested_size;
  m->heap_base = GUEST_HEAP_BASE;
  m->stack_top = requested_size - (GUEST_STACK_SIZE + 0x10000u);
  if (m->stack_top <= m->heap_base + (8u << 20)) {
    LOGE(TAG, "arena too small (%u MiB)", requested_size >> 20);
    free(arena);
    memset(m, 0, sizeof(*m));
    return false;
  }
  m->heap = arena + m->heap_base;
  m->heap_size = m->stack_top - m->heap_base;
  AllocState *as = (AllocState *)calloc(1, sizeof(AllocState));
  if (!as) {
    free(arena);
    memset(m, 0, sizeof(*m));
    return false;
  }
  as->heap = m->heap;
  as->heap_size = m->heap_size;
  as->base = m->heap_base;
  Block *first = (Block *)as->heap;
  blk_set(first, (uint32_t)as->heap_size, true);
  first->prev_size = 0;
  list_push(as, first);
  m->alloc_state = as;
  m->heap_limit = m->heap_size;
  LOGI(TAG, "guest arena: %u MiB (%08x-%08x), heap %08x-%08x, stack top %08x",
       requested_size >> 20, 0, requested_size, m->heap_base, m->stack_top, m->stack_top);
  return true;
}

void gmem_shutdown(GuestMem *m) {
  if (m->alloc_state) {
    AllocState *as = (AllocState *)m->alloc_state;
    LOGI(TAG, "guest heap: %zu KiB used, peak %zu KiB of %zu KiB",
         as->used >> 10, as->peak >> 10, as->heap_size >> 10);
    free(as);
  }
  free(m->arena);
  memset(m, 0, sizeof(*m));
}
