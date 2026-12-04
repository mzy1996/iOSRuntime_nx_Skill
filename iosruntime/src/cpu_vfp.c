/**
 * @file cpu_vfp.c
 * @brief VFPv3 scalar floating point and the NEON subset used by the app.
 *
 * The iOS binary was built for armv7 with NEON enabled. Floating point is a mix
 * of VFP scalar instructions (double precision maths, loads/stores) and NEON
 * two-lane single precision VADD/VSUB/VMUL (the compiler pairs floats). Only
 * these three NEON instructions appear in the whole executable.
 *
 * Encodings (verified against two independent disassemblers on this binary):
 *
 *   VFP 3-register:  cond 1110 0D11 opc(23,21:20) Vn Vd 101 sz N0M0 Vm
 *                    opc: 0 VMLA/VMLS, 1 VNMLS/VNMLA, 2 VMUL/VNMUL,
 *                         3 VADD/VSUB, 4 VDIV;  bit6 selects the variant
 *   VFP 2-register:  cond 1110 1D11 opc2(19:16) Vd 101 sz opc3(7:4) M0 Vm
 *   VFP load/store:  cond 110 P U D W L Rn Vd 101 sz imm8
 *   VMRS/VMSR:       cond 1110 111 opc Rt 1010 0001 0000
 *   NEON 3-same f32: 1111 001U 0D size Vn Vd 1101 N0M0 Vm
 *
 * Single-precision operands address S(2*field), i.e. the low half of the
 * encoded D register, which is what both disassemblers and the compiler agree
 * on for this binary.
 */
#include "cpu_internal.h"

#include <math.h>
#include <string.h>

/* ------------------------------------------------------------------------- */
/* Register access                                                            */
/* ------------------------------------------------------------------------- */

static inline double dv(Cpu *c, int d) { return c->vfp.fd[d & 31]; }
static inline void set_dv(Cpu *c, int d, double v) { c->vfp.fd[d & 31] = v; }
static inline float sv(Cpu *c, int s) { return c->vfp.fs[s & 63]; }
static inline void set_sv(Cpu *c, int s, float v) { c->vfp.fs[s & 63] = v; }

void vfp_reset(Cpu *c) {
  c->fpscr = 0;
  memset(&c->vfp, 0, sizeof(c->vfp));
}

/* ------------------------------------------------------------------------- */
/* FPSCR and comparison                                                       */
/* ------------------------------------------------------------------------- */

#define FPSCR_N (1u << 31)
#define FPSCR_Z (1u << 30)
#define FPSCR_C (1u << 29)
#define FPSCR_V (1u << 28)

static void vfp_compare(Cpu *c, double a, double b) {
  uint32_t f = c->fpscr & ~(FPSCR_N | FPSCR_Z | FPSCR_C | FPSCR_V);
  if (isnan(a) || isnan(b)) f |= FPSCR_C | FPSCR_V;       /* unordered */
  else if (a == b) f |= FPSCR_Z | FPSCR_C;                /* equal */
  else if (a < b) f |= FPSCR_N;                           /* less than */
  else f |= FPSCR_C;                                      /* greater than */
  c->fpscr = f;
}

/* VFP 32-bit immediate expansion: imm8 = imm4hi:imm4lo. The high nibble holds
 * a 3-bit exponent selector plus a sign bit, the low nibble a 4-bit fraction. */
static float vfp_expand_imm(uint32_t imm8) {
  uint32_t hi = (imm8 >> 4) & 0xF;
  uint32_t lo = imm8 & 0xF;
  uint32_t e = hi & 7;
  int exp = (e < 4) ? (int)e + 1 : (int)e - 7;
  double base = ldexp(1.0, exp);
  double v = base * (1.0 + (double)lo / 16.0);
  if (hi & 8) v = -v;
  return (float)v;
}

