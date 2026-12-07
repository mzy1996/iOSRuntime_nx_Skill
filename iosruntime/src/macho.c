/**
 * @file macho.c
 * @brief 32-bit ARM Mach-O executable loader.
 *
 * iOS applications are built as non-PIE Mach-O executables, so the linker has
 * already resolved every internal reference to an absolute address. Loading the
 * image at the addresses it was linked at makes all of those references valid
 * without any relocation. The only runtime fixups we perform are the dynamic
 * bind slots described by LC_DYLD_INFO_ONLY: each slot is filled with the HLE
 * thunk of the symbol it imports (or the address of a data object provided by
 * the runtime).
 */
#include "iosrt/macho.h"
#include "iosrt/hle.h"
#include "iosrt/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "macho"

/* Mach-O constants (32-bit). */
#define MH_MAGIC 0xFEEDFACEu
#define MH_MAGIC_64 0xFEEDFACFu
#define FAT_MAGIC 0xCAFEBABEu
#define MH_EXECUTE 2u
#define CPU_TYPE_ARM 12u
#define CPU_SUBTYPE_ARM_V7 9u
#define CPU_SUBTYPE_ARM_V7S 11u
#define CPU_SUBTYPE_ARM_V6 6u

#define LC_SEGMENT 0x1u
#define LC_SYMTAB 0x2u
#define LC_UNIXTHREAD 0x5u
#define LC_DYSYMTAB 0xBu
#define LC_LOAD_DYLIB 0xCu
#define LC_LOAD_WEAK_DYLIB 0x80000018u
#define LC_SEGMENT_64 0x19u
#define LC_DYLD_INFO 0x22u
#define LC_DYLD_INFO_ONLY 0x80000022u

/* dyld bind opcodes. */
#define BIND_OPCODE_MASK 0xF0u
#define BIND_IMMEDIATE_MASK 0x0Fu
#define BIND_OPCODE_DONE 0x00u
#define BIND_OPCODE_SET_DYLIB_ORDINAL_IMM 0x10u
#define BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB 0x20u
#define BIND_OPCODE_SET_DYLIB_SPECIAL_IMM 0x30u
#define BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM 0x40u
#define BIND_OPCODE_SET_TYPE_IMM 0x50u
#define BIND_OPCODE_SET_ADDEND_SLEB 0x60u
#define BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB 0x70u
#define BIND_OPCODE_ADD_ADDR_ULEB 0x80u
#define BIND_OPCODE_DO_BIND 0x90u
#define BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB 0xA0u
#define BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED 0xB0u
#define BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB 0xC0u

typedef struct LoadCmdInfo {
  uint32_t cmd, size, off;
} LoadCmdInfo;

typedef struct DyldInfo {
  uint32_t rebase_off, rebase_size;
  uint32_t bind_off, bind_size;
  uint32_t weak_bind_off, weak_bind_size;
  uint32_t lazy_bind_off, lazy_bind_size;
  uint32_t export_off, export_size;
  bool present;
} DyldInfo;

typedef struct Symtab {
  uint32_t symoff, nsyms, stroff, strsize;
  uint32_t indirect_off, indirect_count;
  bool present;
} Symtab;

struct MachoParse {
  uint8_t *data;
  size_t size;
  uint32_t cputype, cpusubtype, filetype, ncmds, flags;
  LoadCmdInfo cmds[64];
  int ncmds_found;
  DyldInfo dyld;
  Symtab symtab;
  gaddr entry;
  char dylibs[24][192];
  int ndylibs;
};

static uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

static bool read_file(const char *path, uint8_t **out, size_t *out_size) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    LOGE(TAG, "cannot open executable '%s'", path);
    return false;
  }
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
  long sz = ftell(f);
  if (sz <= 0) { fclose(f); return false; }
  rewind(f);
  uint8_t *buf = (uint8_t *)malloc((size_t)sz);
  if (!buf) { fclose(f); return false; }
  size_t got = fread(buf, 1, (size_t)sz, f);
  fclose(f);
  if (got != (size_t)sz) { free(buf); return false; }
  *out = buf;
  *out_size = got;
  return true;
}

