/**
 * @file cpu.h
 * @brief ARMv7-A (ARM + Thumb-2 + VFPv3) interpreter.
 *
 * The iOS binary is a 32-bit ARM executable, but the Switch's Cortex-A57 runs
 * in AArch64 and cannot execute AArch32 instructions at EL0. The interpreter
 * is therefore the execution engine: it decodes guest instructions and updates
 * the guest register file.
 *
 * Imported functions live at fixed addresses inside GUEST_THUNK_BASE..LIMIT.
 * When the program counter enters that range the interpreter dispatches to a
 * native HLE handler (see hle.h) instead of executing code. The handler runs on
 * the host stack and a `cpu_call()` from it re-enters the interpreter.
 */
#ifndef IOSRT_CPU_H
#define IOSRT_CPU_H

#include <stdint.h>
#include <stdbool.h>
#include "iosrt/iosrt.h"

/** CPSR bits. */
#define CPSR_N (1u << 31)
#define CPSR_Z (1u << 30)
#define CPSR_C (1u << 29)
#define CPSR_V (1u << 28)
#define CPSR_Q (1u << 27)
#define CPSR_T (1u << 5)
#define CPSR_F (1u << 6)
#define CPSR_I (1u << 7)
#define CPSR_MODE_MASK 0x1Fu
#define CPSR_MODE_USER 0x10u
#define CPSR_MODE_SVC 0x13u

/** Stop reasons returned by cpu_run(). */
typedef enum CpuStop {
  CPU_STOP_RETURN = 0, /**< Reached the requested return sentinel. */
  CPU_STOP_HALT = 1,   /**< Guest executed an exit/halt request. */
  CPU_STOP_FAULT = 2,  /**< Invalid memory access or undefined instruction. */
  CPU_STOP_BUDGET = 3, /**< Instruction budget exhausted. */
  CPU_STOP_ERROR = 4,  /**< Internal error (should not happen). */
} CpuStop;

/** VFP register file: 32 double words, viewable as 64 singles. */
typedef union CpuVfp {
  uint64_t d[32];
  uint32_t u[64];
  double fd[32];
  float fs[64];
  uint8_t b[256];
} CpuVfp;

typedef struct Cpu {
  /** r[0..12] general, r[13]=sp, r[14]=lr, r[15]=pc. */
  uint32_t r[16];
  uint32_t cpsr;
  uint32_t spsr;
  CpuVfp vfp;
  uint32_t fpscr;
  /** HLE -> guest call nesting depth. */
  int call_depth;
  /** Set by a handler that wants to tail-call guest code (objc_msgSend). */
  bool tail_call;
  /** IT block state (Thumb). */
  uint8_t itstate;
  /** Set when the guest requested exit (see hle_exit). */
  bool halted;
  int exit_code;
  /** Last fault description. */
  char fault[192];
  gaddr fault_pc;
  gaddr fault_addr;
  bool fault_is_write;
  /** Statistics. */
  uint64_t insns;
  /** Opaque interpreter state (block cache etc). */
  void *priv;
} Cpu;

/** Global CPU instance used by the runtime (single-threaded guest). */
extern Cpu *g_cpu;

Cpu *cpu_create(void);
void cpu_destroy(Cpu *cpu);
/** Reset registers to a fresh user-mode state with the given entry/stack. */
void cpu_reset(Cpu *cpu, gaddr entry, gaddr sp);

/**
 * Execute guest code until:
 *  - the program counter equals `until_pc` (CPU_STOP_RETURN),
 *  - the guest halts (CPU_STOP_HALT),
 *  - a fault occurs (CPU_STOP_FAULT),
 *  - `budget` instructions were executed (CPU_STOP_BUDGET; 0 = unlimited).
 */
CpuStop cpu_run(Cpu *cpu, gaddr until_pc, uint64_t budget);

/**
 * Call a guest function from native code. Arguments are passed following the
 * iOS ARM (AAPCS, softfp) convention: the first four go in r0..r3 and the rest
 * on the guest stack. Returns the value left in r0.
 */
uint32_t cpu_call(Cpu *cpu, gaddr fn, int nargs, const uint32_t *args);
uint64_t cpu_call64(Cpu *cpu, gaddr fn, int nargs, const uint32_t *args);
/** Variadic convenience wrappers (arguments are uint32_t / gaddr values). */
uint32_t cpu_invoke(Cpu *cpu, gaddr fn, int nargs, ...);
uint64_t cpu_invoke64(Cpu *cpu, gaddr fn, int nargs, ...);

/** Raw guest memory access used by HLE handlers (faults are reported). */
uint32_t cpu_read32(Cpu *cpu, gaddr addr);
uint16_t cpu_read16(Cpu *cpu, gaddr addr);
uint8_t cpu_read8(Cpu *cpu, gaddr addr);
void cpu_write32(Cpu *cpu, gaddr addr, uint32_t value);
void cpu_write16(Cpu *cpu, gaddr addr, uint16_t value);
void cpu_write8(Cpu *cpu, gaddr addr, uint8_t value);
/** Read a 32-byte C string into `out`; returns out (always NUL terminated). */
char *cpu_read_cstr(Cpu *cpu, gaddr addr, char *out, size_t outsize);
/** Integer/pointer argument by index (0..3 from registers, 4+ from the stack). */
uint32_t cpu_arg(Cpu *cpu, int index);
/** Set the return value of the current HLE call (registers r0/r1). */
void cpu_set_result(Cpu *cpu, uint32_t value);
void cpu_set_result64(Cpu *cpu, uint64_t value);
/** Visit the ARM/Thumb register state for diagnostics. */
void cpu_dump(Cpu *cpu, const char *tag);

#endif /* IOSRT_CPU_H */
