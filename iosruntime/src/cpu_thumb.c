/**
 * @file cpu_thumb.c
 * @brief Thumb execution entry point.
 *
 * This game's ARMv7 Thumb code is entirely the Gameloft platform/online layer
 * (XP_API, CIPhoneSocket, GLXPlayer*) plus a handful of C++ static
 * initialisers. The port replaces that layer natively (see
 * game/zombieinfection/platform_hooks.c), so normal execution never needs a
 * Thumb interpreter: the hook table is consulted first, and reaching an
 * unhooked Thumb instruction is reported as a precise fault instead of being
 * silently mis-executed.
 *
 * A small Thumb-1 subset is nevertheless implemented below: it covers the
 * compiler-generated static initialiser prologues that must run for C++
 * globals to be constructed before `main`.
 */
#include "cpu_internal.h"
#include "iosrt/hle.h"

/* Thumb-2 helpers shared with the ARM decoder semantics. */
/* ThumbExpandImm (ARM ARM A5.3.2): 0x00XY00XY, 0xXY00XY00 and 0xXYXYXYXY
 * replicate the byte; the 0b11 pattern rotates 0x80|imm7. */
static inline uint32_t thumb_expand_imm(uint32_t imm12) {
  if ((imm12 & 0xC00) == 0) {
    uint32_t b = imm12 & 0xFF;
    switch ((imm12 >> 8) & 3) {
      case 0: return b;
      case 1: return (b << 16) | b;
      case 2: return (b << 24) | (b << 8);
      default: return (b << 24) | (b << 16) | (b << 8) | b;
    }
  }
  uint32_t unrotated = 0x80u | (imm12 & 0x7Fu);
  uint32_t rot = (imm12 >> 7) & 0x1F;
  return ror32(unrotated, rot);
}

void thumb_it_advance(Cpu *c) {
  if ((c->itstate & 0x7) == 0) {
    c->itstate = 0;
  } else {
    c->itstate = (uint8_t)((c->itstate >> 3) & 0x1F);
    c->itstate = (uint8_t)((c->itstate << 3) | (c->itstate & 0x7));
  }
}

/* --------------------------- Thumb-1 (16-bit) ---------------------------- */