/* Select the ARM slice of a (possibly fat) Mach-O file. */
static const uint8_t *select_slice(const uint8_t *data, size_t size, size_t *slice_size,
                                  uint32_t *subtype_out) {
  if (size < 8) return NULL;
  uint32_t magic = rd32(data);
  if (magic == FAT_MAGIC) {
    uint32_t nfat = rd32(data + 4);
    if (nfat > 8) return NULL;
    const uint8_t *best = NULL;
    size_t best_size = 0;
    uint32_t best_sub = 0;
    int best_rank = -1;
    for (uint32_t i = 0; i < nfat; i++) {
      const uint8_t *a = data + 8 + i * 20;
      if ((size_t)(a - data) + 20 > size) return NULL;
      uint32_t cputype = rd32(a), cpusub = rd32(a + 4), offset = rd32(a + 8), sz = rd32(a + 12);
      if (cputype != CPU_TYPE_ARM) continue;
      if ((size_t)offset + sz > size) continue;
      int rank = (cpusub == CPU_SUBTYPE_ARM_V7) ? 3 : (cpusub == CPU_SUBTYPE_ARM_V7S) ? 2
                : (cpusub == CPU_SUBTYPE_ARM_V6) ? 1 : 0;
      if (rank > best_rank) {
        best_rank = rank;
        best = data + offset;
        best_size = sz;
        best_sub = cpusub;
      }
    }
    if (!best) return NULL;
    *slice_size = best_size;
    if (subtype_out) *subtype_out = best_sub;
    return best;
  }
  if (magic == MH_MAGIC || magic == MH_MAGIC_64) {
    *slice_size = size;
    if (subtype_out) *subtype_out = 0;
    return data;
  }
  return NULL;
}

static bool parse_header(struct MachoParse *p) {
  const uint8_t *h = p->data;
  if (p->size < 28) return false;
  if (rd32(h) != MH_MAGIC) {
    LOGE(TAG, "not a 32-bit Mach-O image");
    return false;
  }
  p->cputype = rd32(h + 4);
  p->cpusubtype = rd32(h + 8);
  p->filetype = rd32(h + 12);
  p->ncmds = rd32(h + 16);
  p->flags = rd32(h + 24);
  if (p->cputype != CPU_TYPE_ARM) {
    LOGE(TAG, "unexpected cputype %u (need ARM)", p->cputype);
    return false;
  }
  if (p->filetype != MH_EXECUTE) LOGW(TAG, "filetype %u is not MH_EXECUTE", p->filetype);
  uint32_t off = 28;
  for (uint32_t i = 0; i < p->ncmds && p->ncmds_found < (int)(sizeof(p->cmds) / sizeof(p->cmds[0])); i++) {
    if ((size_t)off + 8 > p->size) return false;
    uint32_t cmd = rd32(h + off), sz = rd32(h + off + 4);
    if (sz < 8 || (size_t)off + sz > p->size) return false;
    p->cmds[p->ncmds_found].cmd = cmd;
    p->cmds[p->ncmds_found].size = sz;
    p->cmds[p->ncmds_found].off = off;
    p->ncmds_found++;

    if (cmd == LC_DYLD_INFO || cmd == LC_DYLD_INFO_ONLY) {
      p->dyld.rebase_off = rd32(h + off + 8);
      p->dyld.rebase_size = rd32(h + off + 12);
      p->dyld.bind_off = rd32(h + off + 16);
      p->dyld.bind_size = rd32(h + off + 20);
      p->dyld.weak_bind_off = rd32(h + off + 24);
      p->dyld.weak_bind_size = rd32(h + off + 28);
      p->dyld.lazy_bind_off = rd32(h + off + 32);
      p->dyld.lazy_bind_size = rd32(h + off + 36);
      p->dyld.export_off = rd32(h + off + 40);
      p->dyld.export_size = rd32(h + off + 44);
      p->dyld.present = true;
    } else if (cmd == LC_SYMTAB && sz >= 24) {
      p->symtab.symoff = rd32(h + off + 8);
      p->symtab.nsyms = rd32(h + off + 12);
      p->symtab.stroff = rd32(h + off + 16);
      p->symtab.strsize = rd32(h + off + 20);
      p->symtab.present = true;
    } else if (cmd == LC_DYSYMTAB && sz >= 64) {
      p->symtab.indirect_off = rd32(h + off + 56);
      p->symtab.indirect_count = rd32(h + off + 60);
    } else if (cmd == LC_UNIXTHREAD) {
      /* ARM thread state: r0..r12, sp, lr, pc, cpsr after flavor/count. */
      if (sz >= 16 + 17 * 4) p->entry = rd32(h + off + 16 + 15 * 4);
    } else if (cmd == LC_LOAD_DYLIB || cmd == LC_LOAD_WEAK_DYLIB) {
      if (p->ndylibs < 24) {
        uint32_t name_off = rd32(h + off + 8);
        if (name_off < sz) {
          const char *name = (const char *)(h + off + name_off);
          size_t max = sz - name_off;
          size_t len = strnlen(name, max);
          if (len < sizeof(p->dylibs[0])) {
            memcpy(p->dylibs[p->ndylibs], name, len);
            p->dylibs[p->ndylibs][len] = 0;
            p->ndylibs++;
          }
        }
      }
    }
    off += sz;
  }
  return true;
}

