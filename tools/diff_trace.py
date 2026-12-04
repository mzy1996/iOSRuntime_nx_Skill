#!/usr/bin/env python3
"""Differential checker: replay an iOSRuntime step trace on Unicorn.

The runtime records, for a code window, every executed instruction with its
register state before/after (ZI_STEP_TRACE=lo:hi:file), a memory snapshot
(file.mem) and every HLE import call (`H <name> <ret> <a0..a3>` lines).

This tool maps the snapshot into Unicorn (a reference ARM implementation),
replays the instructions one by one, reproduces the memory effects of the
imports it knows (memset/memcpy/strcpy/fread/malloc/...), and reports the first
instruction whose result differs from the runtime. That pinpoints an interpreter
bug instead of guessing.

Usage: python tools/diff_trace.py work/step.log --root <app dir> [--limit N]
"""
import os
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM
from unicorn.arm_const import (
    UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,
    UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
    UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11,
    UC_ARM_REG_R12, UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC,
    UC_ARM_REG_CPSR,
)

REG_IDS = [UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,
           UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
           UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11,
           UC_ARM_REG_R12, UC_ARM_REG_SP, UC_ARM_REG_LR]

PAGE = 0x1000


def map_region(uc, start, data):
    base = start & ~(PAGE - 1)
    end = (start + len(data) + PAGE - 1) & ~(PAGE - 1)
    try:
        uc.mem_map(base, end - base)
    except Exception as exc:
        print(f"  map {base:#x}+{end-base:#x} failed: {exc}")
    uc.mem_write(start, data)


def load_snapshot(uc, path):
    blob = open(path, "rb").read()
    off = 0
    regions = []
    while off + 8 <= len(blob):
        start, length = struct.unpack_from("<2I", blob, off)
        off += 8
        data = blob[off:off + length]
        off += length
        regions.append((start, length))
        map_region(uc, start, data)
    return regions


def cstr(uc, addr, limit=512):
    out = bytearray()
    for i in range(limit):
        try:
            b = uc.mem_read(addr + i, 1)[0]
        except Exception:
            break
        if b == 0:
            break
        out.append(b)
    return out.decode("latin1")


class Files:
    """Guest FILE* -> real file, mirroring fopen/fread/fseek/ftell."""

    def __init__(self, root):
        self.root = root
        self.table = {}

    def resolve(self, guest_path):
        cand = guest_path.lstrip("/")
        for base in (self.root, os.path.dirname(self.root), "."):
            p = os.path.join(base, cand)
            if os.path.isfile(p):
                return p
        return None

    def fopen(self, uc, path_ptr, ret, mode_ptr):
        path = cstr(uc, path_ptr)
        host = self.resolve(path)
        if host is None:
            self.table[ret] = None
            return
        try:
            f = open(host, "rb")
        except Exception:
            self.table[ret] = None
            return
        self.table[ret] = f

    def fread(self, uc, fptr, dst, size, count):
        f = self.table.get(fptr)
        if f is None or size == 0 or count == 0:
            return
        data = f.read(size * count)
        if data:
            try:
                uc.mem_write(dst, data)
            except Exception as exc:
                print(f"  fread write failed at {dst:#x}: {exc}")

    def fseek(self, fptr, off, whence):
        f = self.table.get(fptr)
        if f is None:
            return
        if whence == 1:
            f.seek(off, 1)
        elif whence == 2:
            f.seek(off, 2)
        else:
            f.seek(off, 0)


