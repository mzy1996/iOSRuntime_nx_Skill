/**
 * @file cpu_arm.c
 * @brief ARMv7-A interpreter: core state, run loop and ARM-mode decoding.
 *
 * The interpreter executes the guest on the host CPU. Guest state is tiny
 * (16 general registers, 32 VFP double registers, CPSR/FPSCR), so the whole
 * machine lives in `Cpu`. Every instruction handler updates `c->r[15]`;
 * `arm_step()` pre-sets it to pc+4 and handlers override it for branches.
 *
 * Imported functions are intercepted by address range (GUEST_THUNK_BASE):
 * when the program counter enters a thunk, `hle_invoke()` runs the native
 * handler and resumes at the link register, exactly like a `blx` to a native
 * function.
 */
#include "cpu_internal.h"

static void pc_sample_record(gaddr pc);
gaddr g_last_pc;
#include "iosrt/hle.h"
#include "iosrt/platform.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

GuestMem *g_guest_mem = NULL;
uint64_t g_global_insn_limit = 0;
uint64_t g_global_insn_count = 0;
Cpu *g_cpu = NULL;

/* ------------------------------------------------------------------------- */
/* Lifecycle                                                                  */
/* ------------------------------------------------------------------------- */

Cpu *cpu_create(void) {
  Cpu *c = (Cpu *)calloc(1, sizeof(Cpu));
  if (!c) return NULL;
  cpu_reset(c, GUEST_IMAGE_BASE, 0);
  return c;
}

void cpu_destroy(Cpu *c) { free(c); }

void cpu_reset(Cpu *c, gaddr entry, gaddr sp) {
  memset(c->r, 0, sizeof(c->r));
  c->r[15] = entry;
  c->r[13] = sp;
  c->cpsr = CPSR_MODE_USER | CPSR_I | CPSR_F;
  memset(&c->vfp, 0, sizeof(c->vfp));
  vfp_reset(c);
  c->fault[0] = 0;
  c->halted = false;
  c->exit_code = 0;
  c->insns = 0;
  c->call_depth = 0;
}

/* ------------------------------------------------------------------------- */
/* Memory API used by HLE handlers                                            */
/* ------------------------------------------------------------------------- */

uint32_t cpu_read32(Cpu *c, gaddr addr) { return mem_r32(c, addr); }
uint16_t cpu_read16(Cpu *c, gaddr addr) { return mem_r16(c, addr); }
uint8_t cpu_read8(Cpu *c, gaddr addr) { return mem_r8(c, addr); }
void cpu_write32(Cpu *c, gaddr addr, uint32_t v) { mem_w32(c, addr, v); }
void cpu_write16(Cpu *c, gaddr addr, uint16_t v) { mem_w16(c, addr, v); }
void cpu_write8(Cpu *c, gaddr addr, uint8_t v) { mem_w8(c, addr, v); }

char *cpu_read_cstr(Cpu *c, gaddr addr, char *out, size_t outsize) {
  if (!out || outsize == 0) return out;
  size_t i = 0;
  for (; i + 1 < outsize; i++) {
    if (addr + i >= g_guest_mem->size) break;
    char ch = (char)g_guest_mem->arena[addr + i];
    out[i] = ch;
    if (!ch) return out;
  }
  out[i] = 0;
  return out;
}

uint32_t cpu_arg(Cpu *c, int index) {
  if (index < 4) return c->r[index];
  return mem_r32(c, c->r[13] + (gaddr)(index - 4) * 4);
}

void cpu_set_result(Cpu *c, uint32_t value) { c->r[0] = value; }
void cpu_set_result64(Cpu *c, uint64_t value) {
  c->r[0] = (uint32_t)value;
  c->r[1] = (uint32_t)(value >> 32);
}

void cpu_dump(Cpu *c, const char *tag) {
  LOGI("cpu", "%s pc=%08x sp=%08x lr=%08x cpsr=%08x", tag, c->r[15], c->r[13], c->r[14], c->cpsr);
  LOGI("cpu", "  r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x", c->r[0],
       c->r[1], c->r[2], c->r[3], c->r[4], c->r[5], c->r[6], c->r[7]);
  LOGI("cpu", "  r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x", c->r[8], c->r[9], c->r[10],
       c->r[11], c->r[12]);
}

/* ------------------------------------------------------------------------- */
/* Interpreter loop                                                           */
/* ------------------------------------------------------------------------- */

/* Optional instruction history for post-mortem diagnosis (ZI_TRACE_PC). */
#define PC_HISTORY 384
static gaddr g_pc_hist[PC_HISTORY];
static uint32_t g_insn_hist[PC_HISTORY];
static int g_pc_pos;
static bool g_trace_ready, g_trace_enabled;

static void pc_history_record(Cpu *c, gaddr pc) {
  if (!g_trace_ready) {
    g_trace_enabled = getenv("ZI_TRACE_PC") != NULL;
    g_trace_ready = true;
  }
  if (!g_trace_enabled) return;
  g_pc_hist[g_pc_pos] = pc;
  g_insn_hist[g_pc_pos] = (c->cpsr & CPSR_T) ? mem_r16(c, pc) : mem_r32(c, pc);
  g_pc_pos = (g_pc_pos + 1) % PC_HISTORY;
}

void pc_history_dump(void) {
  if (!g_trace_enabled) return;
  LOGW("cpu", "instruction history (last %d):", PC_HISTORY < 64 ? PC_HISTORY : 64);
  for (int i = 0; i < 64; i++) {
    int idx = (g_pc_pos - 64 + i + PC_HISTORY * 2) % PC_HISTORY;
    LOGW("cpu", "  %08x: %08x", g_pc_hist[idx], g_insn_hist[idx]);
  }
}

static inline void report_fault(Cpu *c) {
  if (c->fault[0]) {
    /* ZI_FAULT_DUMP: dump the object in r0 and its vtable for offline analysis. */
    {
      static int mode = -1;
      if (mode < 0) mode = getenv("ZI_FAULT_DUMP") ? 1 : 0;
      if (mode && g_guest_mem) {
        uint32_t sl = c->r[10];
        if (sl + 0x40 < g_guest_mem->size) {
          uint32_t svt = *(uint32_t *)(g_guest_mem->arena + sl);
          LOGE("cpu", "FAULT sl=%08x vtable=%08x", sl, svt);
          for (int i = 0; i < 10; i++)
            LOGE("cpu", "  sl+%02x = %08x", i * 4, *(uint32_t *)(g_guest_mem->arena + sl + i * 4));
        }
        {
          uint32_t p0 = c->r[10];
          if (p0 + 0x10 < g_guest_mem->size) {
            uint32_t q = *(uint32_t *)(g_guest_mem->arena + p0 + 0xc);
            if (q + 8 < g_guest_mem->size) {
              uint32_t qvt = *(uint32_t *)(g_guest_mem->arena + q);
              LOGE("cpu", "FAULT [sl+0xc]=%08x vtable=%08x", q, qvt);
              if (qvt + 0x200 < g_guest_mem->size) {
                LOGE("cpu", "  slot+0x158=%08x slot+0x10=%08x",
                     *(uint32_t *)(g_guest_mem->arena + qvt + 0x158),
                     *(uint32_t *)(g_guest_mem->arena + qvt + 0x10));
              }
            }
          }
        }
        {
          uint32_t drv = c->r[10];
          if (drv + 0x60 < g_guest_mem->size) {
            uint32_t q = *(uint32_t *)(g_guest_mem->arena + drv + 0xc);
            if (q + 0x60 < g_guest_mem->size) {
              uint32_t data = *(uint32_t *)(g_guest_mem->arena + q + 0x48);
              uint32_t count = *(uint32_t *)(g_guest_mem->arena + q + 0x50);
              LOGE("cpu", "FAULT driver=%08x table_data=%08x count=%u", q, data, count);
              if (data + 0x60 < g_guest_mem->size) {
                uint32_t e0 = *(uint32_t *)(g_guest_mem->arena + data + 0x20);
                uint32_t e1 = *(uint32_t *)(g_guest_mem->arena + data + 0x44);
                LOGE("cpu", "  entry0.renderer=%08x entry1.renderer=%08x", e0, e1);
              }
            }
          }
        }
        uint32_t obj = c->r[0];
        if (obj + 0x40 < g_guest_mem->size) {
          uint32_t vt = *(uint32_t *)(g_guest_mem->arena + obj);
          LOGE("cpu", "FAULT obj=%08x vtable=%08x", obj, vt);
          for (int i = 0; i < 12; i++)
            LOGE("cpu", "  obj+%02x = %08x", i * 4,
                 *(uint32_t *)(g_guest_mem->arena + obj + i * 4));
          if (vt + 0x40 < g_guest_mem->size) {
            for (int i = 0; i < 10; i++)
              LOGE("cpu", "  vt+%02x = %08x", i * 4,
                   *(uint32_t *)(g_guest_mem->arena + vt + i * 4));
          }
        }
      }
    }
    LOGE("cpu", "%s", c->fault);
    cpu_dump(c, "fault");
    pc_history_dump();
    hle_dump_history();
    c->fault[0] = 0;
  }
}