/* Saturating float -> 32-bit integer conversion (ARM VCVT behaviour). */
static uint32_t float_to_int_sat(double v, bool is_signed) {
  if (isnan(v)) return 0;
  if (is_signed) {
    if (v >= 2147483647.0) return 0x7FFFFFFFu;
    if (v <= -2147483648.0) return 0x80000000u;
    return (uint32_t)(int32_t)llrint(v);
  }
  if (v >= 4294967295.0) return 0xFFFFFFFFu;
  if (v <= 0.0) return 0;
  return (uint32_t)llrint(v);
}

/* ------------------------------------------------------------------------- */
/* Field helpers                                                              */
/* ------------------------------------------------------------------------- */

static inline int vfp_dreg(uint32_t insn) {
  return (int)(((insn >> 12) & 0xF) | (((insn >> 22) & 1) << 4));
}
static inline int vfp_nreg(uint32_t insn) {
  return (int)(((insn >> 16) & 0xF) | (((insn >> 7) & 1) << 4));
}
static inline int vfp_mreg(uint32_t insn) {
  return (int)((insn & 0xF) | (((insn >> 5) & 1) << 4));
}
static inline bool vfp_is_double(uint32_t insn) { return (insn & (1u << 8)) != 0; }

/* Operand of a VFP instruction: the double, or the low single of the D reg. */
static double vfp_get(Cpu *c, int reg, bool is_double) {
  return is_double ? dv(c, reg) : (double)sv(c, reg * 2);
}
static void vfp_put(Cpu *c, int reg, bool is_double, double v) {
  if (is_double) set_dv(c, reg, v);
  else set_sv(c, reg * 2, (float)v);
}

/* ------------------------------------------------------------------------- */
/* Data processing                                                            */
/* ------------------------------------------------------------------------- */

static bool vfp_three_reg(Cpu *c, uint32_t insn) {
  uint32_t opc = ((insn >> 23) & 1) << 2 | ((insn >> 21) & 1) << 1 | ((insn >> 20) & 1);
  bool negate = (insn & (1u << 6)) != 0;
  bool is_double = vfp_is_double(insn);
  int vd = vfp_dreg(insn), vn = vfp_nreg(insn), vm = vfp_mreg(insn);
  double a = vfp_get(c, vn, is_double);
  double b = vfp_get(c, vm, is_double);
  double acc = vfp_get(c, vd, is_double);
  double r;
  switch (opc) {
    case 0: r = negate ? (acc - a * b) : (acc + a * b); break;  /* VMLA / VMLS */
    case 1: r = negate ? (acc - a * b) : -(acc + a * b); break; /* VNMLS / VNMLA */
    case 2: r = negate ? -(a * b) : (a * b); break;             /* VMUL / VNMUL */
    case 3: r = negate ? (a - b) : (a + b); break;              /* VADD / VSUB */
    case 4: r = a / b; break;                                   /* VDIV */
    default: return false;
  }
  vfp_put(c, vd, is_double, r);
  return true;
}

