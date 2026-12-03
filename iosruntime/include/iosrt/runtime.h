/**
 * @file runtime.h
 * @brief Top-level runtime bootstrap and guest entry.
 */
#ifndef IOSRT_RUNTIME_H
#define IOSRT_RUNTIME_H

#include "iosrt/iosrt.h"
#include "iosrt/mem.h"
#include "iosrt/macho.h"
#include "iosrt/cpu.h"

/** Global runtime state. */
typedef struct Iosrt {
  IosrtConfig cfg;
  GuestMem mem;
  MachoImage image;
  Cpu *cpu;
  bool running;
} Iosrt;

extern Iosrt g_iosrt;

/**
 * Boot the guest application:
 *   1. reserve guest memory and load the Mach-O image,
 *   2. register HLE imports and bind the image's import slots,
 *   3. initialise the Objective-C runtime and native classes,
 *   4. run C/C++ static constructors (__mod_init_func),
 *   5. call the guest entry point (which normally never returns:
 *      UIApplicationMain runs the game loop).
 *
 * Returns the guest exit code, or a negative value on fatal error.
 */
int iosrt_run(const IosrtConfig *cfg);

/** Allocate the guest stack, push argv and call `fn` on the guest. */
uint32_t iosrt_call_guest_main(gaddr fn, int argc, char **argv);

/** Request a clean shutdown (used by the platform layer / menu). */
void iosrt_request_exit(int code);

#endif /* IOSRT_RUNTIME_H */