CpuStop cpu_run(Cpu *c, gaddr until_pc, uint64_t budget) {
  uint64_t left = budget;
  /* Optional global instruction cap (used by the host harness to bound
   * run-time loops that live inside timer callbacks). */
  extern uint64_t g_global_insn_limit;
  extern uint64_t g_global_insn_count;
  bool capped = g_global_insn_limit != 0;
  for (;;) {
    gaddr pc = c->r[15];
    if (__builtin_expect(pc >= GUEST_THUNK_BASE, 0)) {
      if (pc < GUEST_THUNK_LIMIT) {
        hle_invoke(c, pc);
        continue;
      }
      if (pc == until_pc) return CPU_STOP_RETURN;
      if (pc >= GUEST_RET_BASE && pc < GUEST_RET_LIMIT) {
        if (pc == until_pc) return CPU_STOP_RETURN;
        snprintf(c->fault, sizeof(c->fault), "stray return to sentinel %08x (depth %d)", pc,
                 c->call_depth);
        report_fault(c);
        return CPU_STOP_FAULT;
      }
      snprintf(c->fault, sizeof(c->fault), "pc out of range: %08x (lr %08x)", pc, c->r[14]);
      report_fault(c);
      return CPU_STOP_FAULT;
    }
    if (__builtin_expect(pc == until_pc, 0)) return CPU_STOP_RETURN;
    if (c->halted) return CPU_STOP_HALT;

    /* ZI_NAN_WATCH: scan the VFP register file for the first non-finite value
     * and report the instruction history that produced it. */
    {
      static int nmode = -1;
      static uint64_t next_check;
      static int hits;
      if (nmode < 0) {
        nmode = getenv("ZI_NAN_WATCH") ? 1 : 0;
        next_check = 1000;
      }
      if (nmode && hits < 2 && ++next_check >= 4) {
        next_check = 0;
        for (int i = 0; i < 64; i++) {
          uint32_t bits = c->vfp.u[i];
          uint32_t exp = (bits >> 23) & 0xFF;
          if (exp == 0xFF) {
            /* A lane of a finite double is not a float: report the containing
             * doubleword as well, so 0xFFFFFFF7 (the low half of ~1.0) is not
             * mistaken for a NaN produced by the float path. */
            uint32_t lo = c->vfp.u[i & ~1], hi = c->vfp.u[i | 1];
            uint64_t dbits = (uint64_t)lo | ((uint64_t)hi << 32);
            double dd;
            memcpy(&dd, &dbits, sizeof dd);
            hits++;
            LOGW("cpu", "NON-FINITE s%d = %08x at pc=%08x lr=%08x (d%d = %08x%08x, double %g)",
                 i, bits, pc, c->r[14], i >> 1, hi, lo, dd);
            LOGW("cpu", "  regs r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x",
                 c->r[0], c->r[1], c->r[2], c->r[3], c->r[4], c->r[5], c->r[6], c->r[7]);
            pc_history_dump();
            break;
          }
        }
      }
    }
    /* ZI_WATCH_NAMES: scan guest memory for decrypted asset names. */
    {
      static int nmode = -1, hits;
      static uint64_t next_scan;
      if (nmode < 0) {
        nmode = getenv("ZI_WATCH_NAMES") ? 1 : 0;
        next_scan = 500000;
      }
      if (nmode && hits < 6 && pc) {
        extern uint64_t g_global_insn_count;
        if (g_global_insn_count >= next_scan) {
          next_scan = g_global_insn_count + 500000;
          if (g_guest_mem) {
            const char *pat[4] = {"menu", "sprite", "texture", ".gt"};
            uint8_t *a = g_guest_mem->arena;
            size_t n = g_guest_mem->size;
            for (size_t off = 0x01000000; off + 16 < n; off += 4) {
              for (int k = 0; k < 4; k++) {
                size_t len = strlen(pat[k]);
                if (a[off] == (uint8_t)pat[k][0] && memcmp(a + off, pat[k], len) == 0) {
                  hits++;
                  LOGW("cpu", "NAME HIT at %08zx: %s", off, pat[k]);
                  k = 4;
                }
              }
            }
          }
        }
      }
    }
    g_last_pc = pc;
    /* ZI_WATCH_VAL=<hex>: report every change of a guest word, whatever wrote it. */
    {
      static gaddr vaddr = 1;
      static uint32_t vprev;
      static int vhits;
      if (vaddr == 1) {
        const char *e = getenv("ZI_WATCH_VAL");
        vaddr = e ? (gaddr)strtoul(e, NULL, 0) : 0;
        if (vaddr && g_guest_mem) vprev = *(uint32_t *)(g_guest_mem->arena + vaddr);
      }
      if (vaddr && g_guest_mem && vhits < 12) {
        uint32_t v = *(uint32_t *)(g_guest_mem->arena + vaddr);
        if (v != vprev) {
          vhits++;
          LOGW("cpu", "WATCH_VAL %08x: %08x -> %08x at pc=%08x lr=%08x", vaddr, vprev, v, pc,
               c->r[14]);
          vprev = v;
        }
      }
    }
    pc_history_record(c, pc);
    /* ZI_TRAP_PC0: log the caller whenever execution reaches address 0 (a null
     * function pointer), which is otherwise hard to attribute. */
    if (pc == 0 && getenv("ZI_TRAP_PC0")) {
      static int shown;
      if (shown < 4) {
        shown++;
        LOGW("cpu", "jump to 0: lr=%08x r0=%08x r1=%08x r2=%08x r3=%08x",
             (unsigned)c->r[14], (unsigned)c->r[0], (unsigned)c->r[1], (unsigned)c->r[2],
             (unsigned)c->r[3]);
      }
    }
    {
      static gaddr wp = 1; /* ZI_WATCH_PC=<hex>: log first hits of one address */
      static int wcount;
      if (wp == 1) {
        const char *e = getenv("ZI_WATCH_PC");
        wp = e ? (gaddr)strtoul(e, NULL, 0) : 0;
      }
      if (wp && pc == wp) {
        /* ZI_WATCH_DUMP="hit:addr:len:path" dumps guest memory at that hit. */
        static int dinit; static long dhit; static gaddr daddr; static long dlen; static char dpath[256];
        static long dcount;
        if (!dinit) {
          dinit = 1;
          const char *e = getenv("ZI_WATCH_DUMP");
          if (e) {
            dhit = strtol(e, (char **)&e, 0); if (*e == ':') e++;
            daddr = (gaddr)strtoul(e, (char **)&e, 0); if (*e == ':') e++;
            dlen = strtol(e, (char **)&e, 0); if (*e == ':') e++;
            snprintf(dpath, sizeof dpath, "%s", e);
          }
        }
        if (dhit > 0 && ++dcount == dhit) {
          FILE *df = fopen(dpath, "wb");
          if (df && g_guest_mem && daddr + (size_t)dlen <= g_guest_mem->size) {
            fwrite(g_guest_mem->arena + daddr, 1, (size_t)dlen, df);
            LOGW("cpu", "WATCH_DUMP hit %ld -> %s (%ld bytes at %08x)", dhit, dpath, dlen, daddr);
          }
          if (df) fclose(df);
        }
      }
      {
        static int wmax = -1;
        if (wmax < 0) {
          const char *e = getenv("ZI_WATCH_MAX");
          wmax = e ? atoi(e) : 8;
        }
        if (wp && pc == wp && wcount <= wmax) {
        wcount++;
        {
          static int dmode = -1;
          if (dmode < 0) dmode = getenv("ZI_WATCH_DUMPBUF") ? 1 : 0;
          if (dmode && g_guest_mem) {
            uint32_t buf = 0;
            /* the buffer pointer lives at [sp+4] for CStringTable::Load */
            buf = *(uint32_t *)(g_guest_mem->arena + c->r[13] + 4);
            if (buf + 64 < g_guest_mem->size) {
              LOGW("cpu", "  buf %08x: %08x %08x %08x %08x", buf,
                   *(uint32_t *)(g_guest_mem->arena + buf),
                   *(uint32_t *)(g_guest_mem->arena + buf + 4),
                   *(uint32_t *)(g_guest_mem->arena + buf + 8),
                   *(uint32_t *)(g_guest_mem->arena + buf + 12));
            }
          }
        }
        {
          static int tmode = -1;
          if (tmode < 0) tmode = getenv("ZI_WATCH_DUMPR3") ? 1 : 0;
          if (tmode && g_guest_mem) {
            uint32_t b = c->r[3];
            if (b && b + 0x80 < g_guest_mem->size) {
              for (int i = 0; i < 32; i++)
                LOGW("cpu", "  entry+%02x = %08x", i * 4, *(uint32_t *)(g_guest_mem->arena + b + i * 4));
            }
          }
        }
        {
          static int rmode = -1;
          if (rmode < 0) rmode = getenv("ZI_WATCH_DUMPR1") ? 1 : 0;
          if (rmode && g_guest_mem) {
            uint32_t b = c->r[1];
            if (b && b + 32 < g_guest_mem->size) {
              LOGW("cpu", "  r1 buf %08x: %08x %08x %08x %08x %08x %08x", b,
                   *(uint32_t *)(g_guest_mem->arena + b),
                   *(uint32_t *)(g_guest_mem->arena + b + 4),
                   *(uint32_t *)(g_guest_mem->arena + b + 8),
                   *(uint32_t *)(g_guest_mem->arena + b + 12),
                   *(uint32_t *)(g_guest_mem->arena + b + 16),
                   *(uint32_t *)(g_guest_mem->arena + b + 20));
            }
          }
        }
        {
          static int dmode = -1;
          if (dmode < 0) dmode = getenv("ZI_WATCH_DUMPOBJ") ? 1 : 0;
          if (dmode && g_guest_mem) {
            uint32_t o = c->r[0];
            if (o + 0x40 < g_guest_mem->size) {
              LOGW("cpu", "  obj %08x:", o);
              for (int i = 0; i < 12; i++)
                LOGW("cpu", "    +%02x = %08x", i * 4, *(uint32_t *)(g_guest_mem->arena + o + i * 4));
            }
          }
        }
        /* ZI_WATCH_DUMP_REG="hit:reg:len:path": dump guest memory pointed at
         * by a register on a given watch hit (for objects with dynamic
         * addresses). */
        {
          const char *spec = getenv("ZI_WATCH_DUMP_REG");
          if (spec && g_guest_mem) {
            long hit = strtol(spec, (char **)&spec, 0);
            if (*spec == ':') spec++;
            int reg = (int)strtol(spec, (char **)&spec, 0);
            if (*spec == ':') spec++;
            long len = strtol(spec, (char **)&spec, 0);
            if (*spec == ':') spec++;
            if (hit == (long)wcount && reg >= 0 && reg < 16 && len > 0 && len <= 0x1000) {
              gaddr base = c->r[reg];
              if (base + (gaddr)len <= g_guest_mem->size) {
                FILE *df = fopen(spec, "wb");
                if (df) {
                  fwrite(g_guest_mem->arena + base, 1, (size_t)len, df);
                  fclose(df);
                  LOGW("cpu", "  dumped %ld bytes at %08x (r%d) to %s", len, base, reg, spec);
                }
              }
            }
          }
        }
        /* ZI_WSTACK=1: log the first four stack words of the watch hit. */
        if (getenv("ZI_WSTACK") && g_guest_mem) {
          uint32_t sp = c->r[13];
          uint32_t w[4] = {0, 0, 0, 0};
          void *hp = g2h(g_guest_mem, sp);
          if (hp) memcpy(w, hp, sizeof w);
          LOGW("cpu", "  stack: %08x %08x %08x %08x", w[0], w[1], w[2], w[3]);
        }
        /* ZI_WPTR=<reg>: log the UTF-32 string pointed at by that register. */
        {
          const char *wp = getenv("ZI_WPTR");
          if (wp && g_guest_mem) {
            int r = (int)strtol(wp, NULL, 0);
            if (r < 0 || r > 15) r = 1;
            gaddr p0 = c->r[r];
            char buf[256];
            int off = 0;
            buf[0] = 0;
            for (int i = 0; i < 16 && p0; i++) {
              void *cp = g2h(g_guest_mem, p0 + (gaddr)i * 4);
              uint32_t ch = 0;
              if (!cp) break;
              memcpy(&ch, cp, 4);
              if (!ch) break;
              off += snprintf(buf + off, sizeof(buf) - (size_t)off, "%x ", ch);
              if (off > 200) break;
            }
            LOGW("cpu", "  wptr[r%d]=%s", r, buf);
          }
        }
        /* ZI_WSTR=<reg>: log the irr::core::string<wchar_t> held in that
         * register ({data,len,...}: data at +0, used at +8). */
        {
          const char *ws = getenv("ZI_WSTR");
          if (ws && g_guest_mem) {
            int r = (int)strtol(ws, NULL, 0);
            if (r < 0 || r > 15) r = 1;
            gaddr sp = c->r[r];
            void *hp = g2h(g_guest_mem, sp);
            if (hp) {
              uint32_t data = 0, len = 0;
              memcpy(&data, hp, 4);
              memcpy(&len, (uint8_t *)hp + 8, 4);
              if (len > 24) len = 24;
              char buf[256];
              int off = 0;
              buf[0] = 0;
              for (uint32_t i = 0; i < len && data; i++) {
                void *cp = g2h(g_guest_mem, data + i * 4);
                uint32_t ch = 0;
                if (!cp) break;
                memcpy(&ch, cp, 4);
                off += snprintf(buf + off, sizeof(buf) - (size_t)off, "%x ", ch);
                if (off > 200) break;
              }
              LOGW("cpu", "  wstr[r%d]=%s", r, buf);
            }
          }
        }
        LOGW("cpu", "WATCH_PC hit %d at pc=%08x lr=%08x cpsr=%08x r0=%08x r1=%08x r2=%08x r3=%08x",
             wcount, pc, c->r[14], c->cpsr, c->r[0], c->r[1], c->r[2], c->r[3]);
        LOGW("cpu", "  r4=%08x r5=%08x r6=%08x r7=%08x r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x sp=%08x",
             c->r[4], c->r[5], c->r[6], c->r[7], c->r[8], c->r[9], c->r[10], c->r[11], c->r[12],
             c->r[13]);
        {
          /* ZI_WATCH_VFP: dump the VFP register file (as 64-bit D registers). */
          static int vmode = -1;
          if (vmode < 0) vmode = getenv("ZI_WATCH_VFP") ? 1 : 0;
          if (vmode) {
            for (int i = 0; i < 16; i++)
              LOGW("cpu", "  d%-2d = %08x %08x", i, c->vfp.u[(i * 2 + 1) & 63],
                   c->vfp.u[(i * 2) & 63]);
          }
        }
        {
          /* ZI_WATCH_STACK="off:bytes": dump guest memory at sp + off. */
          static int smode2 = -2;
          static long soff, slen;
          if (smode2 == -2) {
            smode2 = 0;
            const char *e = getenv("ZI_WATCH_STACK");
            if (e) {
              soff = strtol(e, (char **)&e, 0);
              if (*e == ':') e++;
              slen = strtol(e, NULL, 0);
              if (slen > 0 && slen <= 512) smode2 = 1;
            }
          }
          if (smode2 && g_guest_mem) {
            uint32_t base = c->r[13] + (uint32_t)soff;
            for (long off = 0; off + 16 <= slen; off += 16) {
              uint32_t a = base + (uint32_t)off;
              if (a + 16 <= g_guest_mem->size)
                LOGW("cpu", "  [sp%+ld] %08x: %08x %08x %08x %08x", soff + off, a,
                     *(uint32_t *)(g_guest_mem->arena + a),
                     *(uint32_t *)(g_guest_mem->arena + a + 4),
                     *(uint32_t *)(g_guest_mem->arena + a + 8),
                     *(uint32_t *)(g_guest_mem->arena + a + 12));
            }
          }
        }
        {
          static int smode = -1;
          if (smode < 0) smode = getenv("ZI_WATCH_STR") ? 1 : 0;
          if (smode && g_guest_mem) {
            for (int k = 0; k < 4; k++) {
              uint32_t p = c->r[k];
              if (p && p < g_guest_mem->size) {
                char *str = (char *)(g_guest_mem->arena + p);
                size_t len = strnlen(str, 64);
                if (len > 2) {
                  char tmp[68];
                  memcpy(tmp, str, len);
                  tmp[len] = 0;
                  int printable = 1;
                  for (size_t i = 0; i < len; i++)
                    if ((unsigned char)tmp[i] < 32 || (unsigned char)tmp[i] > 126) printable = 0;
                  if (printable) LOGW("cpu", "  r%d -> \"%s\"", k, tmp);
                }
              }
            }
          }
        }
        }
      }
    }
    {
      static uint64_t sample_tick;
      static int smode = -1;
      if (smode < 0) smode = getenv("ZI_PC_SAMPLE") ? 1 : 0;
      if (smode && ++sample_tick >= 4096) {
        sample_tick = 0;
        pc_sample_record(pc);
      }
    }
    /* ZI_WATCH_PK: periodically look for a decrypted ZIP signature in guest
     * memory. This proves whether the game decrypts data.pack before its ZIP
     * reader sees it, and where the result lands. */
    {
      static int wmode = -1;
      static uint64_t next_scan;
      static int hits;
      if (wmode < 0) {
        wmode = getenv("ZI_WATCH_PK") ? 1 : 0;
        next_scan = 200000;
      }
      if (wmode && hits < 8 && pc != 0) {
        extern uint64_t g_global_insn_count;
        if (g_global_insn_count >= next_scan) {
          next_scan = g_global_insn_count + 100000;
          if (g_guest_mem) {
            const uint8_t sig[4] = {0x50, 0x4B, 0x03, 0x04};
            uint8_t *a = g_guest_mem->arena;
            size_t n = g_guest_mem->size;
            for (size_t off = 0x01000000; off + 4 < n; off += 4) {
              if (a[off] == sig[0] && memcmp(a + off, sig, 4) == 0) {
                hits++;
                LOGW("cpu", "PK signature at %08zx (insn %llu): %02x %02x %02x %02x %02x %02x %02x %02x",
                     off, (unsigned long long)g_global_insn_count, a[off], a[off + 1], a[off + 2],
                     a[off + 3], a[off + 4], a[off + 5], a[off + 6], a[off + 7]);
                break;
              }
            }
          }
        }
      }
    }
    bool ok;
    if (c->cpsr & CPSR_T) {
      ok = thumb_step(c);
    } else {
      ok = arm_step(c);
    }
    c->insns++;
    if (capped && ++g_global_insn_count > g_global_insn_limit) {
      LOGW("cpu", "global instruction limit reached (%llu)", (unsigned long long)g_global_insn_limit);
      return CPU_STOP_BUDGET;
    }
    if (__builtin_expect(!ok || c->fault[0], 0)) {
      report_fault(c);
      return CPU_STOP_FAULT;
    }
    if (budget && --left == 0) return CPU_STOP_BUDGET;
  }
}

