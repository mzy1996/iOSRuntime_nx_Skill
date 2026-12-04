/**
 * @file objc.h
 * @brief Objective-C 2.0 runtime bridging guest classes and native classes.
 *
 * iOS applications are Objective-C programs at their outer layer: `main()`
 * calls UIApplicationMain, the app delegate is an Objective-C class compiled
 * into the binary, and framework objects (NSString, UIView...) are messaged
 * with a selector string. Rather than emulating libobjc itself, this file
 * implements the small part of the runtime the application actually needs:
 *
 *  - send dispatch (objc_msgSend / objc_msgSendSuper2 / objc_msgSend_stret),
 *  - reading the application's own class metadata (__objc_classlist,
 *    class_ro_t, method lists) out of the loaded Mach-O image,
 *  - native ("host") classes with C method tables for Foundation/UIKit,
 *  - a minimal class/selector registry and a dispatch cache.
 *
 * Guest-visible object layout: every object starts with `isa` then the
 * instance variables declared by its class. Native classes declare their
 * payload with `ObjcHostHeader`, and their methods cast `self` to it.
 */
#ifndef IOSRT_OBJC_H
#define IOSRT_OBJC_H

#include <stdint.h>
#include <stdbool.h>
#include "iosrt/cpu.h"
#include "iosrt/hle.h"
#include "iosrt/iosrt.h"

/** Object header for native objects (guest layout). */
typedef struct ObjcHostHeader {
  gaddr isa;
  uint32_t refcount;
  uint32_t flags;
} ObjcHostHeader;

/** A method implemented in native code. */
typedef struct ObjcMethod {
  const char *sel;  /**< Selector name, e.g. "initWithFrame:". */
  HleFn fn;         /**< Handler; a0 = self, a1 = _cmd, a2/a3 = first args. */
} ObjcMethod;

/** Register a native class. `instance_size` includes the isa/refcount header.
 *  Returns the guest class object address (also used as the class reference). */
gaddr objc_register_class(const char *name, const char *super_name,
                          uint32_t instance_size, const ObjcMethod *methods, int nmethods);
/** Register class methods (metaclass side) for a native class. */
void objc_register_class_methods(const char *name, const ObjcMethod *methods, int nmethods);

/** Look up a class by name; NULL (0) when unknown. Creates native classes on
 *  first use. Guest classes come from the loaded image metadata. */
gaddr objc_class_named(const char *name);
/** Metaclass of a class. */
gaddr objc_metaclass(gaddr cls);
/** Superclass of a class (0 for the root class). */
gaddr objc_superclass(gaddr cls);
/** Name of a class (guest pointer to a NUL-terminated string). */
const char *objc_class_name(gaddr cls);

/** Intern a selector; returns a guest pointer to the selector name. */
gaddr objc_selector(const char *name);
/** Guest selector pointer -> host string (may return NULL). */
const char *objc_selector_name(gaddr sel);

/** Allocate a native object of `cls` (guest memory, refcount 1). */
gaddr objc_new_object(gaddr cls, uint32_t extra_bytes);
/** Retain/release; safe on 0. */
void objc_retain(gaddr obj);
void objc_release(gaddr obj);
uint32_t objc_refcount(gaddr obj);
/** Autorelease pool support used by NSAutoreleasePool. */
void objc_autorelease(gaddr obj);
void objc_pool_push(void);
void objc_pool_pop(void);

/** Initialise the ObjC runtime and create the root classes. */
void objc_init(Cpu *cpu);
/** Provide the image's __objc_classlist contents (called by the loader). */
void objc_set_class_list(const gaddr *classes, int count);

/** Dispatch entry points (registered as HLE imports). */
uint32_t objc_msgSend(Cpu *cpu, uint32_t recv, uint32_t sel, uint32_t a2, uint32_t a3);
uint32_t objc_msgSendSuper2(Cpu *cpu, uint32_t super_ptr, uint32_t sel, uint32_t a2, uint32_t a3);
uint32_t objc_msgSend_stret(Cpu *cpu, uint32_t ret, uint32_t recv, uint32_t sel, uint32_t a2);

/** Synchronous method call from native code (runs the method to completion). */
uint32_t objc_call(Cpu *cpu, gaddr recv, gaddr sel, int nargs, const uint32_t *args);

/** True when `obj` or a superclass implements `sel` (no call is performed). */
bool objc_responds(gaddr obj, gaddr sel);

/** True when `cls` is (or derives from) `name`. */
bool objc_is_kind_of(gaddr cls, const char *name);

/** Statistics. */
void objc_print_stats(void);

#endif /* IOSRT_OBJC_H */