void macho_unload(MachoImage *m) {
  free(m->raw);
  free(m->dylibs);
  free(m->inits);
  memset(m, 0, sizeof(*m));
}

#define ULEB(data, end, out, pos)                                        \
  do {                                                                   \
    uint64_t _v = 0;                                                     \
    int _shift = 0;                                                      \
    while ((pos) < (end)) {                                              \
      uint8_t _b = (data)[(pos)++];                                      \
      _v |= (uint64_t)(_b & 0x7F) << _shift;                             \
      _shift += 7;                                                       \
      if (!(_b & 0x80)) break;                                           \
    }                                                                    \
    (out) = _v;                                                          \
  } while (0)

#define SLEB(data, end, out, pos)                                        \
  do {                                                                   \
    int64_t _v = 0;                                                      \
    int _shift = 0;                                                      \
    uint8_t _b = 0;                                                      \
    while ((pos) < (end)) {                                              \
      _b = (data)[(pos)++];                                              \
      _v |= (int64_t)(_b & 0x7F) << _shift;                              \
      _shift += 7;                                                       \
      if (!(_b & 0x80)) break;                                           \
    }                                                                    \
    if (_shift < 64 && (_b & 0x40)) _v |= -((int64_t)1 << _shift);        \
    (out) = _v;                                                          \
  } while (0)

/* Fill __la_symbol_ptr / __nl_symbol_ptr slots from the indirect symbol table.
 * Old iOS binaries pre-bind those slots to dyld_stub_binder, which the port does
 * not have, so the stub would jump into nowhere on its first call. */
static int apply_symbol_pointers(GuestMem *mem, MachoImage *m, const struct MachoParse *p,
                                 const uint8_t *slice, size_t slice_size) {
  if (!p->symtab.present || p->symtab.indirect_count == 0) return 0;
  if ((uint64_t)p->symtab.indirect_off + (uint64_t)p->symtab.indirect_count * 4 > slice_size)
    return 0;
  const uint8_t *ind = slice + p->symtab.indirect_off;
  int filled = 0;
  for (int i = 0; i < m->nsects; i++) {
    MachoSection *sec = &m->sects[i];
    if (strcmp(sec->name, "__la_symbol_ptr") != 0 && strcmp(sec->name, "__nl_symbol_ptr") != 0)
      continue;
    uint32_t n = sec->size / 4;
    for (uint32_t j = 0; j < n; j++) {
      uint32_t isym = sec->reserved1 + j;
      if (isym >= p->symtab.indirect_count) break;
      uint32_t sym_idx = rd32(ind + isym * 4);
      if (sym_idx & 0xC0000000u) continue; /* LOCAL / ABS */
      if (sym_idx >= p->symtab.nsyms) continue;
      const uint8_t *se = slice + p->symtab.symoff + sym_idx * 12;
      uint32_t strx = rd32(se);
      if (strx >= p->symtab.strsize) continue;
      const char *name = (const char *)(slice + p->symtab.stroff + strx);
      gaddr target = hle_resolve(name);
      if (!target) {
        LOGW("macho", "unbound symbol pointer %s", name);
        continue;
      }
      gaddr slot = sec->addr + (gaddr)j * 4;
      gmem_write(mem, slot, &target, 4);
      filled++;
    }
  }
  return filled;
}