/* Run until the current function returns to its caller. */
static CpuStop run_until_return(Cpu *c, gaddr ret) { return cpu_run(c, ret, 0); }

uint32_t cpu_call(Cpu *c, gaddr fn, int nargs, const uint32_t *args) {
  if (!fn) {
    LOGW("cpu", "cpu_call(NULL)");
    return 0;
  }
  uint32_t saved[16];
  memcpy(saved, c->r, sizeof(saved));
  uint32_t saved_cpsr = c->cpsr;
  gaddr saved_fault_pc = c->fault_pc;

  int stack_args = nargs > 4 ? nargs - 4 : 0;
  gaddr sp = c->r[13];
  if (stack_args) {
    sp -= (gaddr)stack_args * 4;
    sp &= ~7u;
    for (int i = 0; i < stack_args; i++) mem_w32(c, sp + (gaddr)i * 4, args[4 + i]);
  }
  sp &= ~7u;
  for (int i = 0; i < 4; i++) c->r[i] = (i < nargs) ? args[i] : 0;
  c->r[13] = sp;
  gaddr ret = GUEST_RET_BASE + (gaddr)(c->call_depth + 1) * 8;
  c->r[14] = ret;
  c->r[15] = fn & ~1u;
  if (fn & 1) c->cpsr |= CPSR_T; else c->cpsr &= ~CPSR_T;
  c->call_depth++;
  CpuStop stop = run_until_return(c, ret);
  c->call_depth--;
  uint32_t result = c->r[0];
  memcpy(c->r, saved, sizeof(saved));
  c->cpsr = saved_cpsr;
  c->fault_pc = saved_fault_pc;
  c->r[0] = result;
  if (stop == CPU_STOP_FAULT) {
    LOGW("cpu", "guest call %08x faulted: %s (pc=%08x addr=%08x write=%d lr=%08x)", fn, c->fault,
         c->fault_pc, c->fault_addr, (int)c->fault_is_write, c->r[14]);
    if (getenv("ZI_FAULT_HISTORY")) {
      extern void pc_history_dump(void);
      pc_history_dump();
    }
  }
  return result;
}

uint64_t cpu_call64(Cpu *c, gaddr fn, int nargs, const uint32_t *args) {
  uint32_t saved[16];
  memcpy(saved, c->r, sizeof(saved));
  uint32_t saved_cpsr = c->cpsr;
  int stack_args = nargs > 4 ? nargs - 4 : 0;
  gaddr sp = c->r[13];
  if (stack_args) {
    sp -= (gaddr)stack_args * 4;
    sp &= ~7u;
    for (int i = 0; i < stack_args; i++) mem_w32(c, sp + (gaddr)i * 4, args[4 + i]);
  }
  sp &= ~7u;
  for (int i = 0; i < 4; i++) c->r[i] = (i < nargs) ? args[i] : 0;
  c->r[13] = sp;
  gaddr ret = GUEST_RET_BASE + (gaddr)(c->call_depth + 1) * 8;
  c->r[14] = ret;
  c->r[15] = fn & ~1u;
  if (fn & 1) c->cpsr |= CPSR_T; else c->cpsr &= ~CPSR_T;
  c->call_depth++;
  CpuStop stop = run_until_return(c, ret);
  c->call_depth--;
  uint64_t result = (uint64_t)c->r[0] | ((uint64_t)c->r[1] << 32);
  memcpy(c->r, saved, sizeof(saved));
  c->cpsr = saved_cpsr;
  c->r[0] = (uint32_t)result;
  c->r[1] = (uint32_t)(result >> 32);
  if (stop == CPU_STOP_FAULT) LOGW("cpu", "guest call64 %08x faulted", fn);
  return result;
}

uint32_t cpu_invoke(Cpu *c, gaddr fn, int nargs, ...) {
  uint32_t args[16] = {0};
  va_list ap;
  va_start(ap, nargs);
  for (int i = 0; i < nargs && i < 16; i++) args[i] = va_arg(ap, uint32_t);
  va_end(ap);
  return cpu_call(c, fn, nargs, args);
}

uint64_t cpu_invoke64(Cpu *c, gaddr fn, int nargs, ...) {
  uint32_t args[16] = {0};
  va_list ap;
  va_start(ap, nargs);
  for (int i = 0; i < nargs && i < 16; i++) args[i] = va_arg(ap, uint32_t);
  va_end(ap);
  return cpu_call64(c, fn, nargs, args);
}

/* ------------------------------------------------------------------------- */
/* Shared ARM helpers                                                         */
/* ------------------------------------------------------------------------- */

static inline uint32_t read_reg(Cpu *c, int rn, gaddr pc) {
  if (rn == 15) return pc + 8;
  return c->r[rn];
}

static inline void write_reg(Cpu *c, int rd, uint32_t value) { c->r[rd] = value; }

/* 32x32 -> 64 multiply helpers. */
static inline void mul64(uint32_t a, uint32_t b, uint32_t *lo, uint32_t *hi) {
  uint64_t r = (uint64_t)a * (uint64_t)b;
  *lo = (uint32_t)r;
  *hi = (uint32_t)(r >> 32);
}

/* ------------------------------------------------------------------------- */
/* ARM mode: data processing                                                  */
/* ------------------------------------------------------------------------- */