static bool thumb1_exec(Cpu *c, uint16_t hw, gaddr pc) {
  uint32_t rd, rn, rm, imm;
  switch (hw >> 12) {
    case 0x0:
    case 0x1: {
      uint32_t op = (hw >> 11) & 3;
      if (op == 3) { /* ADD/SUB register */
        rd = hw & 7;
        rn = (hw >> 3) & 7;
        rm = (hw >> 6) & 7;
        bool sub = (hw & (1u << 9)) != 0;
        c->r[rd] = sub ? c->r[rn] - c->r[rm] : c->r[rn] + c->r[rm];
        set_nz(c, c->r[rd]);
        return true;
      }
      rd = hw & 7;
      rm = (hw >> 3) & 7;
      imm = (hw >> 6) & 0x1F;
      int carry = (c->cpsr & CPSR_C) != 0;
      uint32_t v = shift_value((int)op, imm, c->r[rm], &carry);
      c->r[rd] = v;
      set_nzc(c, v, carry);
      return true;
    }
    case 0x2:
    case 0x3: {
      uint32_t op = (hw >> 11) & 3;
      rd = (hw >> 8) & 7;
      imm = hw & 0xFF;
      if (op == 0) { /* MOV imm8 */
        c->r[rd] = imm;
        set_nz(c, imm);
      } else if (op == 1) { /* CMP imm8 */
        uint32_t r = c->r[rd] - imm;
        set_nzcv(c, r, c->r[rd] >= imm, (((c->r[rd] ^ imm) & (c->r[rd] ^ r)) >> 31) & 1);
      } else if (op == 2) { /* ADD imm8 */
        c->r[rd] += imm;
        set_nz(c, c->r[rd]);
      } else { /* SUB imm8 */
        c->r[rd] -= imm;
        set_nz(c, c->r[rd]);
      }
      return true;
    }
    case 0x4: {
      if ((hw & 0xFC00) == 0x4000) { /* ALU operations */
        uint32_t op = (hw >> 6) & 0xF;
        rd = hw & 7;
        rm = (hw >> 3) & 7;
        uint32_t a = c->r[rd], b = c->r[rm], r = 0;
        int carry = (c->cpsr & CPSR_C) != 0;
        switch (op) {
          case 0x0: r = a & b; set_nzc(c, r, carry); break;
          case 0x1: r = a ^ b; set_nzc(c, r, carry); break;
          case 0x2: r = shift_value(0, b & 0xFF, a, &carry); c->r[rd] = r; set_nzc(c, r, carry); break;
          case 0x3: r = shift_value(1, b & 0xFF, a, &carry); c->r[rd] = r; set_nzc(c, r, carry); break;
          case 0x4: r = shift_value(2, b & 0xFF, a, &carry); c->r[rd] = r; set_nzc(c, r, carry); break;
          case 0x5: { /* ADC */
            uint64_t t = (uint64_t)a + b + (carry ? 1 : 0);
            r = (uint32_t)t;
            c->r[rd] = r;
            set_nzcv(c, r, (t >> 32) != 0, (((a ^ r) & (b ^ r)) >> 31) & 1);
            break;
          }
          case 0x6: { /* SBC */
            uint32_t borrow = carry ? 0 : 1;
            uint64_t t = (uint64_t)a - b - borrow;
            r = (uint32_t)t;
            c->r[rd] = r;
            set_nzcv(c, r, (uint64_t)a >= (uint64_t)b + borrow,
                     (((a ^ b) & (a ^ r)) >> 31) & 1);
            break;
          }
          case 0x7: r = shift_value(3, b & 0xFF, a, &carry); c->r[rd] = r; set_nzc(c, r, carry); break;
          case 0x8: r = a & b; set_nzc(c, r, carry); break;                 /* TST */
          case 0x9: r = (uint32_t)(0 - b); c->r[rd] = r; set_nzcv(c, r, b == 0, 0); break; /* RSB */
          case 0xA: r = a - b; set_nzcv(c, r, a >= b, (((a ^ b) & (a ^ r)) >> 31) & 1); break; /* CMP */
          case 0xB: { /* CMN */
            uint64_t t = (uint64_t)a + b;
            r = (uint32_t)t;
            set_nzcv(c, r, (t >> 32) != 0, (((a ^ r) & (b ^ r)) >> 31) & 1);
            break;
          }
          case 0xC: r = a | b; set_nzc(c, r, carry); break;                 /* ORR */
          case 0xD: r = a * b; c->r[rd] = r; set_nz(c, r); break;           /* MUL */
          case 0xE: r = a & ~b; set_nzc(c, r, carry); break;                /* BIC */
          default: r = ~b; c->r[rd] = r; set_nzc(c, r, carry); break;       /* MVN */
        }
        return true;
      }
      if ((hw & 0xFC00) == 0x4400) { /* hi register operations / BX / BLX */
        uint32_t op = (hw >> 8) & 3;
        rd = (hw & 7) | ((hw >> 4) & 8);
        rm = (hw >> 3) & 0xF;
        switch (op) {
          case 0: /* ADD */
            c->r[rd] += (rm == 15 ? ((pc + 4) & ~3u) : c->r[rm]);
            if (rd == 15) cpu_write_pc(c, c->r[15]);
            return true;
          case 1: { /* CMP */
            uint32_t b = (rm == 15 ? ((pc + 4) & ~3u) : c->r[rm]);
            uint32_t r = c->r[rd] - b;
            set_nzcv(c, r, c->r[rd] >= b, (((c->r[rd] ^ b) & (c->r[rd] ^ r)) >> 31) & 1);
            return true;
          }
          case 2: /* MOV */
            c->r[rd] = (rm == 15 ? ((pc + 4) & ~3u) : c->r[rm]);
            if (rd == 15) cpu_write_pc(c, c->r[15]);
            return true;
          default: { /* BX / BLX */
            uint32_t target = (rm == 15 ? ((pc + 4) & ~3u) : c->r[rm]);
            if (hw & 0x80) c->r[14] = (pc + 2) | 1;
            if (target & 1) c->cpsr |= CPSR_T; else c->cpsr &= ~CPSR_T;
            c->r[15] = target & ~1u;
            return true;
          }
        }
      }
      if ((hw & 0xF800) == 0x4800) { /* LDR literal */
        rd = (hw >> 8) & 7;
        imm = (hw & 0xFF) * 4;
        c->r[rd] = mem_r32(c, ((pc + 4) & ~3u) + imm);
        return true;
      }
      return false;
    }
    case 0x5: { /* register offset load/store */
      uint32_t op = (hw >> 9) & 7;
      rd = hw & 7;
      rn = (hw >> 3) & 7;
      rm = (hw >> 6) & 7;
      gaddr addr = c->r[rn] + c->r[rm];
      switch (op) {
        case 0: mem_w32(c, addr, c->r[rd]); break;
        case 1: mem_w16(c, addr, (uint16_t)c->r[rd]); break;
        case 2: mem_w8(c, addr, (uint8_t)c->r[rd]); break;
        case 3: c->r[rd] = (uint32_t)(int32_t)(int8_t)mem_r8(c, addr); break;
        case 4: c->r[rd] = mem_r32(c, addr); break;
        case 5: c->r[rd] = mem_r16(c, addr); break;
        case 6: c->r[rd] = mem_r8(c, addr); break;
        default: c->r[rd] = (uint32_t)(int32_t)(int16_t)mem_r16(c, addr); break;
      }
      return true;
    }
    case 0x6:
    case 0x7:
    case 0x8: { /* immediate offset load/store */
      uint32_t op = (hw >> 11) & 3;
      rd = hw & 7;
      rn = (hw >> 3) & 7;
      imm = ((hw >> 6) & 0x1F) * ((hw & 0x1000) ? 1 : 4);
      gaddr addr = c->r[rn] + imm;
      if ((hw & 0xF000) == 0x6000) mem_w32(c, addr, c->r[rd]);
      else if ((hw & 0xF000) == 0x6800) c->r[rd] = mem_r32(c, addr);
      else if ((hw & 0xF000) == 0x7000) mem_w8(c, addr, (uint8_t)c->r[rd]);
      else if ((hw & 0xF000) == 0x7800) c->r[rd] = mem_r8(c, addr);
      else if ((hw & 0xF000) == 0x8000) mem_w16(c, addr, (uint16_t)c->r[rd]);
      else c->r[rd] = mem_r16(c, addr);
      (void)op;
      return true;
    }
    case 0x9: { /* SP-relative load/store */
      rd = (hw >> 8) & 7;
      imm = (hw & 0xFF) * 4;
      if (hw & 0x0800) c->r[rd] = mem_r32(c, c->r[13] + imm);
      else mem_w32(c, c->r[13] + imm, c->r[rd]);
      return true;
    }
    case 0xA: { /* ADR / ADD SP */
      rd = (hw >> 8) & 7;
      imm = (hw & 0xFF) * 4;
      if (hw & 0x0800) c->r[13] += imm;
      else c->r[rd] = ((pc + 4) & ~3u) + imm;
      return true;
    }
    case 0xB: { /* misc */
      if ((hw & 0xFF00) == 0xB000) { /* ADD/SUB SP */
        imm = (hw & 0x7F) * 4;
        c->r[13] = (hw & 0x80) ? c->r[13] - imm : c->r[13] + imm;
        return true;
      }
      if ((hw & 0xFF00) == 0xB200) { /* extends */
        uint32_t op = (hw >> 6) & 3;
        rd = hw & 7;
        rm = (hw >> 3) & 7;
        switch (op) {
          case 0: c->r[rd] = (uint32_t)(int32_t)(int16_t)c->r[rm]; break;
          case 1: c->r[rd] = (uint32_t)(int32_t)(int8_t)c->r[rm]; break;
          case 2: c->r[rd] = c->r[rm] & 0xFFFF; break;
          default: c->r[rd] = c->r[rm] & 0xFF; break;
        }
        return true;
      }
      if ((hw & 0xF600) == 0xB400) { /* PUSH */
        uint32_t list = hw & 0xFF;
        if (hw & 0x100) list |= 1u << 14;
        int count = __builtin_popcount(list);
        gaddr sp = c->r[13] - (gaddr)(count * 4);
        gaddr a = sp;
        for (int i = 0; i < 16; i++) {
          if (list & (1u << i)) {
            mem_w32(c, a, c->r[i]);
            a += 4;
          }
        }
        c->r[13] = sp;
        return true;
      }
      if ((hw & 0xF600) == 0xB600) { /* POP */
        uint32_t list = hw & 0xFF;
        if (hw & 0x100) list |= 1u << 15;
        gaddr a = c->r[13];
        bool branch = false;
        uint32_t target = 0;
        for (int i = 0; i < 16; i++) {
          if (list & (1u << i)) {
            uint32_t v = mem_r32(c, a);
            a += 4;
            if (i == 15) {
              branch = true;
              target = v;
            } else {
              c->r[i] = v;
            }
          }
        }
        c->r[13] = a;
        if (branch) {
          if (target & 1) c->cpsr |= CPSR_T; else c->cpsr &= ~CPSR_T;
          c->r[15] = target & ~1u;
        }
        return true;
      }
      if ((hw & 0xFC00) == 0xBA00) { /* REV / REV16 / REVSH */
        rd = hw & 7;
        rm = (hw >> 3) & 7;
        uint32_t v = c->r[rm];
        if ((hw & 0xC0) == 0x00) {
          c->r[rd] = ((v & 0xFF) << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | (v >> 24);
        } else if ((hw & 0xC0) == 0x40) {
          c->r[rd] = ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF);
        } else {
          c->r[rd] = (uint32_t)(int32_t)(int16_t)(((v & 0xFF) << 8) | ((v >> 8) & 0xFF));
        }
        return true;
      }
      if ((hw & 0xF500) == 0xB100) { /* CBZ / CBNZ */
        imm = ((hw >> 9) & 1) << 6 | ((hw >> 3) & 0x1F) << 1;
        rd = hw & 7;
        bool nz = (hw & 0x0800) != 0;
        bool zero = c->r[rd] == 0;
        if (nz ? !zero : zero) c->r[15] = pc + 4 + imm;
        return true;
      }
      if ((hw & 0xFF00) == 0xBE00) { /* BKPT */
        snprintf(c->fault, sizeof(c->fault), "BKPT at %08x", pc);
        return false;
      }
      return false;
    }
    case 0xC: { /* LDMIA / STMIA */
      rn = (hw >> 8) & 7;
      uint32_t list = hw & 0xFF;
      int count = __builtin_popcount(list);
      gaddr a = c->r[rn];
      for (int i = 0; i < 8; i++) {
        if (list & (1u << i)) {
          if (hw & 0x0800) c->r[i] = mem_r32(c, a);
          else mem_w32(c, a, c->r[i]);
          a += 4;
        }
      }
      if (!(hw & 0x0800) || !(list & (1u << rn))) c->r[rn] += (gaddr)(count * 4);
      return true;
    }
    case 0xD: { /* conditional branch */
      uint32_t cond = (hw >> 8) & 0xF;
      if (cond == 0xF || cond == 0xE) return false;
      if (cond_passed(c, cond)) c->r[15] = pc + 4 + (uint32_t)(sext(hw & 0xFF, 8) << 1);
      return true;
    }
    case 0xE: { /* B / 32-bit prefix */
      if ((hw & 0xF800) == 0xE000) {
        c->r[15] = pc + 4 + (uint32_t)(sext(hw & 0x7FF, 11) << 1);
        return true;
      }
      return false;
    }
    default: /* 0xF: 32-bit */
      return false;
  }
}