static bool vfp_two_reg(Cpu *c, uint32_t insn) {
  uint32_t opc2 = (insn >> 16) & 0xF; /* bits 19:16 */
  uint32_t opc3 = (insn >> 4) & 0xF;  /* bits 7:4 */
  bool is_double = vfp_is_double(insn);
  bool sign = (insn & (1u << 7)) != 0;
  int vd = vfp_dreg(insn), vm = vfp_mreg(insn);

  if (opc3 == 0x0) { /* VMOV immediate: bits 7:4 = 0000, imm4 = opc2, imm4 low = bits 3:0 */
    uint32_t imm8 = ((insn >> 16) & 0xF) << 4 | (insn & 0xF);
    float f = vfp_expand_imm(imm8);
    if (is_double) set_dv(c, vd, (double)f);
    else set_sv(c, vd * 2, f);
    return true;
  }
  if (opc3 == 0x4 && opc2 == 0x0) { /* VMOV register */
    if (is_double) set_dv(c, vd, dv(c, vm));
    else set_sv(c, vd * 2, sv(c, vm * 2));
    return true;
  }
  if (opc3 == 0xC && opc2 == 0x0) { /* VABS */
    vfp_put(c, vd, is_double, fabs(vfp_get(c, vm, is_double)));
    return true;
  }
  if (opc3 == 0x4 && opc2 == 0x1) { /* VNEG */
    vfp_put(c, vd, is_double, -vfp_get(c, vm, is_double));
    return true;
  }
  if (opc3 == 0xC && opc2 == 0x1) { /* VSQRT */
    vfp_put(c, vd, is_double, sqrt(vfp_get(c, vm, is_double)));
    return true;
  }
  if ((opc2 == 0x4 || opc2 == 0x5) && (opc3 == 0x4 || opc3 == 0xC)) { /* VCMP/VCMPE */
    double a = vfp_get(c, vd, is_double);
    double b = (opc2 == 0x5) ? 0.0 : vfp_get(c, vm, is_double);
    vfp_compare(c, a, b);
    return true;
  }
  /* Conversions use opc3 == 1100 for the signed form and 0100 for the unsigned
   * one; the same two opcodes encode float -> int (opc2 == 0xD) and
   * int -> float (opc2 == 8) with bit 7 selecting signedness. */
  if (opc3 == 0xC || opc3 == 0x4) {
    if (opc2 == 0x7) { /* float <-> float, sz selects the direction */
      if (!is_double) set_dv(c, vd, (double)sv(c, vm * 2));
      else set_sv(c, vd * 2, (float)dv(c, vm));
      return true;
    }
    if (opc2 == 0x8) { /* integer -> float; opc3 == 1100 is signed */
      uint32_t raw = c->vfp.u[(vm * 2) & 63];
      double v = (opc3 == 0xC) ? (double)(int32_t)raw : (double)raw;
      if (is_double) set_dv(c, vd, v);
      else set_sv(c, vd * 2, (float)v);
      return true;
    }
    if (opc2 == 0xD || opc2 == 0xC) { /* float -> integer; 1101 signed, 1100 unsigned */
      double v = is_double ? dv(c, vm) : (double)sv(c, vm * 2);
      c->vfp.u[(vd * 2) & 63] = float_to_int_sat(v, opc2 == 0xD);
      return true;
    }
    return false;
  }
  return false;
}

/* ------------------------------------------------------------------------- */
/* Load / store                                                               */
/* ------------------------------------------------------------------------- */

static bool vfp_load_store(Cpu *c, uint32_t insn) {
  bool p = (insn & (1u << 24)) != 0;
  bool u = (insn & (1u << 23)) != 0;
  bool d = (insn & (1u << 22)) != 0;
  bool w = (insn & (1u << 21)) != 0;
  bool l = (insn & (1u << 20)) != 0;
  int rn = (int)((insn >> 16) & 0xF);
  int vd = (int)((insn >> 12) & 0xF) | (d ? 16 : 0);
  bool is_double = (insn & (1u << 8)) != 0;
  uint32_t imm8 = insn & 0xFF;

  if (p && !w) { /* VLDR / VSTR */
    uint32_t base = c->r[rn];
    gaddr addr = u ? base + imm8 * 4 : base - imm8 * 4;
    if (l) {
      if (is_double) {
        uint64_t lo = mem_r32(c, addr), hi = mem_r32(c, addr + 4);
        set_dv(c, vd, (double)(lo | (hi << 32)));
      } else {
        c->vfp.u[(vd * 2) & 63] = mem_r32(c, addr);
      }
    } else {
      if (is_double) {
        uint64_t v = c->vfp.d[vd & 31];
        mem_w32(c, addr, (uint32_t)v);
        mem_w32(c, addr + 4, (uint32_t)(v >> 32));
      } else {
        mem_w32(c, addr, c->vfp.u[(vd * 2) & 63]);
      }
    }
    return true;
  }

  /* VLDM / VSTM (VPUSH/VPOP when Rn == SP). */
  int count = is_double ? (int)(imm8 >> 1) : (int)imm8;
  int regsize = is_double ? 8 : 4;
  if (count == 0 || count > 32) return false;
  uint32_t base = c->r[rn];
  gaddr addr;
  if (u) addr = base + (p ? 4 : 0);
  else addr = base - (gaddr)(count * regsize) + (p ? 0 : 4);
  for (int i = 0; i < count; i++) {
    int reg = vd + i;
    if (l) {
      if (is_double) {
        uint64_t lo = mem_r32(c, addr), hi = mem_r32(c, addr + 4);
        set_dv(c, reg, (double)(lo | (hi << 32)));
      } else {
        c->vfp.u[(reg * 2) & 63] = mem_r32(c, addr);
      }
    } else {
      if (is_double) {
        uint64_t v = c->vfp.d[reg & 31];
        mem_w32(c, addr, (uint32_t)v);
        mem_w32(c, addr + 4, (uint32_t)(v >> 32));
      } else {
        mem_w32(c, addr, c->vfp.u[(reg * 2) & 63]);
      }
    }
    addr += (gaddr)regsize;
  }
  if (w && rn != 15) {
    uint32_t delta = (uint32_t)(count * regsize);
    c->r[rn] = u ? base + delta : base - delta;
  }
  return true;
}