static bool dp_flags(Cpu *c, uint32_t opc, uint32_t a, uint32_t b, uint32_t *out, int carry_in,
                     bool *carry_out, bool *overflow_out) {
  uint64_t r64;
  switch (opc) {
    case 0x0: *out = a & b; *carry_out = carry_in; return true;              /* AND */
    case 0x1: *out = a ^ b; *carry_out = carry_in; return true;              /* EOR */
    case 0x2:                                                                /* SUB */
      *out = a - b;
      *carry_out = a >= b;
      *overflow_out = (((a ^ b) & (a ^ *out)) >> 31) & 1;
      return true;
    case 0x3:                                                                /* RSB */
      *out = b - a;
      *carry_out = b >= a;
      *overflow_out = (((b ^ a) & (b ^ *out)) >> 31) & 1;
      return true;
    case 0x4:                                                                /* ADD */
      r64 = (uint64_t)a + b;
      *out = (uint32_t)r64;
      *carry_out = (r64 >> 32) != 0;
      *overflow_out = (((a ^ *out) & (b ^ *out)) >> 31) & 1;
      return true;
    case 0x5:                                                                /* ADC */
      r64 = (uint64_t)a + b + (uint32_t)carry_in;
      *out = (uint32_t)r64;
      *carry_out = (r64 >> 32) != 0;
      *overflow_out = (((a ^ *out) & (b ^ *out)) >> 31) & 1;
      return true;
    case 0x6: {                                                              /* SBC */
      uint32_t borrow = carry_in ? 0 : 1;
      r64 = (uint64_t)a - b - borrow;
      *out = (uint32_t)r64;
      *carry_out = (uint64_t)a >= (uint64_t)b + borrow;
      *overflow_out = (((a ^ b) & (a ^ *out)) >> 31) & 1;
      return true;
    }
    case 0x7: {                                                              /* RSC */
      uint32_t borrow = carry_in ? 0 : 1;
      r64 = (uint64_t)b - a - borrow;
      *out = (uint32_t)r64;
      *carry_out = (uint64_t)b >= (uint64_t)a + borrow;
      *overflow_out = (((b ^ a) & (b ^ *out)) >> 31) & 1;
      return true;
    }
    case 0x8: *out = a & b; *carry_out = carry_in; return true;              /* TST */
    case 0x9: *out = a ^ b; *carry_out = carry_in; return true;              /* TEQ */
    case 0xA:                                                                /* CMP */
      *out = a - b;
      *carry_out = a >= b;
      *overflow_out = (((a ^ b) & (a ^ *out)) >> 31) & 1;
      return false;
    case 0xB:                                                                /* CMN */
      r64 = (uint64_t)a + b;
      *out = (uint32_t)r64;
      *carry_out = (r64 >> 32) != 0;
      *overflow_out = (((a ^ *out) & (b ^ *out)) >> 31) & 1;
      return false;
    case 0xC: *out = a | b; *carry_out = carry_in; return true;              /* ORR */
    case 0xD: *out = b; *carry_out = carry_in; return true;                  /* MOV */
    case 0xE: *out = a & ~b; *carry_out = carry_in; return true;             /* BIC */
    case 0xF: *out = ~b; *carry_out = carry_in; return true;                 /* MVN */
    default: return false;
  }
}

static void arm_write_pc(Cpu *c, uint32_t value) {
  if (c->cpsr & CPSR_T) c->r[15] = value & ~1u;
  else c->r[15] = value & ~3u;
}

/* Public helper for the Thumb unit. */
void cpu_write_pc(Cpu *c, uint32_t value) { arm_write_pc(c, value); }

static bool arm_dp_common(Cpu *c, uint32_t insn, gaddr pc, uint32_t op2, int shifter_carry) {
  uint32_t opc = (insn >> 21) & 0xFu;
  bool s = (insn & (1u << 20)) != 0;
  int rn = (int)((insn >> 16) & 15);
  int rd = (int)((insn >> 12) & 15);
  uint32_t a = read_reg(c, rn, pc);
  uint32_t out = 0;
  bool carry = shifter_carry != 0;
  bool overflow = false;
  bool logical = dp_flags(c, opc, a, op2, &out, shifter_carry, &carry, &overflow);
  bool writes = (opc < 0x8) || (opc >= 0xC);
  if (s) {
    if (logical) set_nzc(c, out, carry ? 1 : 0);
    else set_nzcv(c, out, carry ? 1 : 0, overflow ? 1 : 0);
  }
  if (writes) {
    if (rd == 15) {
      /* Exception return: S=1 restores CPSR from SPSR before branching. */
      if (s) c->cpsr = c->spsr;
      arm_write_pc(c, out);
    } else {
      c->r[rd] = out;
    }
  }
  return true;
}

static bool arm_dp_register(Cpu *c, uint32_t insn, gaddr pc) {
  int rm = (int)(insn & 15);
  int type = (int)((insn >> 5) & 3);
  uint32_t amount;
  int carry = (c->cpsr & CPSR_C) != 0;
  if (insn & 0x10) {
    int rs = (int)((insn >> 8) & 15);
    amount = read_reg(c, rs, pc) & 0xFF;
  } else {
    amount = (insn >> 7) & 31;
  }
  uint32_t value = read_reg(c, rm, pc);
  uint32_t op2 = (insn & 0x10) ? shift_value_reg(type, amount, value, &carry)
                               : shift_value(type, amount, value, &carry);
  return arm_dp_common(c, insn, pc, op2, carry);
}

static bool arm_dp_immediate(Cpu *c, uint32_t insn, gaddr pc) {
  /* MOVW / MOVT (ARMv7). */
  if ((insn & 0x0FF00000u) == 0x03000000u) {
    int rd = (int)((insn >> 12) & 15);
    uint32_t imm4 = (insn >> 16) & 0xF;
    uint32_t imm12 = insn & 0xFFF;
    uint32_t value = (imm4 << 12) | imm12;
    c->r[rd] = value;
    return true;
  }
  if ((insn & 0x0FF00000u) == 0x03400000u) {
    int rd = (int)((insn >> 12) & 15);
    uint32_t imm4 = (insn >> 16) & 0xF;
    uint32_t imm12 = insn & 0xFFF;
    uint32_t value = (imm4 << 12) | imm12;
    c->r[rd] = (c->r[rd] & 0xFFFF) | (value << 16);
    return true;
  }
  uint32_t imm8 = insn & 0xFF;
  uint32_t rot = ((insn >> 8) & 0xF) * 2;
  uint32_t op2 = ror32(imm8, rot);
  int carry = (c->cpsr & CPSR_C) != 0;
  if (rot) carry = (int)((imm8 >> (rot - 1)) & 1);
  if ((insn & 0x0FF00000u) == 0x03200000u) {
    /* MSR immediate. */
    int mask = (int)((insn >> 16) & 0xF);
    uint32_t value = op2;
    uint32_t new_cpsr = c->cpsr;
    if (mask & 8) new_cpsr = (new_cpsr & ~CPSR_N) | (value & CPSR_N);
    if (mask & 4) new_cpsr = (new_cpsr & ~CPSR_Z) | (value & CPSR_Z);
    if (mask & 2) new_cpsr = (new_cpsr & ~CPSR_C) | (value & CPSR_C);
    if (mask & 1) new_cpsr = (new_cpsr & ~CPSR_V) | (value & CPSR_V);
    c->cpsr = new_cpsr;
    return true;
  }
  return arm_dp_common(c, insn, pc, op2, carry);
}

/* ------------------------------------------------------------------------- */
/* ARM mode: multiply, swap and misc                                          */
/* ------------------------------------------------------------------------- */

static bool arm_multiply(Cpu *c, uint32_t insn) {
  bool accumulate = (insn & (1u << 21)) != 0;
  bool s = (insn & (1u << 20)) != 0;
  int rd = (int)((insn >> 16) & 15);
  int rn = (int)((insn >> 12) & 15);
  int rs = (int)((insn >> 8) & 15);
  int rm = (int)(insn & 15);
  if ((insn & 0x0FF000F0u) == 0x00400090u) {
    /* UMAAL */
    uint64_t acc = ((uint64_t)c->r[rd] << 32) | c->r[rn];
    uint64_t prod = (uint64_t)c->r[rm] * (uint64_t)c->r[rs];
    uint64_t sum = acc + prod;
    c->r[rn] = (uint32_t)sum;
    c->r[rd] = (uint32_t)(sum >> 32);
    return true;
  }
  if ((insn & 0x0F8000F0u) == 0x00800090u) {
    /* Long multiply: UMULL/UMLAL/SMULL/SMLAL.
     * Bit 22 set selects the *signed* forms: UMULL is 0x08..., SMULL is
     * 0x0C... in bits 27:20. */
    bool is_signed = (insn & (1u << 22)) != 0;
    uint32_t lo, hi;
    if (is_signed) {
      int64_t prod = (int64_t)(int32_t)c->r[rm] * (int64_t)(int32_t)c->r[rs];
      if (accumulate) prod += ((int64_t)c->r[rd] << 32) | c->r[rn];
      lo = (uint32_t)prod;
      hi = (uint32_t)((uint64_t)prod >> 32);
    } else {
      uint64_t prod = (uint64_t)c->r[rm] * (uint64_t)c->r[rs];
      if (accumulate) prod += ((uint64_t)c->r[rd] << 32) | c->r[rn];
      lo = (uint32_t)prod;
      hi = (uint32_t)(prod >> 32);
    }
    c->r[rn] = lo;
    c->r[rd] = hi;
    if (s) set_nz(c, lo | hi);
    return true;
  }
  uint32_t result = c->r[rm] * c->r[rs];
  if (accumulate) result += c->r[rn];
  c->r[rd] = result;
  if (s) set_nz(c, result);
  return true;
}

static bool arm_swap(Cpu *c, uint32_t insn) {
  int rd = (int)((insn >> 12) & 15);
  int rn = (int)((insn >> 16) & 15);
  int rm = (int)(insn & 15);
  bool byte = (insn & (1u << 22)) != 0;
  gaddr addr = c->r[rn];
  if (byte) {
    uint8_t v = mem_r8(c, addr);
    mem_w8(c, addr, (uint8_t)c->r[rm]);
    c->r[rd] = v;
  } else {
    uint32_t v = mem_r32(c, addr);
    mem_w32(c, addr, c->r[rm]);
    c->r[rd] = v;
  }
  return true;
}

static bool arm_misc(Cpu *c, uint32_t insn, gaddr pc) {
  if ((insn & 0x0FBF0FFFu) == 0x010F0000u) { /* MRS */
    int rd = (int)((insn >> 12) & 15);
    c->r[rd] = (insn & (1u << 22)) ? c->spsr : c->cpsr;
    return true;
  }
  if ((insn & 0x0FB0FFF0u) == 0x0120F000u) { /* MSR register */
    int rn = (int)(insn & 15);
    int mask = (int)((insn >> 16) & 0xF);
    uint32_t value = c->r[rn];
    uint32_t new_cpsr = c->cpsr;
    if (mask & 8) new_cpsr = (new_cpsr & ~CPSR_N) | (value & CPSR_N);
    if (mask & 4) new_cpsr = (new_cpsr & ~CPSR_Z) | (value & CPSR_Z);
    if (mask & 2) new_cpsr = (new_cpsr & ~CPSR_C) | (value & CPSR_C);
    if (mask & 1) new_cpsr = (new_cpsr & ~CPSR_V) | (value & CPSR_V);
    c->cpsr = new_cpsr;
    return true;
  }
  if ((insn & 0x0FFFFFF0u) == 0x012FFF10u) { /* BX */
    int rm = (int)(insn & 15);
    uint32_t target = read_reg(c, rm, pc);
    if (target & 1) c->cpsr |= CPSR_T; else c->cpsr &= ~CPSR_T;
    c->r[15] = target & ~1u;
    return true;
  }
  if ((insn & 0x0FFFFFF0u) == 0x012FFF30u) { /* BLX register */
    int rm = (int)(insn & 15);
    uint32_t target = read_reg(c, rm, pc);
    c->r[14] = pc + 4;
    if (target & 1) c->cpsr |= CPSR_T; else c->cpsr &= ~CPSR_T;
    c->r[15] = target & ~1u;
    return true;
  }
  if ((insn & 0x0FFF0FF0u) == 0x016F0F10u) { /* CLZ */
    int rd = (int)((insn >> 12) & 15);
    int rm = (int)(insn & 15);
    uint32_t v = c->r[rm];
    c->r[rd] = v ? (uint32_t)__builtin_clz(v) : 32;
    return true;
  }
  if ((insn & 0x0FF000F0u) == 0x01200070u) { /* BKPT */
    snprintf(c->fault, sizeof(c->fault), "BKPT at %08x", pc);
    return false;
  }
  return false;
}