/* ------------------------ Thumb-2 (32-bit subset) ------------------------ */

/* Data processing with modified immediate (T3): 11110 i 0 op S Rn / 0 imm3 Rd imm8. */
static bool thumb2_dp_imm(Cpu *c, uint16_t hw1, uint16_t hw2) {
  uint32_t i = (hw1 >> 10) & 1;
  uint32_t op = (hw1 >> 5) & 0xF;
  bool s_set = (hw1 & 0x10) != 0;
  uint32_t rn = hw1 & 0xF;
  uint32_t imm12 = (i << 11) | (((hw2 >> 12) & 7) << 8) | (hw2 & 0xFF);
  uint32_t rd = (hw2 >> 8) & 0xF;
  uint32_t imm = thumb_expand_imm(imm12);
  uint32_t a = (rn == 15) ? 0 : c->r[rn];
  uint32_t res;
  bool carry = (c->cpsr & CPSR_C) != 0;
  bool overflow = false;
  switch (op) {
    case 0x0: res = a & imm; break;                       /* AND */
    case 0x1: res = a & ~imm; break;                      /* BIC */
    case 0x2: res = (rn == 15) ? imm : (a | imm); break;  /* ORR / MOV.W */
    case 0x3: res = (rn == 15) ? ~imm : (a | ~imm); break;/* ORN / MVN.W */
    case 0x4: res = a ^ imm; break;                       /* EOR */
    case 0x8: {                                           /* ADD.W */
      uint64_t r = (uint64_t)a + imm;
      res = (uint32_t)r;
      carry = (r >> 32) != 0;
      overflow = ((a ^ res) & (imm ^ res)) >> 31;
      break;
    }
    case 0xD: {                                           /* SUB.W */
      uint64_t r = (uint64_t)a - imm;
      res = (uint32_t)r;
      carry = a >= imm;
      overflow = ((a ^ imm) & (a ^ res)) >> 31;
      break;
    }
    default: return false;
  }
  if (s_set && rd != 15) {
    c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z | CPSR_C | CPSR_V)) |
              (res & 0x80000000u ? CPSR_N : 0) | (res == 0 ? CPSR_Z : 0) |
              (carry ? CPSR_C : 0) | (overflow ? CPSR_V : 0);
  }
  if (rd == 15) {
    if (res & 1) c->cpsr |= CPSR_T; else c->cpsr &= ~CPSR_T;
    c->r[15] = res & ~1u;
  } else {
    c->r[rd] = res;
  }
  return true;
}

