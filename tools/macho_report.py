#!/usr/bin/env python3
"""Mach-O (32-bit ARM) analyzer for iOS app binaries.

Parses segments/sections/symbols, decodes dyld bind opcodes to recover the
dynamic import list (with dylib ordinals), and parses ObjC 2.0 metadata.
"""
import struct, sys, json, os
from collections import Counter, defaultdict

LC_SEGMENT = 0x1
LC_SYMTAB = 0x2
LC_DYSYMTAB = 0xB
LC_LOAD_DYLIB = 0xC
LC_LOAD_WEAK_DYLIB = 0x80000018
LC_DYLD_INFO = 0x22
LC_DYLD_INFO_ONLY = 0x80000022


def uleb(data, off):
    result = 0
    shift = 0
    while True:
        b = data[off]
        off += 1
        result |= (b & 0x7F) << shift
        shift += 7
        if not (b & 0x80):
            return result, off


def sleb(data, off):
    result = 0
    shift = 0
    while True:
        b = data[off]
        off += 1
        result |= (b & 0x7F) << shift
        shift += 7
        if not (b & 0x80):
            if b & 0x40:
                result |= -(1 << shift)
            return result, off


class MachO:
    def __init__(self, path):
        self.path = path
        self.raw = open(path, 'rb').read()
        d = self.raw
        magic, cpu, sub, ftype, ncmds, sizeofcmds, flags = struct.unpack_from('<7I', d, 0)
        assert magic == 0xfeedface, hex(magic)
        self.magic, self.cpu, self.sub, self.ftype, self.flags = magic, cpu, sub, ftype, flags
        self.segments = []
        self.sections = []
        self.dylibs = []
        self.symtab = None
        self.dysym = None
        self.dyld_info = None
        self.entry = None
        off = 28
        for _ in range(ncmds):
            cmd, size = struct.unpack_from('<2I', d, off)
            if cmd == LC_SEGMENT:
                name = d[off + 8:off + 24].rstrip(b'\0').decode('latin1')
                vmaddr, vmsize, fileoff, filesize, mp, ip, nsects, fl = struct.unpack_from('<8I', d, off + 24)
                self.segments.append(dict(name=name, vmaddr=vmaddr, vmsize=vmsize, fileoff=fileoff,
                                          filesize=filesize, nsects=nsects, flags=fl))
                so = off + 56
                for _ in range(nsects):
                    sn = d[so:so + 16].rstrip(b'\0').decode('latin1')
                    gn = d[so + 16:so + 32].rstrip(b'\0').decode('latin1')
                    addr, ssize, soff, al, ro, nr, sflags, r1, r2 = struct.unpack_from('<9I', d, so + 32)
                    self.sections.append(dict(seg=gn, name=sn, addr=addr, size=ssize, offset=soff,
                                              flags=sflags, r1=r1, r2=r2))
                    so += 68
            elif cmd == LC_SYMTAB:
                self.symtab = struct.unpack_from('<4I', d, off + 8)
            elif cmd == LC_DYSYMTAB:
                self.dysym = struct.unpack_from('<18I', d, off + 8)
            elif cmd in (LC_DYLD_INFO, LC_DYLD_INFO_ONLY):
                self.dyld_info = dict(zip(
                    ['rebase_off', 'rebase_size', 'bind_off', 'bind_size', 'weak_off', 'weak_size',
                     'lazy_off', 'lazy_size', 'export_off', 'export_size'],
                    struct.unpack_from('<10I', d, off + 8)))
            elif cmd in (LC_LOAD_DYLIB, LC_LOAD_WEAK_DYLIB):
                noff = struct.unpack_from('<I', d, off + 8)[0]
                name = d[off + noff:off + size].split(b'\0')[0].decode('latin1')
                self.dylibs.append(name)
            elif cmd == 0x5:
                vals = struct.unpack_from('<17I', d, off + 16)
                self.entry = vals[15]
            off += size
        # symbols
        symoff, nsyms, stroff, strsize = self.symtab
        self.symbols = []
        self.strtab = d[stroff:stroff + strsize]
        for i in range(nsyms):
            strx, ntype, nsect, ndesc, value = struct.unpack_from('<IBBhI', d, symoff + i * 12)
            end = d.find(b'\0', stroff + strx)
            name = d[stroff + strx:end].decode('latin1', errors='replace') if end != -1 else ''
            self.symbols.append(dict(name=name, type=ntype, sect=nsect, desc=ndesc, value=value))
        self.ext_syms = [s for s in self.symbols if (s['type'] & 0x01) and (s['type'] & 0x0E) == 0]
        self.undef = [s for s in self.symbols if (s['type'] & 0x0E) == 0 and (s['type'] & 0x01)]

    def section_of(self, va):
        for s in self.sections:
            if s['addr'] <= va < s['addr'] + s['size']:
                return s
        return None

    def read32(self, va):
        for s in self.segments:
            if s['vmaddr'] <= va < s['vmaddr'] + s['filesize']:
                return struct.unpack_from('<I', self.raw, s['fileoff'] + va - s['vmaddr'])[0]
        return None

    def cstr(self, va):
        s = self.section_of(va)
        if not s:
            return None
        off = s['offset'] + (va - s['addr'])
        end = self.raw.find(b'\0', off)
        return self.raw[off:end].decode('latin1', errors='replace')

    # ---------- dyld info ----------
    def rebase_points(self):
        """All guest VAs that dyld would rebase (only valid for PIE images)."""
        info = self.dyld_info
        out = []
        if not info or not info['rebase_size']:
            return out, Counter()
        d = self.raw
        off, end = info['rebase_off'], info['rebase_off'] + info['rebase_size']
        segidx = 0
        segoff = 0
        stats = Counter()
        while off < end:
            b = d[off]
            off += 1
            op, imm = b & 0xF0, b & 0x0F
            if op == 0x00:      # DONE
                segidx, segoff = 0, 0
            elif op == 0x10:    # SET_TYPE_IMM
                stats[f'type{imm}'] += 1
            elif op == 0x20:    # SET_SEGMENT_AND_OFFSET_ULEB
                segoff, off = uleb(d, off)
                segidx = imm
            elif op == 0x30:    # ADD_ADDR_ULEB
                v, off = uleb(d, off)
                segoff += v
            elif op == 0x40:    # ADD_ADDR_IMM_SCALED
                segoff += imm * 4
            elif op == 0x50:    # DO_REBASE_IMM_TIMES
                for _ in range(imm):
                    out.append(self.segments[segidx]['vmaddr'] + segoff)
                    segoff += 4
            elif op == 0x60:    # DO_REBASE_ULEB_TIMES
                n, off = uleb(d, off)
                for _ in range(n):
                    out.append(self.segments[segidx]['vmaddr'] + segoff)
                    segoff += 4
            elif op == 0x70:    # DO_REBASE_ADD_ADDR_ULEB
                out.append(self.segments[segidx]['vmaddr'] + segoff)
                v, off = uleb(d, off)
                segoff += v + 4
            elif op == 0x80:    # DO_REBASE_ULEB_TIMES_SKIPPING_ULEB
                n, off = uleb(d, off)
                skip, off = uleb(d, off)
                for _ in range(n):
                    out.append(self.segments[segidx]['vmaddr'] + segoff)
                    segoff += skip + 4
            else:
                raise RuntimeError(f'bad rebase opcode {b:#x} at {off-1:#x}')
        return out, stats

    def _bind_stream(self, off, size, lazy=False):
        d = self.raw
        end = off + size
        binds = []
        lib_ordinal = 0
        symname = None
        segidx = 1
        segaddr = 0
        addend = 0
        btype = 0
        flags = 0
        while off < end:
            b = d[off]
            off += 1
            op, imm = b & 0xF0, b & 0x0F
            if op == 0x00:          # DONE
                if lazy:
                    continue        # lazy stream: one DONE per binding entry
                break
            elif op == 0x10:        # SET_DYLIB_ORDINAL_IMM
                lib_ordinal = imm
            elif op == 0x20:        # SET_DYLIB_ORDINAL_ULEB
                lib_ordinal, off = uleb(d, off)
            elif op == 0x30:        # SET_DYLIB_SPECIAL_IMM
                lib_ordinal = 0 if imm == 0 else (imm | 0xF0) - 256
            elif op == 0x40:        # SET_SYMBOL_TRAILING_FLAGS_IMM
                e = d.find(b'\0', off)
                symname = d[off:e].decode('latin1')
                flags = imm
                off = e + 1
            elif op == 0x50:        # SET_TYPE_IMM
                btype = imm
            elif op == 0x60:        # SET_ADDEND_SLEB
                addend, off = sleb(d, off)
            elif op == 0x70:        # SET_SEGMENT_AND_OFFSET_ULEB
                segidx = imm
                segaddr, off = uleb(d, off)
            elif op == 0x80:        # ADD_ADDR_ULEB
                v, off = uleb(d, off)
                segaddr += v
            elif op == 0x90:        # DO_BIND
                binds.append((self.segments[segidx]['vmaddr'] + segaddr, symname, lib_ordinal, addend, flags))
                segaddr += 4
            elif op == 0xA0:        # DO_BIND_ADD_ADDR_ULEB
                binds.append((self.segments[segidx]['vmaddr'] + segaddr, symname, lib_ordinal, addend, flags))
                v, off = uleb(d, off)
                segaddr += v + 4
            elif op == 0xB0:        # DO_BIND_ADD_ADDR_IMM_SCALED
                binds.append((self.segments[segidx]['vmaddr'] + segaddr, symname, lib_ordinal, addend, flags))
                segaddr += imm * 4 + 4
            elif op == 0xC0:        # DO_BIND_ULEB_TIMES_SKIPPING_ULEB
                n, off = uleb(d, off)
                skip, off = uleb(d, off)
                for _ in range(n):
                    binds.append((self.segments[segidx]['vmaddr'] + segaddr, symname, lib_ordinal, addend, flags))
                    segaddr += skip + 4
            else:
                raise RuntimeError(f'bad bind opcode {b:#x} at {off-1:#x} (lazy={lazy})')
        return binds

    def binds(self):
        info = self.dyld_info
        out = []
        if info['bind_size']:
            out += self._bind_stream(info['bind_off'], info['bind_size'])
        if info['lazy_size']:
            out += self._bind_stream(info['lazy_off'], info['lazy_size'], lazy=True)
        return out