/* ------------------------------------------------------------------------- */
/* ARM mode: media instructions (ARMv7 DSP extensions)                        */
/* ------------------------------------------------------------------------- */

static inline int media_rs(uint32_t insn) { return (int)((insn >> 8) & 15); }

static bool arm_media(Cpu *c, uint32_t insn, gaddr pc) {
  (void)pc;
  int rd = (int)((insn >> 12) & 15);
  int rn = (int)((insn >> 16) & 15);
  int rm = (int)(insn & 15);

  if ((insn & 0x0FFF0FF0u) == 0x06BF0F30u) { /* REV */
    uint32_t v = c->r[rm];
    c->r[rd] = ((v & 0xFF) << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | ((v >> 24) & 0xFF);
    return true;
  }
  if ((insn & 0x0FFF0FF0u) == 0x06BF0FB0u) { /* REV16 */
    uint32_t v = c->r[rm];
    c->r[rd] = ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF);
    return true;
  }
  if ((insn & 0x0FFF0FF0u) == 0x06FF0FB0u) { /* REVSH */
    uint32_t v = c->r[rm];
    uint32_t r = ((v & 0xFF) << 8) | ((v >> 8) & 0xFF);
    c->r[rd] = (uint32_t)(int32_t)(int16_t)r;
    return true;
  }
  if ((insn & 0x0FFF03F0u) == 0x06AF0070u) { /* SXTB */
    uint32_t rot = ((insn >> 10) & 3) * 8;
    uint32_t v = ror32(c->r[rm], rot);
    c->r[rd] = (uint32_t)(int32_t)(int8_t)v;
    return true;
  }
  if ((insn & 0x0FFF03F0u) == 0x06BF0070u) { /* SXTH */
    uint32_t rot = ((insn >> 10) & 3) * 8;
    uint32_t v = ror32(c->r[rm], rot);
    c->r[rd] = (uint32_t)(int32_t)(int16_t)v;
    return true;
  }
  if ((insn & 0x0FFF03F0u) == 0x06EF0070u) { /* UXTB */
    uint32_t rot = ((insn >> 10) & 3) * 8;
    uint32_t v = ror32(c->r[rm], rot);
    c->r[rd] = v & 0xFF;
    return true;
  }
  if ((insn & 0x0FFF03F0u) == 0x06CF0070u) { /* UXTB16 */
    uint32_t rot = ((insn >> 10) & 3) * 8;
    uint32_t v = ror32(c->r[rm], rot);
    c->r[rd] = (v & 0x00FFu) | ((v >> 8) & 0x00FF0000u);
    return true;
  }
  if ((insn & 0x0FFF03F0u) == 0x068F0070u) { /* SXTB16 */
    uint32_t rot = ((insn >> 10) & 3) * 8;
    uint32_t v = ror32(c->r[rm], rot);
    uint32_t lo = (uint32_t)(int32_t)(int8_t)v;
    uint32_t hi = (uint32_t)(int32_t)(int8_t)(v >> 16) << 16;
    c->r[rd] = (lo & 0xFFFFu) | hi;
    return true;
  }
  if ((insn & 0x0FFF03F0u) == 0x06FF0070u) { /* UXTH */
    uint32_t rot = ((insn >> 10) & 3) * 8;
    uint32_t v = ror32(c->r[rm], rot);
    c->r[rd] = v & 0xFFFF;
    return true;
  }
  /* Extend-and-add: SXTAB/SXTAH/UXTAB/UXTAH (Rd = Rn + extend(rot(Rm))). */
  if ((insn & 0x0FF00FF0u) == 0x06A00070u || (insn & 0x0FF00FF0u) == 0x06B00070u ||
      (insn & 0x0FF00FF0u) == 0x06E00070u || (insn & 0x0FF00FF0u) == 0x06F00070u) {
    uint32_t key = insn & 0x0FF00FF0u;
    uint32_t rot = ((insn >> 10) & 3) * 8;
    uint32_t v = ror32(c->r[rm], rot);
    uint32_t ext;
    if (key == 0x06A00070u) ext = (uint32_t)(int32_t)(int8_t)v;        /* SXTAB */
    else if (key == 0x06B00070u) ext = (uint32_t)(int32_t)(int16_t)v;  /* SXTAH */
    else if (key == 0x06E00070u) ext = v & 0xFF;                       /* UXTAB */
    else ext = v & 0xFFFF;                                             /* UXTAH */
    c->r[rd] = c->r[rn] + ext;
    return true;
  }
  if ((insn & 0x0FE00070u) == 0x07C00010u) { /* BFI / BFC */
    uint32_t lsb = (insn >> 7) & 31;
    uint32_t msb = (insn >> 16) & 31;
    uint32_t width = msb - lsb + 1;
    uint32_t mask = (width >= 32) ? 0xFFFFFFFFu : (((1u << width) - 1) << lsb);
    uint32_t src = (rn == 15) ? 0 : c->r[rn];
    c->r[rd] = (c->r[rd] & ~mask) | ((src << lsb) & mask);
    return true;
  }
  if ((insn & 0x0FE00070u) == 0x07E00050u) { /* UBFX */
    uint32_t lsb = (insn >> 7) & 31;
    uint32_t width = ((insn >> 16) & 31) + 1;
    uint32_t v = c->r[rn] >> lsb;
    c->r[rd] = (width >= 32) ? v : (v & ((1u << width) - 1));
    return true;
  }
  if ((insn & 0x0FE00070u) == 0x07A00050u) { /* SBFX */
    uint32_t lsb = (insn >> 7) & 31;
    uint32_t width = ((insn >> 16) & 31) + 1;
    uint32_t v = c->r[rn] >> lsb;
    if (width < 32) v &= (1u << width) - 1;
    c->r[rd] = (uint32_t)(int32_t)(v << (32 - width)) >> (32 - width);
    return true;
  }
  if ((insn & 0x0FA00030u) == 0x06A00010u || (insn & 0x0FA00030u) == 0x06E00010u) { /* SSAT/USAT */
    bool is_signed = (insn & 0x04000000u) == 0;
    uint32_t sat = (insn >> 16) & 31;
    uint32_t shift_imm = (insn >> 7) & 31;
    int shift_type = (int)((insn >> 5) & 3);
    int carry = 0;
    uint32_t v = shift_value(shift_type, shift_imm, c->r[rm], &carry);
    if (is_signed) {
      int32_t min = -(int32_t)(1u << sat);
      int32_t max = (int32_t)((1u << sat) - 1);
      int32_t s = (int32_t)v;
      if (s < min) { s = min; c->cpsr |= CPSR_Q; }
      if (s > max) { s = max; c->cpsr |= CPSR_Q; }
      c->r[rd] = (uint32_t)s;
    } else {
      uint32_t max = sat == 31 ? 0xFFFFFFFFu : ((1u << (sat + 1)) - 1);
      if (v > max) { v = max; c->cpsr |= CPSR_Q; }
      c->r[rd] = v;
    }
    return true;
  }
  if ((insn & 0x0FF00010u) == 0x06800010u) { /* PKHBT / PKHTB */
    bool tb = (insn & (1u << 6)) != 0;
    uint32_t shift_imm = (insn >> 7) & 31;
    uint32_t v = c->r[rm];
    if (tb) v = (shift_imm == 0) ? 0 : (v >> shift_imm); else v = v << shift_imm;
    c->r[rd] = (c->r[rn] & 0xFFFF0000u) | (v & 0xFFFF);
    return true;
  }
  if ((insn & 0x0FF000F0u) == 0x06800070u) { /* SEL */
    uint32_t ge = c->cpsr; /* GE flags are not modelled: use N/Z as a cheap proxy */
    (void)ge;
    c->r[rd] = c->r[rn]; /* SEL is only emitted after SIMD compare ops (not used here) */
    return true;
  }
  if ((insn & 0x0FF00FF0u) == 0x01600080u) { /* SMULxy */
    bool top_a = (insn & (1u << 5)) != 0, top_b = (insn & (1u << 6)) != 0;
    int16_t a = (int16_t)((top_a ? (c->r[rm] >> 16) : c->r[rm]) & 0xFFFF);
    int16_t b = (int16_t)((top_b ? (c->r[media_rs(insn)] >> 16) : c->r[media_rs(insn)]) & 0xFFFF);
    c->r[rd] = (uint32_t)((int32_t)a * (int32_t)b);
    return true;
  }
  if ((insn & 0x0FF00FF0u) == 0x01000080u) { /* SMLAxy */
    bool top_a = (insn & (1u << 5)) != 0, top_b = (insn & (1u << 6)) != 0;
    int16_t a = (int16_t)((top_a ? (c->r[rm] >> 16) : c->r[rm]) & 0xFFFF);
    int16_t b = (int16_t)((top_b ? (c->r[media_rs(insn)] >> 16) : c->r[media_rs(insn)]) & 0xFFFF);
    uint32_t prod = (uint32_t)((int32_t)a * (int32_t)b);
    uint64_t sum = (uint64_t)prod + c->r[rn];
    c->r[rd] = (uint32_t)sum;
    return true;
  }
  /* Saturating add/sub and the remaining DSP ops are not emitted by this app. */
  return false;
}

/* ------------------------------------------------------------------------- */
/* ARM mode: single load/store                                                */
/* ------------------------------------------------------------------------- */

/* Diagnostics for stores that land inside the loaded image (they indicate a
 * mis-computed guest pointer). Enabled with ZI_TRACE_TEXT=1; the first few are
 * dumped with full register state and the preceding PCs. */
extern int g_ctor_index;
void trace_text_store_pub(Cpu *c, uint32_t insn, gaddr pc, gaddr addr);
static void trace_text_store(Cpu *c, uint32_t insn, gaddr pc, gaddr addr) {
  static int mode = -1, count;
  if (mode < 0) mode = getenv("ZI_TRACE_TEXT") ? 1 : 0;
  if (!mode || count >= 6) return;
  count++;
  LOGE("cpu", "STORE#%d ctor=%d insn=%08x pc=%08x addr=%08x", count, g_ctor_index, insn, pc, addr);
  LOGE("cpu", "  r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x", c->r[0],
       c->r[1], c->r[2], c->r[3], c->r[4], c->r[5], c->r[6], c->r[7]);
  LOGE("cpu", "  r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x sp=%08x lr=%08x", c->r[8], c->r[9],
       c->r[10], c->r[11], c->r[12], c->r[13], c->r[14]);
}

