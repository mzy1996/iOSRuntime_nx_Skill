/**
 * @file cpu_internal.h
 * @brief Shared internals of the ARMv7 interpreter (cpu_arm.c, cpu_vfp.c,
 *        cpu_thumb.c).
 */
#ifndef IOSRT_CPU_INTERNAL_H
#define IOSRT_CPU_INTERNAL_H

#include "iosrt/cpu.h"
#include "iosrt/mem.h"
#include "iosrt/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern GuestMem *g_guest_mem;

#define FAULT_FMT "pc=%08x insn=%08x %s"

/* ---- register and flag helpers ---- */

static inline uint32_t *R(Cpu *c, int n) { return &c->r[n & 15]; }

static inline void set_nz(Cpu *c, uint32_t v) {
  c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z)) | (v & 0x80000000u) | (v == 0 ? CPSR_Z : 0);
}
static inline void set_nzc(Cpu *c, uint32_t v, int carry) {
  c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | (v & 0x80000000u) |
            (v == 0 ? CPSR_Z : 0) | (carry ? CPSR_C : 0);
}
static inline void set_nzcv(Cpu *c, uint32_t v, int carry, int overflow) {
  c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z | CPSR_C | CPSR_V)) | (v & 0x80000000u) |
            (v == 0 ? CPSR_Z : 0) | (carry ? CPSR_C : 0) | (overflow ? CPSR_V : 0);
}
static inline bool cond_passed(Cpu *c, uint32_t cond);
static inline int64_t sext(uint32_t value, int bits) {
  uint32_t m = 1u << (bits - 1);
  return (int64_t)((value ^ m) - m);
}
static inline uint32_t ror32(uint32_t v, unsigned n) {
  n &= 31;
  return n ? ((v >> n) | (v << (32 - n))) : v;
}

/* ---- guest memory access (fast path + fault reporting) ---- */

void pc_history_dump(void);

/* Writes into the read-only __TEXT segment are always a guest bug: report the
 * first few so the offending code path is identifiable. */
static inline void guard_text_write(Cpu *c, gaddr addr) {
  if (addr >= 0x2944u && addr < 0x43022cu) {  /* __TEXT,__text only */
    static int warned;
    if (warned < 8) {
      warned++;
      uint32_t insn = 0;
      if (c->r[15] >= 4) memcpy(&insn, g_guest_mem->arena + c->r[15] - 4, 4);
      LOGW("cpu", "write ignored into read-only __TEXT at %08x (insn=%08x pc=%08x lr=%08x)", addr, insn,
           c->r[15], c->r[14]);

      if (warned <= 2) pc_history_dump();
    }
  }
}


/* ZI_WATCH_MEM=lo:hi -- log every guest store that lands in [lo,hi).
 * Diagnostics for tracking down who writes a particular word. */
extern void step_trace_store(gaddr addr, uint32_t value, int size);

static inline void watch_mem_store(Cpu *c, gaddr addr, uint32_t value, int size) {
  static int mode = -1;
  static gaddr lo, hi;
  static int count;
  if (mode < 0) {
    const char *spec = getenv("ZI_WATCH_MEM");
    mode = 0;
    if (spec) {
      char buf[128];
      snprintf(buf, sizeof buf, "%s", spec);
      char *p = strchr(buf, ':');
      if (p) {
        *p++ = 0;
        lo = (gaddr)strtoul(buf, NULL, 0);
        hi = (gaddr)strtoul(p, NULL, 0);
        mode = 1;
      }
    }
  }
  if (!mode || addr < lo || addr >= hi || count >= 40) return;
  count++;
  uint32_t insn = 0;
  if (c->r[15] >= 4) memcpy(&insn, g_guest_mem->arena + (c->r[15] - 4), 4);
  LOGW("cpu", "WATCHW addr=%08x val=%08x size=%d pc=%08x insn=%08x lr=%08x", addr, value, size,
       c->r[15], insn, c->r[14]);
}