/* Apply one dyld bind stream into guest memory. */
static int apply_bind_stream(Cpu *cpu_unused, GuestMem *mem, const MachoImage *m,
                             const uint8_t *data, size_t size, bool lazy) {
  (void)cpu_unused;
  size_t pos = 0;
  int applied = 0;
  uint32_t seg_index = 1;
  uint64_t seg_offset = 0;
  char symbol[512] = {0};
  int ordinal = 0;

  while (pos < size) {
    uint8_t byte = data[pos++];
    uint8_t op = byte & BIND_OPCODE_MASK;
    uint8_t imm = byte & BIND_IMMEDIATE_MASK;
    switch (op) {
      case BIND_OPCODE_DONE:
        if (!lazy) { pos = size; }
        break;
      case BIND_OPCODE_SET_DYLIB_ORDINAL_IMM:
        ordinal = imm;
        break;
      case BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB: {
        uint64_t v;
        ULEB(data, size, v, pos);
        ordinal = (int)v;
        break;
      }
      case BIND_OPCODE_SET_DYLIB_SPECIAL_IMM:
        ordinal = imm ? (int8_t)(imm | 0xF0) : 0;
        break;
      case BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM: {
        size_t n = 0;
        while (pos < size && data[pos] && n + 1 < sizeof(symbol)) symbol[n++] = (char)data[pos++];
        symbol[n] = 0;
        while (pos < size && data[pos]) pos++;
        if (pos < size) pos++; /* NUL */
        break;
      }
      case BIND_OPCODE_SET_TYPE_IMM:
        break;
      case BIND_OPCODE_SET_ADDEND_SLEB: {
        int64_t v;
        SLEB(data, size, v, pos);
        break;
      }
      case BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB: {
        uint64_t v;
        ULEB(data, size, v, pos);
        seg_index = imm;
        seg_offset = v;
        break;
      }
      case BIND_OPCODE_ADD_ADDR_ULEB: {
        uint64_t v;
        ULEB(data, size, v, pos);
        seg_offset += v;
        break;
      }
      case BIND_OPCODE_DO_BIND: {
        if (seg_index < (uint32_t)m->nsegs && symbol[0]) {
          gaddr slot = m->segs[seg_index].vmaddr + (gaddr)seg_offset;
          gaddr target = hle_resolve(symbol);
          gmem_write(mem, slot, &target, 4);
          applied++;
        }
        seg_offset += 4;
        break;
      }
      case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB: {
        if (seg_index < (uint32_t)m->nsegs && symbol[0]) {
          gaddr slot = m->segs[seg_index].vmaddr + (gaddr)seg_offset;
          gaddr target = hle_resolve(symbol);
          gmem_write(mem, slot, &target, 4);
          applied++;
        }
        uint64_t v;
        ULEB(data, size, v, pos);
        seg_offset += v + 4;
        break;
      }
      case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED: {
        if (seg_index < (uint32_t)m->nsegs && symbol[0]) {
          gaddr slot = m->segs[seg_index].vmaddr + (gaddr)seg_offset;
          gaddr target = hle_resolve(symbol);
          gmem_write(mem, slot, &target, 4);
          applied++;
        }
        seg_offset += (uint64_t)imm * 4 + 4;
        break;
      }
      case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB: {
        uint64_t count, skip;
        ULEB(data, size, count, pos);
        ULEB(data, size, skip, pos);
        for (uint64_t i = 0; i < count; i++) {
          if (seg_index < (uint32_t)m->nsegs && symbol[0]) {
            gaddr slot = m->segs[seg_index].vmaddr + (gaddr)seg_offset;
            gaddr target = hle_resolve(symbol);
            gmem_write(mem, slot, &target, 4);
            applied++;
          }
          seg_offset += skip + 4;
        }
        break;
      }
      default:
        LOGE(TAG, "unknown bind opcode %02x at %zu", byte, pos - 1);
        return applied;
    }
  }
  return applied;
}