static bool thumb2_exec(Cpu *c, uint16_t hw1, uint16_t hw2, gaddr pc) {
  /* BL / BLX: 11110 ... with second halfword bit 15 set */
  if ((hw1 & 0xF800) == 0xF000 && (hw2 & 0x8000)) {
    uint32_t s = (hw1 >> 10) & 1;
    uint32_t j1 = (hw2 >> 13) & 1;
    uint32_t j2 = (hw2 >> 11) & 1;
    bool blx = ((hw2 >> 12) & 1) == 0;
    if (blx) {
      uint32_t i1 = !(j1 ^ s), i2 = !(j2 ^ s);
      int32_t off = (int32_t)((s << 24) | (i1 << 23) | (i2 << 22) | ((hw1 & 0x3FF) << 12) |
                              ((hw2 & 0x7FF) << 1));
      off = (int32_t)(off << 7) >> 7;
      c->r[14] = (pc + 4) | 1;
      c->cpsr &= ~CPSR_T; /* BLX targets ARM code */
      c->r[15] = (pc + 4 + (uint32_t)off) & ~3u;
      return true;
    }
    uint32_t i1 = !(j1 ^ s), i2 = !(j2 ^ s);
    uint32_t imm = (s << 24) | (i1 << 23) | (i2 << 22) | ((hw1 & 0x3FF) << 12) | ((hw2 & 0x7FF) << 1);
    int32_t off = (int32_t)(imm << 7) >> 7;
    c->r[14] = (pc + 4) | 1;
    c->r[15] = pc + 4 + (uint32_t)off;
    return true;
  }
  /* B.W / Bcc.W */
  if ((hw1 & 0xF800) == 0xF000 && (hw2 & 0xC000) == 0x8000) {
    uint32_t s = (hw1 >> 10) & 1;
    uint32_t j1 = (hw2 >> 13) & 1;
    uint32_t j2 = (hw2 >> 11) & 1;
    bool is_b = ((hw2 >> 12) & 1) != 0;
    if (is_b) {
      uint32_t imm = (s << 20) | (j2 << 19) | (j1 << 18) | ((hw1 & 0x3F) << 12) | ((hw2 & 0x7FF) << 1);
      int32_t off = (int32_t)(imm << 11) >> 11;
      c->r[15] = pc + 4 + (uint32_t)off;
      return true;
    }
    uint32_t cond = (hw1 >> 6) & 0xF;
    uint32_t imm = (s << 20) | (j2 << 19) | (j1 << 18) | ((hw1 & 0x3F) << 12) | ((hw2 & 0x7FF) << 1);
    int32_t off = (int32_t)(imm << 11) >> 11;
    if (cond_passed(c, cond)) c->r[15] = pc + 4 + (uint32_t)off;
    return true;
  }
  /* Data processing with modified immediate (AND/ORR/ADD/SUB/.../MOV.W). */
  if ((hw1 & 0xFA00) == 0xF000 && (hw2 & 0x8000) == 0) {
    if (thumb2_dp_imm(c, hw1, hw2)) return true;
  }
  /* MOVW / MOVT: 11110 i 10 0100 imm4 ... / 11110 i 10 1100 ... */
  if ((hw1 & 0xFB00) == 0xF200 && ((hw1 >> 4) & 0xF) == 0x4 && (hw2 & 0x8000) == 0) {
    /* MOVW: hw1 bits 3:0 = imm4, hw2: imm3 Rd imm8 */
    uint32_t imm4 = hw1 & 0xF;
    uint32_t imm3 = (hw2 >> 12) & 0x7;
    uint32_t rd = (hw2 >> 8) & 0xF;
    uint32_t imm8 = hw2 & 0xFF;
    c->r[rd] = (imm4 << 12) | (imm3 << 8) | imm8;
    return true;
  }
  if ((hw1 & 0xFB00) == 0xF200 && ((hw1 >> 4) & 0xF) == 0xC && (hw2 & 0x8000) == 0) {
    uint32_t imm4 = hw1 & 0xF;
    uint32_t imm3 = (hw2 >> 12) & 0x7;
    uint32_t rd = (hw2 >> 8) & 0xF;
    uint32_t imm8 = hw2 & 0xFF;
    c->r[rd] = (c->r[rd] & 0xFFFF) | (((imm4 << 12) | (imm3 << 8) | imm8) << 16);
    return true;
  }
  return false;
}