void trace_text_store_pub(Cpu *c, uint32_t insn, gaddr pc, gaddr addr) {
  trace_text_store(c, insn, pc, addr);
}

static bool arm_ldst(Cpu *c, uint32_t insn, gaddr pc, bool register_offset) {
  bool p = (insn & (1u << 24)) != 0;
  bool u = (insn & (1u << 23)) != 0;
  bool b = (insn & (1u << 22)) != 0;
  bool w = (insn & (1u << 21)) != 0;
  bool l = (insn & (1u << 20)) != 0;
  int rn = (int)((insn >> 16) & 15);
  int rd = (int)((insn >> 12) & 15);
  uint32_t offset;
  if (register_offset) {
    int rm = (int)(insn & 15);
    int type = (int)((insn >> 5) & 3);
    uint32_t amount = (insn >> 7) & 31;
    int carry = 0;
    offset = shift_value(type, amount, read_reg(c, rm, pc), &carry);
  } else {
    offset = insn & 0xFFF;
  }
  uint32_t base = read_reg(c, rn, pc);
  gaddr addr = p ? (u ? base + offset : base - offset) : base;
  if (!l && addr < 0x593000u) trace_text_store(c, insn, pc, addr);
  if (l) {
    uint32_t v = b ? mem_r8(c, addr) : mem_r32(c, addr);
    if (rd == 15) {
      arm_write_pc(c, v);
    } else {
      c->r[rd] = v;
    }
  } else {
    uint32_t v = c->r[rd];
    if (rd == 15) v = pc + 12; /* STR pc stores pc+12 */
    if (b) mem_w8(c, addr, (uint8_t)v); else mem_w32(c, addr, v);
  }
  if (!p || w) {
    uint32_t newbase = u ? base + offset : base - offset;
    if (rn != 15) c->r[rn] = newbase;
  }
  return true;
}

static bool arm_ldst_extra(Cpu *c, uint32_t insn, gaddr pc) {
  bool p = (insn & (1u << 24)) != 0;
  bool u = (insn & (1u << 23)) != 0;
  bool i = (insn & (1u << 22)) != 0;
  bool w = (insn & (1u << 21)) != 0;
  bool l = (insn & (1u << 20)) != 0;
  int rn = (int)((insn >> 16) & 15);
  int rd = (int)((insn >> 12) & 15);
  uint32_t offset, imm4h = (insn >> 8) & 0xF, imm4l = insn & 0xF;
  /* I (bit 22) selects the *immediate* form for halfword/signed loads and
   * stores; I == 0 means the offset register is in bits 3:0. (Getting this
   * backwards turns `ldrsb r3,[r5]` into `ldrsb r3,[r5,r0]`.) */
  if (i) {
    offset = (imm4h << 4) | imm4l;
  } else {
    int rm = (int)(insn & 15);
    offset = read_reg(c, rm, pc);
  }
  uint32_t base = read_reg(c, rn, pc);
  gaddr addr = p ? (u ? base + offset : base - offset) : base;
  /* Bits 7:4 select the operation:
   *   1011 LDRH/STRH  1101 LDRD/LDRSB  1111 STRD/LDRSH */
  uint32_t op = (insn >> 4) & 0xFu;
  switch (op) {
    case 0xB:
      if (l) c->r[rd] = mem_r16(c, addr);
      else mem_w16(c, addr, (uint16_t)c->r[rd]);
      break;
    case 0xD:
      if (l) c->r[rd] = (uint32_t)(int32_t)(int8_t)mem_r8(c, addr);
      else {
        uint32_t lo = mem_r32(c, addr), hi = mem_r32(c, addr + 4);
        c->r[rd] = lo;
        if (rd < 15) c->r[rd + 1] = hi;
      }
      break;
    case 0xF:
      if (l) c->r[rd] = (uint32_t)(int32_t)(int16_t)mem_r16(c, addr);
      else {
        uint32_t lo = c->r[rd], hi = c->r[rd + 1];
        mem_w32(c, addr, lo);
        mem_w32(c, addr + 4, hi);
      }
      break;
    default:
      return false;
  }
  if (!p || w) {
    uint32_t newbase = u ? base + offset : base - offset;
    if (rn != 15) c->r[rn] = newbase;
  }
  return true;
}

/* ------------------------------------------------------------------------- */
/* ARM mode: LDM/STM                                                          */
/* ------------------------------------------------------------------------- */

static bool arm_ldm_stm(Cpu *c, uint32_t insn, gaddr pc) {
  bool p = (insn & (1u << 24)) != 0;
  bool u = (insn & (1u << 23)) != 0;
  bool s = (insn & (1u << 22)) != 0;
  bool w = (insn & (1u << 21)) != 0;
  bool l = (insn & (1u << 20)) != 0;
  int rn = (int)((insn >> 16) & 15);
  uint32_t list = insn & 0xFFFF;
  if (!list) return true; /* no-op */
  uint32_t base = read_reg(c, rn, pc);
  int count = __builtin_popcount(list);
  gaddr addr;
  if (u) addr = base + (p ? 4 : 0);
  else addr = base - (gaddr)(count * 4) + (p ? 0 : 4);

  bool branch = false;
  uint32_t branch_pc = 0;
  for (int i = 0; i < 16; i++) {
    if (!(list & (1u << i))) continue;
    if (l) {
      uint32_t v = mem_r32(c, addr);
      if (i == 15) {
        branch = true;
        branch_pc = v;
      } else {
        c->r[i] = v;
      }
    } else {
      uint32_t v = c->r[i];
      if (i == 15) v = pc + 12;
      if (addr < 0x593000u) {
        extern void trace_text_store_pub(Cpu *c, uint32_t insn, gaddr pc, gaddr addr);
        trace_text_store_pub(c, insn, pc, addr);
      }
      mem_w32(c, addr, v);
    }
    addr += 4;
  }
  if (w && rn != 15) {
    uint32_t newbase = base + (u ? (uint32_t)(count * 4) : -(uint32_t)(count * 4));
    c->r[rn] = newbase;
  }
  if (branch) {
    if (s) c->cpsr = c->spsr;
    arm_write_pc(c, branch_pc);
  }
  return true;
}

/* ------------------------------------------------------------------------- */
/* ARM mode: branches, coprocessor, unconditional space                       */
/* ------------------------------------------------------------------------- */

static bool arm_branch(Cpu *c, uint32_t insn, gaddr pc) {
  bool link = (insn & (1u << 24)) != 0;
  int32_t off = (int32_t)(sext(insn & 0xFFFFFF, 24) << 2);
  if (link) c->r[14] = pc + 4;
  c->r[15] = pc + 8 + (uint32_t)off;
  return true;
}

static bool arm_coproc(Cpu *c, uint32_t insn, gaddr pc) {
  uint32_t coproc = (insn >> 8) & 0xF;
  if (coproc == 10 || coproc == 11) return vfp_exec(c, insn, pc);
  /* CP15 / other system coprocessors: cache maintenance, ignore. */
  if (coproc == 15) return true;
  return true;
}

static bool arm_uncond(Cpu *c, uint32_t insn, gaddr pc) {
  /* Advanced SIMD (NEON) data processing lives in 0xF2xxxxxx / 0xF3xxxxxx. */
  if ((insn & 0xFF000000u) == 0xF2000000u || (insn & 0xFF000000u) == 0xF3000000u)
    return neon_exec(c, insn);
  if ((insn & 0xFE000000u) == 0xFA000000u) { /* BLX immediate */
    int32_t off = (int32_t)(sext(insn & 0xFFFFFF, 24) << 2) + ((insn >> 24) & 1 ? 2 : 0);
    c->r[14] = pc + 4;
    c->cpsr |= CPSR_T;
    c->r[15] = pc + 8 + (uint32_t)off;
    return true;
  }
  if ((insn & 0xFFFFFF00u) == 0xF57FF000u) return true;   /* DMB/DSB/ISB */
  if ((insn & 0xFFF0F000u) == 0xF450F000u) return true;   /* PLD */
  if ((insn & 0x0F000000u) == 0x0F000000u) {              /* SVC */
    snprintf(c->fault, sizeof(c->fault), "unhandled SVC %u at %08x", insn & 0xFFFFFF, pc);
    return false;
  }
  /* VFP unconditional encodings (none expected). */
  return false;
}

/* ------------------------------------------------------------------------- */
/* ARM step                                                                   */
/* ------------------------------------------------------------------------- */

static bool arm_exec(Cpu *c, uint32_t insn, gaddr pc) {
  uint32_t cond = insn >> 28;
  if (cond == 0xF) return arm_uncond(c, insn, pc);
  if (!cond_passed(c, cond)) { c->r[15] = pc + 4; return true; }

  uint32_t cls = (insn >> 25) & 7;
  switch (cls) {
    case 0:
    case 1: {
      /* Data processing / multiply / miscellaneous.
       * Multiply and extra load/store live in the 000 encoding space only
       * (bits 27:25 == 000). MOVW/MOVT live in 001 and their low byte often
       * matches the 1xx1 pattern, so the class check is essential. */
      if (cls == 0 && (insn & 0x90) == 0x90) {
        if (insn & 0x60) return arm_ldst_extra(c, insn, pc);
        if ((insn & 0x0F8000F0u) == 0x00800090u) return arm_multiply(c, insn);
        if ((insn & 0x0F0000F0u) == 0x01000090u) return arm_swap(c, insn);
        if ((insn & 0x0FF000F0u) == 0x00400090u) return arm_multiply(c, insn);
        if ((insn & 0x0F0000F0u) == 0x00000090u) return arm_multiply(c, insn);
      }
      if ((insn & 0x01900000u) == 0x01000000u) {
        if (arm_misc(c, insn, pc)) return true;
        /* Not a miscellaneous instruction: fall through to data processing
         * (TST/TEQ/CMP/CMN also live in this encoding space). */
      }
      if (cls == 1) return arm_dp_immediate(c, insn, pc);
      return arm_dp_register(c, insn, pc);
    }
    case 2: {
      if (insn & (1u << 25)) return arm_dp_immediate(c, insn, pc);
      return arm_ldst(c, insn, pc, false);
    }
    case 3: {
      if (insn & 0x10) return arm_media(c, insn, pc);
      return arm_ldst(c, insn, pc, true);
    }
    case 4:
      return arm_ldm_stm(c, insn, pc);
    case 5:
      return arm_branch(c, insn, pc);
    case 6:
    case 7:
      return arm_coproc(c, insn, pc);
    default:
      return false;
  }
}


/* ------------------------------------------------------------------ */
/* Single-step trace for differential testing against Unicorn          */
/* ------------------------------------------------------------------ */

/* ZI_STEP_TRACE="lo:hi:path" records every executed instruction in
 * [lo, hi) with its register state before and after, plus a one-shot dump of
 * the memory regions the guest can touch. tools/diff_trace.py replays the
 * trace on Unicorn (a reference ARM implementation) and reports the first
 * instruction whose result differs, which pinpoints an interpreter bug. */
