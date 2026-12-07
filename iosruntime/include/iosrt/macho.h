/**
 * @file macho.h
 * @brief 32-bit ARM Mach-O executable loader (no rebasing required).
 *
 * The loader maps __TEXT/__DATA at the exact virtual addresses the binary was
 * linked at (iOS applications are non-PIE: LC_UNIXTHREAD points at an absolute
 * entry point). Keeping the original addresses means every absolute pointer
 * embedded by the linker - literal pools, switch tables, vtables, C++
 * RTTI - is already correct, so no relocation pass is needed at all. Only the
 * dynamic bind slots (__nl_symbol_ptr/__lazy_symbol_ptr and ObjC superclass /
 * class references) must be filled with HLE thunks, which is done from the
 * LC_DYLD_INFO_ONLY bind opcode streams.
 */
#ifndef IOSRT_MACHO_H
#define IOSRT_MACHO_H

#include <stdint.h>
#include <stdbool.h>
#include "iosrt/iosrt.h"
#include "iosrt/mem.h"

typedef struct MachoSection {
  char seg[17];
  char name[17];
  gaddr addr;
  uint32_t size;
  uint32_t offset;
  uint32_t flags;
  uint32_t reserved1; /**< index into the indirect symbol table */
  uint32_t reserved2; /**< entry count */
} MachoSection;

typedef struct MachoSegment {
  char name[17];
  gaddr vmaddr;
  uint32_t vmsize;
  uint32_t fileoff;
  uint32_t filesize;
} MachoSegment;

typedef struct MachoImage {
  uint8_t *raw;            /**< File contents. */
  size_t raw_size;         /**< File size. */
  gaddr base;              /**< Lowest mapped address. */
  gaddr entry;             /**< Entry point (LC_UNIXTHREAD pc). */
  MachoSegment segs[8];
  int nsegs;
  MachoSection sects[40];
  int nsects;
  char **dylibs;
  int ndylibs;
  /** __mod_init_func entries (absolute guest addresses). */
  gaddr *inits;
  int ninits;
  /** Address range that the image occupies. */
  gaddr image_start, image_end;
  /** Statistics. */
  int nbind_slots, nbind_unique, npagezero;
} MachoImage;

/**
 * Extract the ARM slice of `path` and map it into guest memory.
 * Returns false on error (reason logged). `m` must be zeroed by the caller.
 */
bool macho_load(MachoImage *m, const char *path, GuestMem *mem);

/** Free the image file buffer (guest memory is owned by the arena). */
void macho_unload(MachoImage *m);

/** Resolve a symbol defined by the image (strips nothing, exact name match). */
gaddr macho_sym(const MachoImage *m, const char *name);

/** Number of defined (N_SECT) symbols in the image. */
int macho_symbol_count(const MachoImage *m);
/** Fetch defined symbol `index`; returns false when out of range.
 *  `value` receives the address with the Thumb bit applied, `thumb` reports
 *  whether the symbol is a Thumb function. */
bool macho_symbol_at(const MachoImage *m, int index, const char **name, gaddr *value, bool *thumb);

/** Visit every __mod_init_func entry. */
void macho_for_each_init(const MachoImage *m, void (*fn)(gaddr init, void *user), void *user);

/** Diagnostic dump of segments/sections/imports. */
void macho_print(const MachoImage *m);

#endif /* IOSRT_MACHO_H */