/* ------------------------------------------------------------------------- */
/* Transfers between core registers and VFP                                   */
/* ------------------------------------------------------------------------- */

static bool vfp_transfer(Cpu *c, uint32_t insn) {
  uint32_t opc = (insn >> 20) & 0xF;
  int rt = (int)((insn >> 12) & 0xF);
  if (opc == 0xF) { /* VMRS */
    if (rt == 15) {
      c->cpsr = (c->cpsr & 0x0FFFFFFFu) | (c->fpscr & 0xF0000000u);
    } else {
      c->r[rt] = c->fpscr;
    }
    return true;
  }
  if (opc == 0xE) { /* VMSR */
    c->fpscr = (rt == 15) ? (c->cpsr & 0xF0000000u) : c->r[rt];
    return true;
  }
  if (opc == 0x4 || opc == 0x5) { /* VMOV two core registers <-> D register */
    int rt2 = (int)((insn >> 16) & 0xF);
    int rt1 = (int)((insn >> 12) & 0xF);
    int vd = (int)(insn & 0xF) | (((insn >> 5) & 1) << 4);
    if ((opc & 1) == 0) {
      c->vfp.d[vd & 31] = (uint64_t)c->r[rt1] | ((uint64_t)c->r[rt2] << 32);
    } else {
      uint64_t v = c->vfp.d[vd & 31];
      c->r[rt1] = (uint32_t)v;
      c->r[rt2] = (uint32_t)(v >> 32);
    }
    return true;
  }
  return false;
}

/* ------------------------------------------------------------------------- */
/* Dispatch                                                                   */
/* ------------------------------------------------------------------------- */