static inline void *MEM_HOST(Cpu *c, gaddr addr, uint32_t size, bool write) {
  if (__builtin_expect(addr < g_guest_mem->size, 1) && size <= g_guest_mem->size - addr) {
    if (write) guard_text_write(c, addr);
    return g_guest_mem->arena + addr;
  }
  if (!c->fault[0]) {
    snprintf(c->fault, sizeof(c->fault), "invalid %s at %08x (pc %08x)", write ? "write" : "read",
             addr, c->r[15]);
    c->fault_pc = c->r[15];
    c->fault_addr = addr;
    c->fault_is_write = write;
  }
  return NULL;
}

static inline uint32_t mem_r32(Cpu *c, gaddr a) {
  void *p = MEM_HOST(c, a, 4, false);
  if (!p) return 0;
  uint32_t v;
  memcpy(&v, p, 4);
  return v;
}
static inline uint16_t mem_r16(Cpu *c, gaddr a) {
  void *p = MEM_HOST(c, a, 2, false);
  if (!p) return 0;
  uint16_t v;
  memcpy(&v, p, 2);
  return v;
}
static inline uint8_t mem_r8(Cpu *c, gaddr a) {
  void *p = MEM_HOST(c, a, 1, false);
  return p ? *(uint8_t *)p : 0;
}
/* Diagnostic: report writes that target the loaded image, with the value, the
 * instruction word and the register state. Enabled by ZI_TRACE_TEXT=1. */
static inline void trace_image_write(Cpu *c, gaddr addr, uint32_t value, int size) {
  static int mode = -1, count;
  if (mode < 0) mode = getenv("ZI_TRACE_TEXT") ? 1 : 0;
  if (!mode || addr < 0x1000u || addr >= 0x593000u || count >= 12) return;
  count++;
  uint32_t insn = 0;
  if (c->r[15] >= 4) memcpy(&insn, g_guest_mem->arena + (c->r[15] - 4), 4);
  LOGW("cpu", "IMGWRITE#%d addr=%08x val=%08x size=%d pc=%08x insn=%08x lr=%08x ra=%p", count, addr,
       value, size, c->r[15], insn, c->r[14], __builtin_return_address(1));
  LOGW("cpu", "  r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x sp=%08x", c->r[0],
       c->r[1], c->r[2], c->r[3], c->r[4], c->r[5], c->r[6], c->r[7], c->r[13]);
}

static inline void mem_w32(Cpu *c, gaddr a, uint32_t v) {
  trace_image_write(c, a, v, 4);
  watch_mem_store(c, a, v, 4);
  step_trace_store(a, v, 4);
  void *p = MEM_HOST(c, a, 4, true);
  if (p) memcpy(p, &v, 4);
}
static inline void mem_w16(Cpu *c, gaddr a, uint16_t v) {
  trace_image_write(c, a, v, 2);
  watch_mem_store(c, a, v, 2);
  step_trace_store(a, v, 2);
  void *p = MEM_HOST(c, a, 2, true);
  if (p) memcpy(p, &v, 2);
}
static inline void mem_w8(Cpu *c, gaddr a, uint8_t v) {
  trace_image_write(c, a, v, 1);
  watch_mem_store(c, a, v, 1);
  step_trace_store(a, v, 1);
  void *p = MEM_HOST(c, a, 1, true);
  if (p) *(uint8_t *)p = v;
}

/* ---- shared execution helpers ---- */

static inline bool cond_passed(Cpu *c, uint32_t cond) {
  if (cond == 0xE) return true;
  bool n = (c->cpsr & CPSR_N) != 0, z = (c->cpsr & CPSR_Z) != 0;
  bool cf = (c->cpsr & CPSR_C) != 0, v = (c->cpsr & CPSR_V) != 0;
  switch (cond) {
    case 0x0: return z;
    case 0x1: return !z;
    case 0x2: return cf;
    case 0x3: return !cf;
    case 0x4: return n;
    case 0x5: return !n;
    case 0x6: return v;
    case 0x7: return !v;
    case 0x8: return cf && !z;
    case 0x9: return !cf || z;
    case 0xA: return n == v;
    case 0xB: return n != v;
    case 0xC: return !z && (n == v);
    case 0xD: return z || (n != v);
    default: return false;
  }
}