/* ------------------------------- entry ---------------------------------- */

/* Thumb-2 single load/store (LDR/STR/LDRB/STRB/LDRH/STRH/LDRSB/LDRSH). */
static bool thumb_ldst_single(Cpu *c, uint16_t hw1, uint16_t hw2, gaddr pc) {
  uint32_t op = (hw1 >> 4) & 0x1F;
  uint32_t rn = hw1 & 0xF;
  uint32_t rt = (hw2 >> 12) & 0xF;
  bool imm12 = (op & 0x8) != 0;
  uint32_t kind = op & 0x7;
  bool is_load = (kind & 1) != 0;
  bool is_signed = (op & 0x10) != 0;
  uint32_t base = (rn == 15) ? ((pc + 4) & ~3u) : c->r[rn];
  gaddr addr;
  uint32_t writeback = 0;

  if (imm12) {
    addr = base + (hw2 & 0xFFF);
  } else if (hw2 & 0x0800) {
    uint32_t p = (hw2 >> 10) & 1, u = (hw2 >> 9) & 1, w = (hw2 >> 8) & 1;
    uint32_t imm8 = hw2 & 0xFF;
    uint32_t delta = u ? imm8 : (uint32_t)(-(int32_t)imm8);
    addr = p ? base + delta : base;
    if (!p || w) writeback = delta;
  } else {
    uint32_t rm = hw2 & 0xF;
    uint32_t shift = (hw2 >> 4) & 3;
    uint32_t v = (rm == 15) ? (pc + 4) : c->r[rm];
    addr = base + (v << shift);
  }

  if (kind <= 1) {
    if (is_load) {
      uint8_t v = mem_r8(c, addr);
      c->r[rt] = (is_signed ? (uint32_t)(int32_t)(int8_t)v : (uint32_t)v);
    } else {
      mem_w8(c, addr, (uint8_t)c->r[rt]);
    }
  } else if (kind <= 3) {
    if (is_load) {
      uint16_t v = mem_r16(c, addr);
      c->r[rt] = (is_signed ? (uint32_t)(int32_t)(int16_t)v : (uint32_t)v);
    } else {
      mem_w16(c, addr, (uint16_t)c->r[rt]);
    }
  } else {
    if (is_load) c->r[rt] = mem_r32(c, addr);
    else mem_w32(c, addr, c->r[rt]);
  }

  if (writeback && rn != 15) c->r[rn] = base + writeback;
  if (is_load && rt == 15) {
    uint32_t target = c->r[15];
    if (target & 1) c->cpsr |= CPSR_T; else c->cpsr &= ~CPSR_T;
    c->r[15] = target & ~1u;
  }
  return true;
}