def main():
    path = sys.argv[1]
    m = MachO(path)
    print(f"== {os.path.basename(path)} size={len(m.raw)} cpu={m.cpu} sub={m.sub} ftype={m.ftype} flags={m.flags:#x}")
    print(f"entry={m.entry:#x}" if m.entry else "entry unknown")
    for s in m.segments:
        print(f"SEG {s['name']:<12} vm={s['vmaddr']:#010x} vsz={s['vmsize']:#09x} file={s['fileoff']:#08x}+{s['filesize']:#x}")
    for s in m.sections:
        print(f"  {s['seg']:<8}.{s['name']:<20} addr={s['addr']:#010x} size={s['size']:#08x} off={s['offset']:#08x} flags={s['flags']:#x} r1={s['r1']}")
    print("\ndylibs:")
    for i, lib in enumerate(m.dylibs, 1):
        print(f"  {i}: {lib}")
    rp, rst = m.rebase_points()
    print(f"\nrebase points (dyld): {len(rp)} {dict(rst)}")
    binds = m.binds()
    print(f"bind records: {len(binds)}")
    bylib = defaultdict(list)
    names = set()
    for slot, sym, lib, addend, fl in binds:
        libname = m.dylibs[lib - 1] if 1 <= lib <= len(m.dylibs) else f'ordinal{lib}'
        bylib[libname].append((slot, sym, addend, fl))
        names.add(sym)
    print(f"unique imported symbols: {len(names)}")
    for lib, recs in sorted(bylib.items(), key=lambda kv: -len(kv[1])):
        print(f"  {lib}: {len(recs)} slots, {len(set(r[1] for r in recs))} unique")
    # dump imports
    outdir = os.path.dirname(os.path.abspath(path))
    with open(os.path.join(outdir, 'imports.txt'), 'w') as f:
        for lib, recs in sorted(bylib.items()):
            f.write(f'# {lib}\n')
            for slot, sym, addend, fl in sorted(recs):
                f.write(f'{slot:#010x} {sym}\n')
    with open(os.path.join(outdir, 'binds.json'), 'w') as f:
        json.dump([dict(slot=s, sym=n, lib=(m.dylibs[l-1] if 1 <= l <= len(m.dylibs) else str(l)), addend=a, flags=fl)
                   for s, n, l, a, fl in binds], f, indent=0)
    # symbol stats
    types = Counter()
    thumb = 0
    for s in m.symbols:
        if s['type'] & 0xE0:
            types['stab'] += 1
            continue
        types[(s['type'] & 0x0E, s['type'] & 0x01)] += 1
        if s['desc'] & 0x8:
            thumb += 1
    print(f"\nsymbols: {len(m.symbols)} thumb-marked={thumb} types={dict(types)}")
    text = next(s for s in m.sections if s['name'] == '__text')
    defined_text = [s for s in m.symbols if (s['type'] & 0x0E) == 0xE and text['addr'] <= s['value'] < text['addr'] + text['size']]
    print(f"defined __text symbols: {len(defined_text)}; thumb: {sum(1 for s in defined_text if s['desc'] & 8)}")


if __name__ == '__main__':
    main()