/* True when the loaded image predates LC_DYLD_INFO (the iPhone/iPod builds).
 * The ObjC layer fallback is only needed for those. */
bool g_image_legacy;

bool macho_load(MachoImage *m, const char *path, GuestMem *mem) {
  memset(m, 0, sizeof(*m));
  uint8_t *file = NULL;
  size_t file_size = 0;
  if (!read_file(path, &file, &file_size)) return false;

  size_t slice_size = 0;
  uint32_t subtype = 0;
  const uint8_t *slice = select_slice(file, file_size, &slice_size, &subtype);
  if (!slice) {
    LOGE(TAG, "no ARM slice in '%s'", path);
    free(file);
    return false;
  }

  static struct MachoParse p;
  memset(&p, 0, sizeof(p));
  p.data = (uint8_t *)slice;
  p.size = slice_size;
  if (!parse_header(&p)) {
    free(file);
    return false;
  }

  static const char *arch_names[] = {"arm", "armv6", "armv7", "armv7s"};
  int arch_idx = subtype == CPU_SUBTYPE_ARM_V6 ? 1 : subtype == CPU_SUBTYPE_ARM_V7 ? 2
                 : subtype == CPU_SUBTYPE_ARM_V7S ? 3 : 0;
  LOGI(TAG, "image: %s, %s, %u bytes, %d load commands, entry %08x", path, arch_names[arch_idx],
       (unsigned)slice_size, p.ncmds_found, p.entry);

  /* Allocate the image description. */
  m->raw = file;
  m->raw_size = file_size;
  m->entry = p.entry;
  m->ndylibs = p.ndylibs;
  m->dylibs = (char **)calloc((size_t)p.ndylibs + 1, sizeof(char *));
  for (int i = 0; i < p.ndylibs; i++) m->dylibs[i] = strdup(p.dylibs[i]);

  /* Map segments and describe sections. */
  gaddr image_start = 0xFFFFFFFFu, image_end = 0;
  for (int ci = 0; ci < p.ncmds_found; ci++) {
    const LoadCmdInfo *ci_p = &p.cmds[ci];
    if (ci_p->cmd != LC_SEGMENT) continue;
    const uint8_t *h = p.data;
    uint32_t off = ci_p->off;
    char name[17] = {0};
    memcpy(name, h + off + 8, 16);
    uint32_t vmaddr = rd32(h + off + 24);
    uint32_t vmsize = rd32(h + off + 28);
    uint32_t fileoff = rd32(h + off + 32);
    uint32_t filesize = rd32(h + off + 36);
    uint32_t nsects = rd32(h + off + 48);

    /* __PAGEZERO must stay in the segment array: the bind opcodes index
     * segments by their load-command order, which includes it. */
    bool pagezero = (strcmp(name, "__PAGEZERO") == 0);
    if (pagezero) m->npagezero = 1;
    if (m->nsegs < (int)(sizeof(m->segs) / sizeof(m->segs[0]))) {
      MachoSegment *s = &m->segs[m->nsegs++];
      snprintf(s->name, sizeof(s->name), "%s", name);
      s->vmaddr = vmaddr;
      s->vmsize = vmsize;
      s->fileoff = fileoff;
      s->filesize = filesize;
    }
    if (vmaddr < image_start) image_start = vmaddr;
    if (vmaddr + vmsize > image_end) image_end = vmaddr + vmsize;

    /* Load file-backed contents (skip __LINKEDIT and __PAGEZERO). */
    if (!pagezero && strcmp(name, "__LINKEDIT") != 0 && filesize) {
      if ((uint64_t)fileoff + filesize > slice_size) {
        LOGE(TAG, "segment %s exceeds file size", name);
        return false;
      }
      if (!gmem_write(mem, vmaddr, slice + fileoff, filesize)) {
        LOGE(TAG, "segment %s (%08x+%x) does not fit the guest arena", name, vmaddr, filesize);
        return false;
      }
    }
    /* Copy section descriptors. */
    uint32_t so = off + 56;
    for (uint32_t si = 0; si < nsects && m->nsects < (int)(sizeof(m->sects) / sizeof(m->sects[0])); si++) {
      MachoSection *sec = &m->sects[m->nsects++];
      memcpy(sec->name, p.data + so, 16);
      memcpy(sec->seg, p.data + so + 16, 16);
      sec->name[16] = 0;
      sec->seg[16] = 0;
      sec->addr = rd32(p.data + so + 32);
      sec->size = rd32(p.data + so + 36);
      sec->offset = rd32(p.data + so + 40);
      sec->flags = rd32(p.data + so + 52);
      sec->reserved1 = rd32(p.data + so + 60);
      sec->reserved2 = rd32(p.data + so + 64);
      so += 68;
    }
  }
  m->image_start = image_start;
  m->image_end = image_end;

  /* __mod_init_func (C/C++ static constructors). */
  for (int i = 0; i < m->nsects; i++) {
    if (strcmp(m->sects[i].name, "__mod_init_func") == 0) {
      m->ninits = (int)(m->sects[i].size / 4);
      m->inits = (gaddr *)calloc((size_t)m->ninits, sizeof(gaddr));
      for (int j = 0; j < m->ninits; j++) {
        uint32_t v = 0;
        gmem_read(mem, m->sects[i].addr + (gaddr)j * 4, &v, 4);
        m->inits[j] = v;
      }
      LOGI(TAG, "%d C/C++ static constructors (__mod_init_func)", m->ninits);
      break;
    }
  }

  /* Dynamic bind slots. */
  if (p.dyld.present) {
    int n = 0;
    if (p.dyld.bind_size)
      n += apply_bind_stream(NULL, mem, m, p.data + p.dyld.bind_off, p.dyld.bind_size, false);
    if (p.dyld.weak_bind_size)
      n += apply_bind_stream(NULL, mem, m, p.data + p.dyld.weak_bind_off, p.dyld.weak_bind_size, false);
    if (p.dyld.lazy_bind_size)
      n += apply_bind_stream(NULL, mem, m, p.data + p.dyld.lazy_bind_off, p.dyld.lazy_bind_size, true);
    m->nbind_slots = n;
    LOGI(TAG, "%d import slots bound (%d unique symbols across %d dylibs)", n, hle_count(), p.ndylibs);
  } else {
    LOGW(TAG, "image has no LC_DYLD_INFO: import slots were not resolved");
  }

  /* Old-style (pre-bound) binaries only: fill the lazy/non-lazy symbol pointers
   * from the indirect symbol table so their stubs do not jump to
   * dyld_stub_binder.  Newer images (LC_DYLD_INFO) are already bound above and
   * must not be touched again. */
  g_image_legacy = !p.dyld.present;
  if (!p.dyld.present) {
    int sp = apply_symbol_pointers(mem, m, &p, p.data, p.size);
    if (sp) LOGI(TAG, "%d symbol pointers bound from the indirect table", sp);
  }

  LOGI(TAG, "image mapped %08x-%08x (%u KiB)", m->image_start, m->image_end,
       (m->image_end - m->image_start) >> 10);
  return true;
}