bool thumb_step(Cpu *c) {
  gaddr pc = c->r[15];
  HleFn hook;
  const char *hook_name = NULL;
  if (hle_hook_lookup_named(pc, &hook, &hook_name)) {
    hle_invoke_hook(c, hook, hook_name);
    return true;
  }
  uint16_t hw1 = mem_r16(c, pc);
  if (c->fault[0]) return false;

  /* IT block: a conditional instruction inside the block. */
  bool cond_ok = true;
  uint32_t size = 2;
  /* Thumb-2 32-bit instructions have hw1[15:11] = 11101, 11110 or 11111, i.e.
   * 0xE800..0xFFFF. Testing for 11111 alone missed BL/B.W/MOVW (11110) and the
   * LDM/STM group (11101), which then decoded as 16-bit garbage. */
  bool wide = (hw1 & 0xF800) >= 0xE800;
  if (c->itstate) {
    cond_ok = cond_passed(c, c->itstate >> 4);
    size = wide ? 4 : 2;
  } else if (wide) {
    size = 4; /* Thumb-2 32-bit instruction */
  }

  if (!cond_ok) {
    c->r[15] = pc + size;
    thumb_it_advance(c);
    return true;
  }

  bool ok;
  if (size == 4) {
    uint16_t hw2 = mem_r16(c, pc + 2);
    if (c->fault[0]) return false;
    uint32_t word = ((uint32_t)hw1 << 16) | hw2;
    /* VFP load/store in Thumb encoding shares the ARM encoding space. */
    if ((hw1 & 0x0E00) == 0x0C00 && (hw2 & 0x0E00) == 0x0A00) {
      ok = vfp_exec(c, word, pc);
    } else if ((hw1 & 0xF800) == 0xE800 || (hw1 & 0xF800) == 0xE900) {
      /* LDM/STM (including PUSH.W/POP.W with SP). */
      bool l = (hw1 & 0x10) != 0;
      bool w = (hw1 & 0x20) != 0;
      uint32_t rn = hw1 & 0xF;
      uint32_t list = hw2;
      int count = __builtin_popcount(list);
      gaddr base = c->r[rn];
      bool db = (hw1 & 0x0100) != 0;
      gaddr addr = db ? base - (gaddr)(count * 4) : base;
      bool branch = false;
      uint32_t target = 0;
      for (int i = 0; i < 16; i++) {
        if (!(list & (1u << i))) continue;
        if (l) {
          uint32_t v = mem_r32(c, addr);
          if (i == 15) { branch = true; target = v; }
          else c->r[i] = v;
        } else {
          mem_w32(c, addr, c->r[i]);
        }
        addr += 4;
      }
      if (w && rn != 15) c->r[rn] = db ? base - (gaddr)(count * 4) : base + (gaddr)(count * 4);
      if (branch) { c->cpsr |= CPSR_T; c->r[15] = target & ~1u; }
      ok = true;
    } else if ((hw1 & 0xFE00) == 0xF800 || (hw1 & 0xFE00) == 0xF900) {
      ok = thumb_ldst_single(c, hw1, hw2, pc);
    } else {
      ok = thumb2_exec(c, hw1, hw2, pc);
    }
    if (ok && c->r[15] == pc) c->r[15] = pc + 4;
  } else {
    ok = thumb1_exec(c, hw1, pc);
    if (ok && c->r[15] == pc) c->r[15] = pc + 2;
  }
  thumb_it_advance(c);
  if (!ok) {
    snprintf(c->fault, sizeof(c->fault), "unsupported Thumb instruction %04x at %08x", hw1, pc);
    c->fault_pc = pc;
  }
  return ok;
}