static FILE *g_step_fp;
static gaddr g_step_lo, g_step_hi;
static gaddr g_step_enter;
static char g_step_path[512];   /* optional: only start at this pc with a valid object */
static bool g_step_armed;    /* waiting for the entry condition */
static long g_step_count;
static long g_step_max = 4000000;
static long g_step_skip; /* instructions to skip before recording (chunking) */
static bool g_step_snapshot_done;
static bool g_step_open_done;

static void step_trace_open(void) {
  const char *spec = getenv("ZI_STEP_TRACE");
  g_step_open_done = true;
  if (!spec) return;
  char buf[512];
  snprintf(buf, sizeof buf, "%s", spec);
  char *p1 = strchr(buf, ':');
  if (!p1) return;
  *p1++ = 0;
  char *p2 = strchr(p1, ':');
  if (!p2) return;
  *p2++ = 0;
  if (getenv("ZI_STEP_MAX")) g_step_max = strtol(getenv("ZI_STEP_MAX"), NULL, 0);
  if (getenv("ZI_STEP_SKIP")) g_step_skip = strtol(getenv("ZI_STEP_SKIP"), NULL, 0);
  g_step_lo = (gaddr)strtoul(buf, NULL, 0);
  g_step_hi = (gaddr)strtoul(p1, NULL, 0);
  char *p3 = strchr(p2, ':');
  if (p3) {
    *p3++ = 0;
    g_step_enter = (gaddr)strtoul(p3, NULL, 0);
    g_step_armed = g_step_enter != 0;
  }
  snprintf(g_step_path, sizeof g_step_path, "%s", p2);
  g_step_fp = fopen(p2, "w");
  if (!g_step_fp) return;
  LOGI("cpu", "step trace %08x..%08x -> %s", g_step_lo, g_step_hi, p2);
}

/* Called by the HLE dispatcher while the step trace is active: records the
 * import, its arguments and its result so the harness can reproduce the
 * handler's memory effects (memset/memcpy/fread/malloc/...) on the reference
 * emulator. */

/* Write the memory snapshot the differential harness replays. Called when the
 * trace actually starts recording (not when the window is merely entered),
 * because the same function runs before its object exists. */
static void step_trace_snapshot(void) {
  if (!g_step_fp || !g_guest_mem) return;
  char mp[512];
  snprintf(mp, sizeof mp, "%s.mem", g_step_path);
  FILE *mf = fopen(mp, "wb");
  if (!mf) return;
  struct { gaddr start, len; } regions[] = {{0x00000000, 0x00600000},
                                            {0x01000000, 0x00200000},
                                            {0x01E00000, 0x00040000},
                                            {0x1FEE0000, 0x00020000}};
  for (size_t r = 0; r < sizeof(regions) / sizeof(regions[0]); r++) {
    gaddr st = regions[r].start, len = regions[r].len;
    if (st + len > g_guest_mem->size) continue;
    uint32_t hdr[2] = {(uint32_t)st, (uint32_t)len};
    fwrite(hdr, sizeof hdr, 1, mf);
    fwrite(g_guest_mem->arena + st, 1, len, mf);
  }
  fclose(mf);
}

/* Every guest store while the trace is active, including stores performed by
 * code outside the traced window (callees reached through virtual calls). The
 * harness applies them so its memory always matches ours. */
/* Record a block written by an HLE handler (fread/memset/...), so the
 * differential harness can reproduce it. Capped to keep traces readable. */
void step_trace_stores(gaddr addr, const void *data, size_t len) {
  if (!g_step_fp || g_step_armed) return;
  if (len > 8192) len = 8192;
  const uint8_t *p = (const uint8_t *)data;
  for (size_t i = 0; i < len; i++) fprintf(g_step_fp, "W %08x %08x 1\n", (unsigned)(addr + i), p[i]);
}

/* HLE calls run native code that writes guest memory directly (strcpy, memset,
 * object fields, ...). To make the differential harness able to replay those
 * writes, snapshot the regions the guest uses around every import call and emit
 * a W record per changed byte. */
#define HLE_SYNC_REGIONS 2
static const gaddr k_hle_ranges[HLE_SYNC_REGIONS][2] = {
    {0x01000000u, 0x00200000u}, /* low heap */
    {0x1FEE0000u, 0x00020000u}  /* stack     */
};
static uint8_t *g_hle_shadow[HLE_SYNC_REGIONS];

void step_trace_hle_begin(void) {
  if (!g_step_fp || g_step_armed || g_step_skip > 0 || !g_guest_mem) return;
  if (g_step_count > g_step_max) return;
  for (int r = 0; r < HLE_SYNC_REGIONS; r++) {
    gaddr base = k_hle_ranges[r][0];
    size_t len = k_hle_ranges[r][1];
    if (base + len > g_guest_mem->size) continue;
    if (!g_hle_shadow[r]) g_hle_shadow[r] = (uint8_t *)malloc(len);
    if (g_hle_shadow[r]) memcpy(g_hle_shadow[r], g_guest_mem->arena + base, len);
  }
}

void step_trace_hle_end(void) {
  if (!g_step_fp || g_step_armed || g_step_skip > 0 || !g_guest_mem) return;
  if (g_step_count > g_step_max) return;
  for (int r = 0; r < HLE_SYNC_REGIONS; r++) {
    gaddr base = k_hle_ranges[r][0];
    size_t len = k_hle_ranges[r][1];
    if (base + len > g_guest_mem->size || !g_hle_shadow[r]) continue;
    const uint8_t *live = g_guest_mem->arena + base;
    for (size_t i = 0; i < len; i++) {
      if (live[i] != g_hle_shadow[r][i]) {
        g_hle_shadow[r][i] = live[i];
        fprintf(g_step_fp, "W %08x %08x 1\n", (unsigned)(base + i), live[i]);
      }
    }
  }
}

void step_trace_store(gaddr addr, uint32_t value, int size) {
  if (!g_step_fp || g_step_armed || g_step_skip > 0) return;
  if (g_step_count > g_step_max + 200000) return;
  fprintf(g_step_fp, "W %08x %08x %d\n", addr, value, size);
}

void step_trace_hle(const char *name, uint32_t ret, uint32_t lr, uint32_t a0, uint32_t a1,
                    uint32_t a2, uint32_t a3) {
  if (!g_step_fp) return;
  if (lr < g_step_lo || lr >= g_step_hi) return;
  if (g_step_skip > 0 || g_step_count > g_step_max) return;
  fprintf(g_step_fp, "H %s %08x %08x %08x %08x %08x\n", name ? name : "?", ret, a0, a1, a2, a3);
}

static void step_trace_record(Cpu *c, gaddr pc, uint32_t insn, const uint32_t *pre, uint32_t pre_cpsr) {
  if (!g_step_fp || pc < g_step_lo || pc >= g_step_hi) return;
  if (g_step_skip > 0) {
    g_step_skip--;
    /* The memory snapshot must be taken at the *chunk start*, not at the
     * function entry: otherwise the reference emulator misses every write the
     * skipped instructions performed and reports false mismatches. */
    if (g_step_skip == 0 && !g_step_snapshot_done) {
      step_trace_snapshot();
      g_step_snapshot_done = true;
    }
    return;
  }
  if (g_step_count++ > g_step_max) return;
  fprintf(g_step_fp, "%08x %08x", pc, insn);
  for (int i = 0; i < 13; i++) fprintf(g_step_fp, " %08x", pre[i]);
  fprintf(g_step_fp, " %08x %08x", pre[13], pre[14]);
  for (int i = 0; i < 13; i++) fprintf(g_step_fp, " %08x", c->r[i]);
  fprintf(g_step_fp, " %08x %08x %08x %08x\n", c->r[13], c->r[14], pre_cpsr, c->cpsr);
}

/* PC sampler: every 4096 instructions, bump a counter for the current PC.
 * ZI_PC_SAMPLE=<file> dumps the hottest addresses at shutdown, which shows what
 * the guest spends its frames on (mapped to symbols offline). */
#define PC_SAMPLE_SLOTS 8192
static gaddr g_pc_sample_addr[PC_SAMPLE_SLOTS];
static uint32_t g_pc_sample_count[PC_SAMPLE_SLOTS];
static int g_pc_sample_mode = -1;

void pc_sample_dump(const char *path) {
  FILE *f = fopen(path, "w");
  if (!f) return;
  for (int i = 0; i < PC_SAMPLE_SLOTS; i++) {
    if (g_pc_sample_count[i]) fprintf(f, "%08x %u\n", g_pc_sample_addr[i], g_pc_sample_count[i]);
  }
  fclose(f);
}

static uint64_t g_pc_sample_after, g_pc_sample_tick;

static void pc_sample_record(gaddr pc) {
  if (g_pc_sample_mode < 0) {
    g_pc_sample_mode = getenv("ZI_PC_SAMPLE") ? 1 : 0;
    if (getenv("ZI_PC_SAMPLE_AFTER"))
      g_pc_sample_after = strtoull(getenv("ZI_PC_SAMPLE_AFTER"), NULL, 0);
  }
  if (!g_pc_sample_mode) return;
  {
    /* Optional gate: only sample after a given presented-frame count. */
    static long after_present = -2;
    if (after_present == -2) {
      const char *e = getenv("ZI_PC_SAMPLE_AFTER_PRESENT");
      after_present = e ? strtol(e, NULL, 0) : -1;
    }
    if (after_present > 0) {
      extern unsigned g_swgl_present_count;
      if ((long)g_swgl_present_count < after_present) return;
    }
  }
  if (++g_pc_sample_tick < g_pc_sample_after) return;
  uint32_t h = (pc >> 2) & (PC_SAMPLE_SLOTS - 1);
  if (g_pc_sample_count[h] == 0) g_pc_sample_addr[h] = pc;
  if (g_pc_sample_addr[h] == pc && g_pc_sample_count[h] != 0xFFFFFFFFu) g_pc_sample_count[h]++;
}

bool arm_step(Cpu *c) {
  gaddr pc = c->r[15];
  uint32_t insn = mem_r32(c, pc);
  if (c->fault[0]) return false;
  if (!g_step_open_done) step_trace_open();
  if (g_step_armed && pc == g_step_enter) {
    /* Start only once the object pointer has a plausible vtable: the same
     * function is called before its object is constructed. */
    uint32_t vt = 0;
    static int force = -1;
    if (force < 0) force = getenv("ZI_STEP_FORCE") ? 1 : 0;
    if (force) vt = 0x1000; /* arm unconditionally */
    else if (c->r[0] + 4 < g_guest_mem->size) memcpy(&vt, g_guest_mem->arena + c->r[0], 4);
    if (vt >= 0x1000u && vt < 0x600000u) {
      g_step_armed = false;
      step_trace_snapshot();
    }
  }
  bool tracing = g_step_fp && !g_step_armed && pc >= g_step_lo && pc < g_step_hi;
  uint32_t pre[16], pre_cpsr = c->cpsr;
  if (tracing) memcpy(pre, c->r, sizeof pre);
  c->r[15] = pc + 4; /* default: advance; branches overwrite it */
  if (!arm_exec(c, insn, pc)) {
    if (!c->fault[0]) {
      snprintf(c->fault, sizeof(c->fault), "undefined ARM instruction %08x at %08x", insn, pc);
      c->fault_pc = pc;
    }
    return false;
  }
  if (tracing) step_trace_record(c, pc, insn, pre, pre_cpsr);
  return true;
}