gaddr macho_sym(const MachoImage *m, const char *name) {
  if (!m->raw || !name) return 0;
  /* Re-parse the symbol table lazily: MachoImage keeps the raw file. */
  uint8_t *file = m->raw;
  size_t fsize = m->raw_size;
  size_t slice_size = 0;
  uint32_t subtype = 0;
  const uint8_t *slice = select_slice(file, fsize, &slice_size, &subtype);
  if (!slice) return 0;
  (void)subtype;
  static struct MachoParse p;
  memset(&p, 0, sizeof(p));
  p.data = (uint8_t *)slice;
  p.size = slice_size;
  if (!parse_header(&p) || !p.symtab.present) return 0;
  if ((uint64_t)p.symtab.symoff + (uint64_t)p.symtab.nsyms * 12 > slice_size) return 0;
  if ((uint64_t)p.symtab.stroff + p.symtab.strsize > slice_size) return 0;
  for (uint32_t i = 0; i < p.symtab.nsyms; i++) {
    const uint8_t *se = slice + p.symtab.symoff + i * 12;
    uint32_t strx = rd32(se);
    uint8_t ntype = se[4];
    uint16_t desc = rd16(se + 6);
    uint32_t value = rd32(se + 8);
    if ((ntype & 0x0E) != 0x0E || strx >= p.symtab.strsize) continue;
    const char *sname = (const char *)(slice + p.symtab.stroff + strx);
    if (strncmp(sname, name, p.symtab.strsize - strx) == 0) {
      return value | ((desc & 0x8) ? 1u : 0u);
    }
  }
  return 0;
}

