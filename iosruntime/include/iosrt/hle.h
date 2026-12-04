/**
 * @file hle.h
 * @brief High Level Emulation: import registry, thunks and guest calls.
 *
 * Every symbol the iOS executable imports (from libSystem, Foundation, UIKit,
 * OpenGLES, OpenAL, libobjc, libstdc++...) is replaced by a native handler.
 * The Mach-O bind opcodes tell us which *slot* must contain which symbol, so
 * the loader writes the HLE thunk address into the slot. A thunk is just a
 * unique guest address inside GUEST_THUNK_BASE; when the interpreter's PC hits
 * it, the native handler runs with the guest argument registers and returns to
 * the guest's link register.
 */
#ifndef IOSRT_HLE_H
#define IOSRT_HLE_H

#include <stdint.h>
#include <stdbool.h>
#include "iosrt/cpu.h"
#include "iosrt/iosrt.h"

/** Native import handler. Arguments are the guest r0..r3 (softfp raw bits). */
typedef uint32_t (*HleFn)(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);

/** Register a code import. `symbol` may include the leading underscore. */
bool hle_register(const char *symbol, HleFn fn);
/** Register a data import: the slot receives `value` (a guest address). */
bool hle_register_data(const char *symbol, gaddr value);
/** Register an alias: `symbol` binds to the same handler/data as `canonical`. */
bool hle_register_alias(const char *symbol, const char *canonical);
/** Mark a symbol as intentionally unimplemented (returns 0, logs once). */
bool hle_register_stub(const char *symbol);

/**
 * Resolve a symbol to the guest address the loader should store in a bind slot.
 * Order: exact registered data/code, ObjC class prefixes (handled by objc.c),
 * runtime-provided data (selectors, constant structs), else an auto-created
 * "unimplemented" thunk that logs its first use and returns 0.
 */
gaddr hle_resolve(const char *symbol);

/** Invoke the handler for a thunk address. Called by the interpreter. */
void hle_invoke(Cpu *cpu, gaddr thunk);

/** Resolve a registered import's thunk address (0 when unknown). */
gaddr hle_thunk_for_symbol(const char *symbol);

/**
 * Install a native replacement for a function defined inside the guest image.
 * Native code (the iOS platform/online layer compiled as ARMv7 Thumb) is
 * replaced by symbol name; the interpreter dispatches to `fn` whenever the
 * program counter equals `target`.
 */
void hle_hook(gaddr target, HleFn fn, const char *name);
bool hle_hook_lookup(gaddr pc, HleFn *out);
bool hle_hook_lookup_named(gaddr pc, HleFn *out, const char **name);
/** Invoke a hook handler and return to the guest's link register. */
void hle_invoke_hook(Cpu *cpu, HleFn fn, const char *name);

/** Statistics / diagnostics. */
void hle_print_stats(void);
/** Dump the most recent import calls (used when the guest faults). */
void hle_dump_history(void);
/** Number of registered imports. */
int hle_count(void);
/** Find generation-time metadata for a symbol (debug symbols, types). */
const char *hle_symbol_name(gaddr thunk);

/**
 * Guest thread support: the iOS app creates pthreads (Irrlicht, streaming).
 * Our runtime runs guest threads cooperatively on the host (see thread.c).
 * These helpers are what HLE handlers use to yield.
 */
void hle_thread_yield(Cpu *cpu);

/** Request guest exit (implemented by platform layer). */
void hle_exit(Cpu *cpu, int code);

#endif /* IOSRT_HLE_H */