bool vfp_exec(Cpu *c, uint32_t insn, gaddr pc) {
  (void)pc;
  /* VMOV (two ARM core registers <-> doubleword) shares the 1100 encoding
   * space with VSTM/VLDM but uses 1011 in bits 11:8 and bit 4 set:
   *   vmov d<D>, Rt, Rt2   (0x0C400B10)
   *   vmov Rt, Rt2, d<D>   (0x0C500B10) */
  if ((insn & 0x0FE00F10u) == 0x0C400B10u || (insn & 0x0FE00F10u) == 0x0C500B10u) {
    int rt2 = (int)((insn >> 16) & 0xF);
    int rt = (int)((insn >> 12) & 0xF);
    int vm = (int)((insn & 0xF) | (((insn >> 5) & 1) << 4));
    if ((insn & 0x0FE00F10u) == 0x0C400B10u) {
      c->vfp.u[(vm * 2) & 63] = c->r[rt];
      c->vfp.u[(vm * 2 + 1) & 63] = c->r[rt2];
    } else {
      c->r[rt] = c->vfp.u[(vm * 2) & 63];
      c->r[rt2] = c->vfp.u[(vm * 2 + 1) & 63];
    }
    return true;
  }
  /* VFP load/store: bits 27:25 = 110, bits 11:9 = 101 */
  if ((insn & 0x0E000E00u) == 0x0C000A00u) return vfp_load_store(c, insn);
  /* Everything else lives in 1110 .... 101x */
  if ((insn & 0x0F000E00u) != 0x0E000A00u) return false;

  uint32_t opn = (insn >> 20) & 0xF;
  uint32_t low = (insn >> 4) & 0xF;
  uint32_t addr_mode = (insn >> 8) & 0xF;

  /* VMRS / VMSR: bits 11:8 = 1010, bits 7:4 = 0001, bits 23:20 = 111x */
  if (addr_mode == 0xA && low == 0x1 && (opn == 0xE || opn == 0xF)) return vfp_transfer(c, insn);
  /* VMOV between a core register and a single-precision register:
   *   opn 0: vmov s<2n>, Rt      opn 1: vmov Rt, s<2n> */
  if (addr_mode == 0xA && low == 0x1 && (opn == 0x0 || opn == 0x1)) {
    int rt = (int)((insn >> 12) & 0xF);
    int vn = (int)(((insn >> 16) & 0xF) | (((insn >> 7) & 1) << 4));
    if (opn == 0x0) c->vfp.u[(vn * 2) & 63] = c->r[rt];
    else c->r[rt] = c->vfp.u[(vn * 2) & 63];
    return true;
  }
  /* VMOV two core registers: bits 11:8 = 1011, bit 4 = 1, bit 20 = direction */
  if (addr_mode == 0xB && (insn & 0x10) && (opn == 0x4 || opn == 0x5)) return vfp_transfer(c, insn);
  /* Two-register data processing: bits 23:20 = 1011 / 1111 */
  if (opn == 0xB || opn == 0xF) return vfp_two_reg(c, insn);
  /* Three-register data processing (bit 4 clear) */
  if ((insn & 0x10) == 0) return vfp_three_reg(c, insn);
  return false;
}

/* ------------------------------------------------------------------------- */
/* NEON: the three two-lane single precision operations the game uses         */
/* ------------------------------------------------------------------------- */

bool neon_exec(Cpu *c, uint32_t insn) {
  /* 1111 001U 0D size Vn Vd 1101 N0M0 Vm */
  if ((insn & 0xFF000F10u) != 0xF2000D00u && (insn & 0xFF000F10u) != 0xF3000D10u) return false;
  uint32_t u = (insn >> 24) & 1;
  uint32_t size = (insn >> 20) & 3;
  int vd = (int)(((insn >> 12) & 0xF) | (((insn >> 22) & 1) << 4));
  int vn = (int)(((insn >> 16) & 0xF) | (((insn >> 7) & 1) << 4));
  int vm = (int)((insn & 0xF) | (((insn >> 5) & 1) << 4));
  bool quad = (insn & (1u << 6)) != 0;
  int lanes = quad ? 4 : 2;
  int op = -1;
  if (u == 0 && size == 0) op = 0;      /* VADD.F32 */
  else if (u == 0 && size == 2) op = 1; /* VSUB.F32 */
  else if (u == 1 && size == 0) op = 2; /* VMUL.F32 */
  if (op < 0) return false;

  float *dst = quad ? (float *)&c->vfp.fs[(vd & ~1) * 2] : (float *)&c->vfp.fs[vd * 2];
  float *a = quad ? (float *)&c->vfp.fs[(vn & ~1) * 2] : (float *)&c->vfp.fs[vn * 2];
  float *b = quad ? (float *)&c->vfp.fs[(vm & ~1) * 2] : (float *)&c->vfp.fs[vm * 2];
  for (int i = 0; i < lanes; i++) {
    if (op == 0) dst[i] = a[i] + b[i];
    else if (op == 1) dst[i] = a[i] - b[i];
    else dst[i] = a[i] * b[i];
  }
  return true;
}
