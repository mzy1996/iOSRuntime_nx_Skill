/**
 * @file iosrt.h
 * @brief iOS Runtime for Nintendo Switch ("iOSRuntime_nx") - common definitions.
 *
 * The runtime executes a 32-bit iOS (ARMv7) application binary on a 64-bit
 * AArch64 host by combining:
 *
 *   1. a Mach-O loader that maps the original executable at its linked
 *      addresses (no rebasing needed: iOS app images are non-PIE),
 *   2. an ARMv7/VFP interpreter (the Switch cannot execute AArch32 at EL0),
 *   3. a High Level Emulation (HLE) layer replacing the Apple frameworks
 *      (Foundation, UIKit, CoreGraphics, OpenGL ES, OpenAL, libSystem,
 *      libobjc, libstdc++/libgcc) with native implementations on top of
 *      libnx / the host C library.
 *
 * The guest sees a flat 32-bit address space backed by one host arena:
 *
 *   0x00000000 - 0x00000FFF   unmapped (null page, faults are trapped)
 *   0x00001000 - 0x00600000   Mach-O image, at the addresses it was linked at
 *   0x01000000 - ...          guest heap (allocator managed)
 *   ...        - stack_top    guest main stack (grows down)
 *   0x60000000 - 0x6007FFFF   HLE import thunks
 *   0x60100000 - 0x601FFFFF   HLE -> guest call return sentinels
 *
 * Everything above lives inside one host allocation (the "arena"), so guest
 * pointers stay 32-bit and translate to host pointers with a single add.
 */
#ifndef IOSRT_IOSRT_H
#define IOSRT_IOSRT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define IOSRT_VERSION "1.0.0"

/** Guest virtual address (always 32-bit, even on the 64-bit host). */
typedef uint32_t gaddr;

/** Guest address of the Mach-O image base (first mapped page). */
#define GUEST_IMAGE_BASE 0x00001000u
/** Highest image address the loader accepts (__TEXT + __DATA + slack). */
#define GUEST_IMAGE_LIMIT 0x00600000u
/** Guest heap starts here (above the image). */
#define GUEST_HEAP_BASE 0x01000000u
/** Fixed guest address space reserved for HLE import thunks. */
#define GUEST_THUNK_BASE 0x60000000u
#define GUEST_THUNK_LIMIT 0x60080000u
/** Return sentinels used by HLE -> guest calls, one 4-byte slot per depth. */
#define GUEST_RET_BASE 0x60100000u
#define GUEST_RET_LIMIT 0x60200000u
/** Maximum nesting of HLE -> guest calls. */
#define GUEST_CALL_MAX_DEPTH 4096
/** Guest main stack size. */
#define GUEST_STACK_SIZE 0x00100000u
/** Default arena size (host allocation backing the 32-bit guest space). */
#define GUEST_ARENA_DEFAULT (512u * 1024u * 1024u)
/** Minimum arena size accepted (image + a small heap). */
#define GUEST_ARENA_MIN (64u * 1024u * 1024u)

/** Runtime configuration, filled from the platform layer / config file. */
typedef struct IosrtConfig {
  const char *app_dir;      /**< Host path of the extracted .app bundle. */
  const char *data_dir;     /**< Host path for saves/logs (writable). */
  const char *executable;   /**< Path of the Mach-O executable inside app_dir. */
  uint32_t arena_size;      /**< Bytes of guest address space to back. */
  int width, height;        /**< Presentation size (0 = platform default). */
  int present_rotate;       /**< Clockwise rotation applied when presenting: 0, 90 or 270. */
  bool present_flip;        /**< Flip vertically after rotating (bottom-up drawable). */
  bool trace_imports;       /**< Log every HLE import invocation. */
  bool trace_boot;          /**< Log loader/boot diagnostics. */
  uint64_t max_instructions;/**< Stop after N guest instructions (0 = none). */
  int max_frames;           /**< Stop after N presented frames (0 = none). */
} IosrtConfig;

/** Fill cfg with defaults (NULL-safe). */
void iosrt_config_defaults(IosrtConfig *cfg);

#endif /* IOSRT_IOSRT_H */
