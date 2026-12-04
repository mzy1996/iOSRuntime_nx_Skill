#!/usr/bin/env python3
"""Per-instruction differential fuzzer: our interpreter vs Unicorn.

Collects every distinct 32-bit word in the guest's __text, builds N random
register/memory states per word, executes them in our interpreter (through
`zombie.exe`'s ZI_INSN_FUZZ mode) and replays the same cases on Unicorn. Any
difference in the register file or flags is reported with the offending
encoding, which isolates a decoder/semantics bug from the noise of a whole-run
trace.

Usage: python tools/insn_fuzz.py <exe> <macho> [--states 16] [--limit 0]
"""
import os
import random
import struct
import subprocess
import sys
import tempfile

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM
from unicorn.arm_const import (
    UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4,
    UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7, UC_ARM_REG_R8, UC_ARM_REG_R9,
    UC_ARM_REG_R10, UC_ARM_REG_R11, UC_ARM_REG_R12, UC_ARM_REG_SP,
    UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR,
)

REG_IDS = [UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,
           UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
           UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11,
           UC_ARM_REG_R12, UC_ARM_REG_SP, UC_ARM_REG_LR]

TEXT_BASE = 0x2944
TEXT_END = 0x43022C
SANDBOX = 0x1000


def collect_words(trace_path):
    """Distinct instruction words that actually executed (from a step trace)."""
    words = set()
    for line in open(trace_path, encoding="utf-8", errors="replace"):
        if not line or line[0] in "HW":
            continue
        f = line.split()
        if len(f) >= 2:
            words.add(int(f[1], 16))
    return sorted(words)


def make_cases(words, states, seed=1234):
    rnd = random.Random(seed)
    cases = []
    for w in words:
        for _ in range(states):
            regs = [rnd.getrandbits(32) & 0x1FFFFFFF for _ in range(13)]
            regs += [0x80000, 0x80004]          # sp, lr
            regs.sort()                          # keep counters/indices small-ish
            cpsr = 0x600000D0                    # ARM state, flags set
            cases.append((w, regs, cpsr))
    return cases


def run_ours(exe, cases):
    with tempfile.TemporaryDirectory() as tmp:
        inp = os.path.join(tmp, "in.txt")
        outp = os.path.join(tmp, "out.txt")
        with open(inp, "w") as f:
            for w, regs, cpsr in cases:
                f.write("%08x " % w + " ".join("%08x" % r for r in regs) + " %08x\n" % cpsr)
        env = dict(os.environ)
        env["ZI_FUZZ_IN"] = inp
        env["ZI_FUZZ_OUT"] = outp
        subprocess.run([exe], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        out = []
        for line in open(outp):
            parts = line.split()
            if len(parts) < 2 or parts[1] == "FAULT":
                out.append(None)
            else:
                out.append([int(x, 16) for x in parts[1:]])
        return out


def run_unicorn(cases):
    uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    uc.mem_map(0x0, 0x10000)      # code + scratch
    results = []
    for w, regs, cpsr in cases:
        for i, reg in enumerate(REG_IDS):
            uc.reg_write(reg, regs[i])
        uc.reg_write(UC_ARM_REG_CPSR, 0x13)
        uc.mem_write(SANDBOX, struct.pack("<I", w))
        uc.reg_write(UC_ARM_REG_PC, SANDBOX)
        try:
            uc.emu_start(SANDBOX, 0, count=1)
            got = [uc.reg_read(r) for r in REG_IDS]
            got += [uc.reg_read(UC_ARM_REG_PC), uc.reg_read(UC_ARM_REG_CPSR)]
            results.append(got)
        except Exception:
            results.append(None)
    return results


def main():
    exe = sys.argv[1]
    trace = sys.argv[2]
    states = 8
    limit = 0
    if "--states" in sys.argv:
        states = int(sys.argv[sys.argv.index("--states") + 1])
    if "--limit" in sys.argv:
        limit = int(sys.argv[sys.argv.index("--limit") + 1])
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    words = collect_words(trace)
    if limit:
        words = words[:limit]
    print(f"distinct words: {len(words)}, states each: {states} -> {len(words)*states} cases")
    cases = make_cases(words, states)
    ours = run_ours(exe, cases)
    ref = run_unicorn(cases)
    bad = 0
    for idx, (case, a, b) in enumerate(zip(cases, ours, ref)):
        w = case[0]
        if a is None and b is None:
            continue
        if (a is None) != (b is None):
            print(f"[{idx}] {w:08x}: ours={'FAULT' if a is None else 'ok'} unicorn={'FAULT' if b is None else 'ok'}")
            bad += 1
            continue
        if a[:15] != b[:15] or ((a[15] ^ b[15]) & 0xF0000000):
            print(f"[{idx}] {w:08x}: regs differ")
            for i in range(15):
                if a[i] != b[i]:
                    print(f"      r{i}: ours={a[i]:08x} unicorn={b[i]:08x}")
            if (a[15] ^ b[15]) & 0xF0000000:
                print(f"      cpsr: ours={a[15]:08x} unicorn={b[15]:08x}")
            bad += 1
        if bad >= 25:
            break
    print(f"cases {len(cases)}, mismatches {bad}")


if __name__ == "__main__":
    main()