/* Barrel shifter. Returns the shifted value and updates *carry when the shift
 * produces one (LSL #0 keeps the previous carry). */
/* Barrel shifter for *register-specified* shifts (ARM data processing with
 * bit 4 set). Unlike the immediate encodings, an amount of zero means "no
 * shift" for every type and leaves the carry unchanged; the shift-by-32
 * special case only exists in the immediate forms. */
static inline uint32_t shift_value_reg(int type, uint32_t amount, uint32_t value, int *carry) {
  if (amount == 0) return value;
  switch (type) {
    case 0: /* LSL */
      if (amount < 32) {
        *carry = (int)((value >> (32 - amount)) & 1);
        return value << amount;
      }
      *carry = (amount == 32) ? (int)(value & 1) : 0;
      return 0;
    case 1: /* LSR */
      if (amount < 32) {
        *carry = (int)((value >> (amount - 1)) & 1);
        return value >> amount;
      }
      *carry = (amount == 32) ? (int)(value >> 31) : 0;
      return 0;
    case 2: /* ASR */
      if (amount < 32) {
        *carry = (int)((value >> (amount - 1)) & 1);
        return (uint32_t)((int32_t)value >> amount);
      }
      *carry = (int)(value >> 31);
      return (value & 0x80000000u) ? 0xFFFFFFFFu : 0;
    default: /* ROR */
      if ((amount & 31) == 0) {
        *carry = (int)(value >> 31);
        return value;
      }
      *carry = (int)((value >> ((amount & 31) - 1)) & 1);
      return ror32(value, amount & 31);
  }
}

static inline uint32_t shift_value(int type, uint32_t amount, uint32_t value, int *carry) {
  switch (type) {
    case 0: /* LSL */
      if (amount == 0) return value;
      if (amount < 32) {
        *carry = (int)((value >> (32 - amount)) & 1);
        return value << amount;
      }
      *carry = (amount == 32) ? (int)(value & 1) : 0;
      return 0;
    case 1: /* LSR */
      if (amount == 0) amount = 32;
      if (amount < 32) {
        *carry = (int)((value >> (amount - 1)) & 1);
        return value >> amount;
      }
      *carry = (amount == 32) ? (int)(value >> 31) : 0;
      return 0;
    case 2: /* ASR */
      if (amount == 0) amount = 32;
      if (amount < 32) {
        *carry = (int)((value >> (amount - 1)) & 1);
        return (uint32_t)((int32_t)value >> amount);
      }
      *carry = (int)(value >> 31);
      return (value & 0x80000000u) ? 0xFFFFFFFFu : 0;
    default: /* ROR / RRX */
      if (amount == 0) {
        int c = *carry;
        *carry = (int)(value & 1);
        return (value >> 1) | ((uint32_t)c << 31);
      }
      amount &= 31;
      if (amount == 0) return value;
      *carry = (int)((value >> (amount - 1)) & 1);
      return ror32(value, amount);
  }
}

/* ---- VFP (cpu_vfp.c) ---- */

void vfp_reset(Cpu *c);
/* Execute a VFP/coprocessor 10/11 instruction; returns false when unsupported. */
bool vfp_exec(Cpu *c, uint32_t insn, gaddr pc);
/* Execute a NEON instruction (only the subset used by the app). */
bool neon_exec(Cpu *c, uint32_t insn);

/* ---- ARM / Thumb step (cpu_arm.c / cpu_thumb.c) ---- */

/* Branch to `value`, honouring the current instruction set state. */
void cpu_write_pc(Cpu *c, uint32_t value);

/* Execute one instruction. Returns false on fault/unsupported. */
bool arm_step(Cpu *c);
bool thumb_step(Cpu *c);

/** Decode validation used by tools: returns 0 when the instruction executes. */
int arm_validate(Cpu *c, uint32_t insn);

#endif /* IOSRT_CPU_INTERNAL_H */
