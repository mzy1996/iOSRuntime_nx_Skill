#!/usr/bin/env python3
"""Differential checker: replay an iOSRuntime step trace on Unicorn.

The runtime can record every executed instruction of a code window together
with the register state before and after it (ZI_STEP_TRACE=lo:hi:file), plus a
snapshot of the touched memory regions (file.mem). This tool replays each
instruction on Unicorn - a reference ARM implementation - and reports the first
instruction whose result differs from the runtime's. That pinpoints an
interpreter bug precisely instead of guessing.

Usage: python tools/diff_trace.py work/step.log
"""
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_MEM_UNMAPPED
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
    try:
        uc.mem_write(start, data)
    except Exception as exc:
        print(f"  write {start:#x}+{len(data):#x} failed: {exc}")


def load_snapshot(uc, path):
    with open(path, "rb") as f:
        blob = f.read()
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


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "work/step.log"
    uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    regions = load_snapshot(uc, path + ".mem")
    print("mapped:", [f"{s:#x}+{l:#x}" for s, l in regions])
    # Extra scratch so that stray accesses do not abort the replay. These must
    # not overlap the snapshot regions (Unicorn rejects overlapping maps).
    for base, size in ((0x1F000000, 0x00E00000), (0x1FF00000, 0x00100000),
                       (0x60000000, 0x00080000)):
        try:
            uc.mem_map(base, size)
        except Exception:
            pass

    total = 0
    bad = 0
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            parts = line.split()
            if len(parts) < 32:
                continue
            vals = [int(x, 16) for x in parts]
            pc, insn = vals[0], vals[1]
            pre = vals[2:17]        # r0..r12, sp, lr
            post = vals[17:32]      # r0..r12, sp, lr
            pre_cpsr = vals[32] if len(vals) > 32 else 0x600000D0
            post_cpsr = vals[33] if len(vals) > 33 else pre_cpsr
            total += 1
            for i, reg in enumerate(REG_IDS):
                uc.reg_write(reg, pre[i])
            uc.reg_write(UC_ARM_REG_PC, pc)
            # Unicorn refuses memory writes in User mode; run the reference
            # step in SVC mode, keeping the condition flags and the T bit.
            uc.reg_write(UC_ARM_REG_CPSR, (pre_cpsr & 0xF0000020) | 0x13)
            if total <= 3:
                print(f"  dbg line {total}: pc={pc:#x} sp={pre[13]:#x} lr={pre[14]:#x} cpsr={pre_cpsr:#x}")
                try:
                    print("  dbg mem@sp-16:", uc.mem_read(pre[13]-16, 16).hex())
                except Exception as e:
                    print("  dbg mem read failed:", e)
            try:
                uc.emu_start(pc, 0, count=1)
            except Exception as exc:  # unmapped access etc.
                print(f"[{total}] EXC at {pc:#010x} insn={insn:#010x}: {exc}")
                bad += 1
                if bad > 5:
                    break
                continue
            got = [uc.reg_read(reg) for reg in REG_IDS]
            got_cpsr = uc.reg_read(UC_ARM_REG_CPSR)
            diffs = [(i, pre[i], post[i], got[i]) for i in range(15) if got[i] != post[i]]
            flags_bad = ((got_cpsr ^ post_cpsr) & 0xF0000000) != 0
            if diffs or flags_bad or (uc.reg_read(UC_ARM_REG_PC) != post[15] if False else False):
                bad += 1
                print(f"--- mismatch #{bad} at pc={pc:#010x} insn={insn:#010x} (trace line {total})")
                print("    pre : " + " ".join(f"{x:#x}" for x in pre[:13]) + f" sp={pre[13]:#x}")
                for i, p, exp, act in diffs:
                    name = ["r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10",
                            "r11", "r12", "sp", "lr"][i]
                    print(f"    {name:3}: ours={exp:#010x} unicorn={act:#010x}")
                if flags_bad:
                    print(f"    cpsr: ours={post_cpsr:#010x} unicorn={got_cpsr:#010x}")
                if bad >= 8:
                    break
    print(f"checked {total} instructions, {bad} mismatches")


if __name__ == "__main__":
    main()