/* ------------------------------------------------------------------ */
/* Static decode census                                                */
/* ------------------------------------------------------------------ */

/* Run every 4-byte word of a code range through the ARM decoder inside a
 * sandbox arena, so that memory writes cannot escape. Any word the decoder
 * rejects is a decode gap: at run time it aborts the guest (or, worse, gets
 * executed with a wrong interpretation). Diagnostics only; enabled by
 * ZI_VALIDATE=1. */
void cpu_validate_code(const uint8_t *code, size_t len, gaddr base) {
  GuestMem *saved = g_guest_mem;
  static GuestMem sb;
  size_t n = len / 4;
  int bad = 0, shown = 0;
  static uint32_t uniq_word[512], uniq_addr[512], uniq_count[512];
  memset(&sb, 0, sizeof sb);
  sb.size = 1u << 20;
  sb.arena = (uint8_t *)calloc(1, sb.size);
  if (!sb.arena) {
    LOGE("cpu", "validate: out of memory");
    return;
  }
  g_guest_mem = &sb;
  Cpu *c = cpu_create();
  if (!c) { g_guest_mem = saved; free(sb.arena); return; }
  LOGI("cpu", "validating %zu instructions at %08x..%08x", n, base, (unsigned)(base + len));
  for (size_t i = 0; i < n; i++) {
    gaddr pc = 0x1000u + (gaddr)(i * 4);
    uint32_t insn;
    memcpy(&insn, code + i * 4, 4);
    memcpy(sb.arena + pc, &insn, 4);
    memset(c->r, 0, sizeof c->r);
    for (int k = 0; k < 13; k++) c->r[k] = 0x2000 + (uint32_t)k * 4;
    c->r[13] = 0x3F000;
    c->r[14] = 0x3F004;
    c->r[15] = pc;
    c->cpsr = 0x600000D0u; /* ARM state, flags set */
    c->tail_call = false;
    c->fault[0] = 0;
    if (!arm_exec(c, insn, pc)) {
      bad++;
      /* Unique-word census: one line per distinct encoding, with a count. */
      int found = -1;
      for (int k = 0; k < shown; k++) {
        if (uniq_word[k] == insn) { uniq_count[k]++; found = k; break; }
      }
      if (found < 0 && shown < 512) {
        uniq_word[shown] = insn;
        uniq_addr[shown] = base + i * 4;
        uniq_count[shown] = 1;
        shown++;
      }
    }
  }
  LOGI("cpu", "validate: %d/%zu instructions rejected, %d distinct", bad, n, shown);
  for (int k = 0; k < shown; k++)
    LOGW("cpu", "DECODEFAIL first=%08x word=%08x count=%u", uniq_addr[k], uniq_word[k], uniq_count[k]);
  /* ldrb r2, [r1, r4] with the registers of the diverging trace step. */
  sb.arena[0x0F78C] = 0x5c; /* sb is mapped at 0x0F0000 + ... see below */
  memset(c->r, 0, sizeof c->r);
  c->r[1] = 0xc;
  c->r[4] = 0x0F0000 + 0x0F780; /* not used: we map a small sandbox instead */
  c->r[4] = 0x1000 + 0x780;
  sb.arena[0x1000 + 0x78c] = 0x5c;
  uint32_t ldrb_insn = 0xE7D12004u; /* ldrb r2, [r1, r4] */
  memcpy(sb.arena + 0x2000, &ldrb_insn, 4);
  c->r[13] = 0x80000;
  c->r[15] = 0x2000;
  c->cpsr = 0x600000D0u;
  c->fault[0] = 0;
  bool ok4 = arm_exec(c, ldrb_insn, 0x2000);
  LOGI("selftest", "ldrb r2,[r1,r4] r1=0xc r4=%08x -> r2=%02x (expect 5c), ok=%d", c->r[4],
       c->r[2] & 0xff, ok4);

  cpu_destroy(c);
  g_guest_mem = saved;
  free(sb.arena);
}

/* ------------------------------------------------------------------ */
/* Instruction self-test (ZI_SELFTEST=1)                               */
/* ------------------------------------------------------------------ */

/* Execute single instructions on known inputs and compare with the values a
 * reference ARM implementation produces. Covers the NEON/VFP forms the game
 * uses for its matrix maths. */
void cpu_selftest(void) {
  static GuestMem sb;
  GuestMem *saved = g_guest_mem;
  memset(&sb, 0, sizeof sb);
  sb.size = 1u << 20;
  sb.arena = (uint8_t *)calloc(1, sb.size);
  if (!sb.arena) return;
  g_guest_mem = &sb;
  Cpu *c = cpu_create();
  if (!c) { g_guest_mem = saved; free(sb.arena); return; }

  /* d1 = {2,3}, d2 = {4,5}, d6 = {1,1} */
  c->vfp.u[2] = 0x40000000u; c->vfp.u[3] = 0x40400000u;
  c->vfp.u[4] = 0x40800000u; c->vfp.u[5] = 0x40A00000u;
  c->vfp.u[12] = 0x3F800000u; c->vfp.u[13] = 0x3F800000u;
  memset(c->r, 0, sizeof c->r);
  c->r[13] = 0x80000; c->r[15] = 0x1000; c->cpsr = 0x600000D0u;

  uint32_t insn = 0xF3017D12u; /* vmul.f32 d7, d1, d2 */
  memcpy(sb.arena + 0x1000, &insn, 4);
  bool ok1 = arm_exec(c, insn, 0x1000);
  LOGI("selftest", "vmul.f32 d7,d1,d2 -> %g %g (expect 8 15)", *(float *)&c->vfp.u[14],
       *(float *)&c->vfp.u[15]);

  insn = 0xF2067D07u; /* vadd.f32 d7, d6, d7 */
  memcpy(sb.arena + 0x1000, &insn, 4);
  bool ok2 = arm_exec(c, insn, 0x1000);
  LOGI("selftest", "vadd.f32 d7,d6,d7 -> %g %g (expect 9 16)", *(float *)&c->vfp.u[14],
       *(float *)&c->vfp.u[15]);

  insn = 0xF3076D15u; /* vmul.f32 d6, d7, d5 */
  memcpy(sb.arena + 0x1000, &insn, 4);
  bool ok3 = arm_exec(c, insn, 0x1000);
  LOGI("selftest", "vmul.f32 d6,d7,d5 -> %g %g", *(float *)&c->vfp.u[12], *(float *)&c->vfp.u[13]);
  LOGI("selftest", "accepted: %d %d %d", ok1, ok2, ok3);

  /* VFP literal load: the literal is at pc + 8, like LDR.  A decoy word sits
   * at pc + 4, so using the wrong base shows up as NaN instead of pi. */
  {
    uint32_t vldr = 0xED9F0B00u; /* vldr s0, [pc] */
    uint32_t decoy = 0xEAFFFFEBu;
    uint32_t lit = 0x40490FDBu;  /* pi */
    memset(sb.arena + 0x1000, 0, 0x20);
    memcpy(sb.arena + 0x1000, &vldr, 4);
    memcpy(sb.arena + 0x1004, &decoy, 4);
    memcpy(sb.arena + 0x1008, &lit, 4);
    c->r[15] = 0x1000;
    bool okv = arm_exec(c, vldr, 0x1000);
    LOGI("selftest", "vldr s0,[pc] -> %g (expect 3.14159), ok=%d", *(float *)&c->vfp.u[0], okv);
  }

  /* VPUSH/VPOP must round-trip the full doubleword. */
  {
    uint32_t push = 0xED2D8B02u; /* vpush {d8} */
    uint32_t pop = 0xECBD8B02u;  /* vpop {d8} */
    const uint64_t want = 0x400921FB54442D18ull;
    uint64_t before = c->vfp.d[8];
    c->vfp.d[8] = want;
    c->r[13] = 0x80000;
    bool okp = arm_exec(c, push, 0x2000);
    uint32_t mem0 = 0, mem1 = 0;
    memcpy(&mem0, sb.arena + 0x7FFF8, 4);
    memcpy(&mem1, sb.arena + 0x7FFFC, 4);
    c->vfp.d[8] = 0;
    bool okq = arm_exec(c, pop, 0x2000);
    LOGI("selftest", "vpush/vpop d8 -> %016llx (expect %016llx), sp=%08x mem=%08x %08x ok=%d/%d",
         (unsigned long long)c->vfp.d[8], (unsigned long long)want, c->r[13], mem0, mem1,
         okp, okq);
    c->vfp.d[8] = before;
  }

  cpu_destroy(c);
  g_guest_mem = saved;
  free(sb.arena);
}

/* ------------------------------------------------------------------ */
/* Per-instruction fuzz harness (ZI_INSN_FUZZ=in:out)                  */
/* ------------------------------------------------------------------ */

/* Reads "word r0 r1 ... r12 sp lr cpsr" lines, executes each instruction on a
 * sandbox CPU and writes the resulting register file. tools/insn_fuzz.py
 * replays the same cases on Unicorn and compares, so every instruction form
 * the game uses is validated individually. */
void cpu_fuzz_run(const char *in_path, const char *out_path) {
  static GuestMem sb;
  memset(&sb, 0, sizeof sb);
  sb.size = 1u << 20;
  sb.arena = (uint8_t *)calloc(1, sb.size);
  if (!sb.arena) return;
  GuestMem *saved = g_guest_mem;
  g_guest_mem = &sb;
  Cpu *c = cpu_create();
  FILE *in = fopen(in_path, "r");
  FILE *out = fopen(out_path, "w");
  if (!c || !in || !out) {
    if (in) fclose(in);
    if (out) fclose(out);
    g_guest_mem = saved;
    free(sb.arena);
    return;
  }
  char line[512];
  int cases = 0;
  while (fgets(line, sizeof line, in)) {
    unsigned word = 0, regs[17];
    if (sscanf(line, "%x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x", &word, &regs[0],
               &regs[1], &regs[2], &regs[3], &regs[4], &regs[5], &regs[6], &regs[7], &regs[8],
               &regs[9], &regs[10], &regs[11], &regs[12], &regs[13], &regs[14], &regs[15],
               &regs[16]) != 18)
      continue;
    memset(sb.arena, 0, 0x3000);
    for (int i = 0; i < 16; i++) c->r[i] = regs[i];
    c->cpsr = regs[16];
    c->fault[0] = 0;
    memcpy(sb.arena + 0x1000, &word, 4);
    c->r[15] = 0x1000;
    bool ok = arm_exec(c, word, 0x1000);
    if (!ok) {
      fprintf(out, "%08x FAULT\n", word);
    } else {
      fprintf(out, "%08x", word);
      for (int i = 0; i < 13; i++) fprintf(out, " %08x", c->r[i]);
      fprintf(out, " %08x %08x %08x %08x\n", c->r[13], c->r[14], c->r[15], c->cpsr);
    }
    cases++;
  }
  fclose(in);
  fclose(out);
  LOGI("fuzz", "%d instructions executed", cases);
  cpu_destroy(c);
  g_guest_mem = saved;
  free(sb.arena);
}