int macho_symbol_count(const MachoImage *m) {
  if (!m->raw) return 0;
  uint8_t *file = m->raw;
  size_t fsize = m->raw_size;
  size_t slice_size = 0;
  uint32_t subtype = 0;
  const uint8_t *slice = select_slice(file, fsize, &slice_size, &subtype);
  if (!slice) return 0;
  (void)subtype;
  struct MachoParse p;
  memset(&p, 0, sizeof(p));
  p.data = (uint8_t *)slice;
  p.size = slice_size;
  if (!parse_header(&p) || !p.symtab.present) return 0;
  return (int)p.symtab.nsyms;
}

bool macho_symbol_at(const MachoImage *m, int index, const char **name, gaddr *value, bool *thumb) {
  if (!m->raw || index < 0) return false;
  uint8_t *file = m->raw;
  size_t fsize = m->raw_size;
  size_t slice_size = 0;
  uint32_t subtype = 0;
  const uint8_t *slice = select_slice(file, fsize, &slice_size, &subtype);
  if (!slice) return false;
  (void)subtype;
  struct MachoParse p;
  memset(&p, 0, sizeof(p));
  p.data = (uint8_t *)slice;
  p.size = slice_size;
  if (!parse_header(&p) || !p.symtab.present) return false;
  if ((uint32_t)index >= p.symtab.nsyms) return false;
  if ((uint64_t)p.symtab.symoff + (uint32_t)index * 12 + 12 > slice_size) return false;
  const uint8_t *se = slice + p.symtab.symoff + (uint32_t)index * 12;
  uint32_t strx = rd32(se);
  uint8_t ntype = se[4];
  uint16_t desc = rd16(se + 6);
  uint32_t v = rd32(se + 8);
  if ((ntype & 0x0E) != 0x0E) return false; /* not N_SECT */
  if (strx >= p.symtab.strsize) return false;
  *name = (const char *)(slice + p.symtab.stroff + strx);
  *thumb = (desc & 0x8) != 0;
  *value = v | (*thumb ? 1u : 0u);
  return true;
}

void macho_for_each_init(const MachoImage *m, void (*fn)(gaddr init, void *user), void *user) {
  for (int i = 0; i < m->ninits; i++) fn(m->inits[i], user);
}

void macho_print(const MachoImage *m) {
  LOGI(TAG, "segments:");
  for (int i = 0; i < m->nsegs; i++)
    LOGI(TAG, "  %-12s %08x+%08x (file %08x+%08x)", m->segs[i].name, m->segs[i].vmaddr,
         m->segs[i].vmsize, m->segs[i].fileoff, m->segs[i].filesize);
  LOGI(TAG, "sections: %d, inits: %d, dylibs: %d", m->nsects, m->ninits, m->ndylibs);
  for (int i = 0; i < m->ndylibs; i++) LOGI(TAG, "  dylib %s", m->dylibs[i]);
}