def apply_hle(uc, files, parts):
    """Reproduce the memory side effects of one import call."""
    name = parts[1]
    ret = int(parts[2], 16)
    a = [int(x, 16) for x in parts[3:7]]
    if name in ("memset", "_memset"):
        if a[0] and a[2]:
            try:
                uc.mem_write(a[0], bytes([a[1] & 0xFF]) * a[2])
            except Exception:
                pass
    elif name in ("memcpy", "_memcpy", "memmove", "_memmove"):
        if a[0] and a[1] and a[2]:
            try:
                data = uc.mem_read(a[1], a[2])
                uc.mem_write(a[0], data)
            except Exception:
                pass
    elif name in ("strcpy", "_strcpy", "strncpy", "_strncpy", "strcat", "_strcat"):
        try:
            data = uc.mem_read(a[1], 256)
            end = data.find(b"\x00")
            if end < 0:
                end = 255
            uc.mem_write(a[0], data[:end + 1])
        except Exception:
            pass
    elif name in ("__Znwm", "__Znam", "malloc", "_malloc"):
        # The runtime's allocator returned `ret`; make sure the block exists and
        # starts zeroed (the guest normally memsets it anyway).
        size = a[0] if name != "malloc" else a[0]
        if ret and 0 < size < (1 << 22):
            try:
                uc.mem_write(ret, b"\x00" * size)
            except Exception:
                pass
    elif name in ("fopen", "_fopen"):
        files.fopen(uc, a[0], ret, a[1])
    elif name in ("fread", "_fread"):
        files.fread(uc, a[3], a[0], a[1], a[2])
    elif name in ("fseek", "_fseek", "fseeko", "_fseeko"):
        off = a[1]
        if off & 0x80000000:
            off -= 1 << 32
        files.fseek(a[0], off, a[2])


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "work/step.log"
    root = "work/app/Payload/ZombieInfectioniPadUS.app"
    limit = None
    if "--root" in sys.argv:
        root = sys.argv[sys.argv.index("--root") + 1]
    if "--limit" in sys.argv:
        limit = int(sys.argv[sys.argv.index("--limit") + 1])

    uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    regions = load_snapshot(uc, path + ".mem")
    print("mapped:", [f"{s:#x}+{l:#x}" for s, l in regions])
    for base, size in ((0x1F000000, 0x00E00000), (0x1FF00000, 0x00100000),
                       (0x60000000, 0x00080000), (0x70000000, 0x00100000)):
        try:
            uc.mem_map(base, size)
        except Exception:
            pass

    files = Files(root)
    total = 0
    bad = 0
    hle = 0
    applied = [0]
    for line in open(path, "r", encoding="utf-8", errors="replace"):
        if line.startswith("W "):
            f = line.split()
            addr = int(f[1], 16); val = int(f[2], 16); size = int(f[3])
            try:
                uc.mem_write(addr, (val & ((1 << (size * 8)) - 1)).to_bytes(size, "little"))
                applied[0] += 1
            except Exception as exc:
                print("  W apply failed:", line[:40], exc)
            continue
        if line.startswith("H "):
            apply_hle(uc, files, line.split())
            hle += 1
            continue
        parts = line.split()
        if len(parts) < 34:
            continue
        vals = [int(x, 16) for x in parts]
        pc, insn = vals[0], vals[1]
        pre = vals[2:17]
        post = vals[17:32]
        pre_cpsr = vals[32]
        post_cpsr = vals[33]
        total += 1
        if limit and total > limit:
            break
        for i, reg in enumerate(REG_IDS):
            uc.reg_write(reg, pre[i])
        uc.reg_write(UC_ARM_REG_PC, pc)
        uc.reg_write(UC_ARM_REG_CPSR, (pre_cpsr & 0xF0000020) | 0x13)
        if pc == 0x0030fcc4 and total < 8:
            try:
                print("  dbg mem@1feef78c =", uc.mem_read(0x1feef78c, 8).hex(), "W applied:", applied[0])
            except Exception as exc:
                print("  dbg mem read failed:", exc)
        try:
            uc.emu_start(pc, 0, count=1)
        except Exception as exc:
            print(f"[{total}] EXC at {pc:#010x} insn={insn:#010x}: {exc}")
            bad += 1
            if bad > 5:
                break
            continue
        got = [uc.reg_read(reg) for reg in REG_IDS]
        got_cpsr = uc.reg_read(UC_ARM_REG_CPSR)
        diffs = [(i, pre[i], post[i], got[i]) for i in range(15) if got[i] != post[i]]
        flags_bad = ((got_cpsr ^ post_cpsr) & 0xF0000000) != 0
        if diffs or flags_bad:
            bad += 1
            print(f"--- mismatch #{bad} at pc={pc:#010x} insn={insn:#010x} (line {total})")
            print("    pre : " + " ".join(f"{x:#x}" for x in pre[:13]) + f" sp={pre[13]:#x}")
            for i, _p, exp, act in diffs:
                name = ["r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10",
                        "r11", "r12", "sp", "lr"][i]
                print(f"    {name:3}: ours={exp:#010x} unicorn={act:#010x}")
            if flags_bad:
                print(f"    cpsr: ours={post_cpsr:#010x} unicorn={got_cpsr:#010x}")
            if bad >= 10:
                break
    print(f"checked {total} instructions, {hle} HLE calls, {bad} mismatches")


if __name__ == "__main__":
    main()
