#!/usr/bin/env python3
"""trace_boot.py -- boot tracer / HLE prototype for the ZombieInfection iPad (ARMv7) binary.

Loads the real iOS Mach-O executable into Unicorn, resolves every dyld bind slot
to a synthetic thunk in a private page, and intercepts execution there with a
Python HLE layer (libc / libobjc / a generic "return 0" layer for the frameworks).
The guest still executes its own CRT startup, C++ static constructors and
Objective-C methods, so the trace shows what the native runtime has to provide.

This is a diagnostic prototype, not shipping code.

Usage:
    python tools/trace_boot.py --binary <mach-o> [--max-insns N] [--trace-depth N]
                               [--json out.json] [--no-objc] [--timeout SEC]
                               [--mod-init|--no-mod-init] [--log PATH]
"""
from __future__ import annotations

import argparse
import bisect
import json
import os
import struct
import sys
import time
import traceback
from collections import Counter, defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
if HERE not in sys.path:
    sys.path.insert(0, HERE)

from macho_report import MachO  # noqa: E402

from unicorn import (  # noqa: E402
    Uc, UcError,
    UC_ARCH_ARM, UC_MODE_ARM,
    UC_HOOK_CODE, UC_HOOK_BLOCK,
    UC_HOOK_MEM_READ_UNMAPPED, UC_HOOK_MEM_WRITE_UNMAPPED, UC_HOOK_MEM_FETCH_UNMAPPED,
)
from unicorn.arm_const import (  # noqa: E402
    UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,
    UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
    UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11, UC_ARM_REG_R12,
    UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR,
)

try:
    import capstone
    _CS_ARM = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_ARM)
    _CS_THUMB = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB)
except Exception:  # pragma: no cover - capstone is optional
    capstone = None
    _CS_ARM = _CS_THUMB = None

# ---------------------------------------------------------------------------
# memory layout
# ---------------------------------------------------------------------------
IMAGE_BASE = 0x00000000
IMAGE_SIZE = 0x00600000

HEAP_BASE = 0x01000000
HEAP_SIZE = 0x08000000          # 128 MiB
HEAP_FIRST = HEAP_BASE + 0x1000

STACK_BASE = 0x1F000000
STACK_SIZE = 0x01000000
STACK_TOP = 0x1FF00000
ARGV_BASE = 0x1F000000
ARGV_STR = 0x1F001000

THUNK_BASE = 0x60000000
THUNK_SIZE = 0x00080000
THUNK_END = THUNK_BASE + THUNK_SIZE

SENTINEL = 0x60100000
SENTINEL_END = SENTINEL + 0x1000
NEVER = 0xFFFFFFF0

TEXT_LO = 0x1000
TEXT_HI = 0x593000

ARM_NOP = 0xE1A00000

GENERIC_LIBS = (
    'UIKit', 'Foundation', 'CoreGraphics', 'CoreFoundation', 'QuartzCore',
    'OpenGLES', 'OpenAL', 'AudioToolbox', 'MediaPlayer', 'SystemConfiguration',
    'libstdc++', 'libgcc_s',
)

OBJC_SEND = ('_objc_msgSend', '_objc_msgSendSuper2', '_objc_msgSend_stret')

REDIRECT = object()

EXIT_REASON_SENTINEL = 'returned to sentinel'
EXIT_REASON_EXIT = 'explicit exit (_exit)'
EXIT_REASON_FAULT = 'unmapped access'
EXIT_REASON_MAX = 'max instructions'
EXIT_REASON_TIMEOUT = 'timeout'
EXIT_REASON_INTERNAL = 'internal error'
EXIT_REASON_UNKNOWN_THUNK = 'thunk not found'


def align_up(v, a=16):
    return (v + a - 1) & ~(a - 1)


def hexs(v):
    if v is None:
        return 'None'
    return f'0x{v & 0xFFFFFFFF:08x}'


class BootTracer:
    def __init__(self, binary, args):
        self.args = args
        self.path = binary
        self.m = MachO(binary)
        self.uc = None

        # ---- bookkeeping -------------------------------------------------
        self.call_index = 0
        self.call_counts = Counter()
        self.call_lib = {}
        self.call_category = {}
        self.call_notes = Counter()
        self.trace = []                 # first N DISTINCT import calls
        self.trace_keys = set()
        self.calls = []                 # first few thousand ordered calls
        self.seen_syms = set()
        self.missing_selectors = []
        self._missing_set = set()
        self.host_sends = Counter()
        self.instantiated = Counter()
        self.host_class_sends = Counter()
        self.unknown_isas = {}
        self.file_probes = []
        self._file_probe_set = set()
        self.notes = set()

        self.stop_reason = None
        self.exit_code = None
        self.fault = None
        self.top_return = False
        self.internal_error = None
        self.insn_count = 0
        self.next_limit_check = 250000
        self.block_len = {}
        self.ret_stack = []
        self.objc_depth_max = 0
        self.redirects = 0
        self.objc_returns = 0
        self.redirect_info = None
        self.exit_calls = 0
        self.stop_pc = 0
        self.stop_lr = 0

        self.ctor_records = []
        self.ctor_total = 0
        self.ctor_invoked = 0
        self.ctor_returned = 0
        self.ctor_faults = []
        self.ctor_budget_exhausted = False

        self.deadline = None
        self.t0 = time.monotonic()

        # ---- mach-o facts ------------------------------------------------
        self.raw = self.m.raw
        self.entry = self.m.entry
        self.handlers = {}
        self._install_handlers()
        self._build_symbols()
        self._build_binds()

        # ---- objc metadata (parsed after binds, from guest memory) --------
        self.classes = {}
        self.guest_class_order = []
        self.sel_cache = {}

        self.heap_next = HEAP_FIRST
        self.heap_sizes = {}
        self.errno_ptr = 0
        self.rand_state = 0x12345678
        self.strtok_state = 0

        self.logfh = None
        self._open_log()
        self.log_lines = 0
        self.max_log_lines = 200000

    # ------------------------------------------------------------------
    # logging
    # ------------------------------------------------------------------
    def _open_log(self):
        path = self.args.log
        if not path:
            return
        if not os.path.isabs(path):
            path = os.path.join(ROOT, path) if not os.path.exists(os.path.dirname(path) or '.') else os.path.abspath(path)
        try:
            os.makedirs(os.path.dirname(path), exist_ok=True)
            self.logfh = open(path, 'w', encoding='utf-8', errors='replace')
            self.log_path = path
        except OSError as e:
            print(f'[warn] cannot open log {path}: {e}')
            self.logfh = None

    def log(self, msg=''):
        print(msg)
        if self.logfh is not None and self.log_lines < self.max_log_lines:
            self.logfh.write(msg + '\n')
            self.log_lines += 1

    def flush(self):
        if self.logfh is not None:
            try:
                self.logfh.flush()
            except OSError:
                pass

    # ------------------------------------------------------------------
    # symbols
    # ------------------------------------------------------------------
    def _build_symbols(self):
        syms = []
        for s in self.m.symbols:
            t = s['type']
            if (t & 0xE0) or (t & 0x0E) != 0x0E:
                continue
            name = s['name']
            if not name:
                continue
            val = s['value']
            if not val:
                continue
            if s['desc'] & 0x8:
                val &= ~1
            syms.append((val, name))
        syms.sort()
        # de-dup addresses, prefer first (usually the global name)
        self.sym_addrs = []
        self.sym_names = []
        for val, name in syms:
            if self.sym_addrs and self.sym_addrs[-1] == val:
                continue
            self.sym_addrs.append(val)
            self.sym_names.append(name)

    def sym_for(self, addr):
        """Nearest preceding defined symbol -> 'name+0xoff'."""
        addr &= 0xFFFFFFFF
        if THUNK_BASE <= addr < THUNK_END:
            sym = self.thunk2sym.get(addr)
            return f'[thunk] {sym}' if sym else f'[thunk] {hexs(addr)}'
        if SENTINEL <= addr < SENTINEL_END:
            return '[sentinel]'
        if HEAP_BASE <= addr < HEAP_BASE + HEAP_SIZE:
            return '[heap]'
        if STACK_BASE <= addr < STACK_BASE + STACK_SIZE:
            return '[stack]'
        if not self.sym_addrs:
            return '<no symbols>'
        i = bisect.bisect_right(self.sym_addrs, addr) - 1
        if i < 0:
            return f'<no symbol before {hexs(addr)}>'
        return f'{self.sym_names[i]}+0x{addr - self.sym_addrs[i]:x}'

    # ------------------------------------------------------------------
    # imports / thunks
    # ------------------------------------------------------------------
    def _build_binds(self):
        binds = self.m.binds()
        self.bind_count = len(binds)
        self.sym2thunk = {}
        self.thunk2sym = {}
        self.thunk_info = {}
        self.host_thunks = {}
        self.lib_of = {}
        self.category = {}

        for slot, sym, lib, addend, flags in binds:
            if sym not in self.sym2thunk:
                idx = len(self.sym2thunk)
                thunk = THUNK_BASE + idx * 4
                self.sym2thunk[sym] = thunk
                self.thunk2sym[thunk] = sym
                libname = self.m.dylibs[lib - 1] if 1 <= lib <= len(self.m.dylibs) else f'ordinal{lib}'
                self.lib_of[sym] = libname
                if sym.startswith('_OBJC_CLASS_$_'):
                    self.host_thunks[thunk] = sym[len('_OBJC_CLASS_$_'):]
                elif sym.startswith('_OBJC_METACLASS_$_'):
                    self.host_thunks[thunk] = sym[len('_OBJC_METACLASS_$_'):]

        # categories
        for sym in self.sym2thunk:
            if sym in self.handlers:
                self.category[sym] = 'hle'
            else:
                lib = self.lib_of.get(sym, '')
                if any(g in lib for g in GENERIC_LIBS):
                    self.category[sym] = 'generic'
                else:
                    self.category[sym] = 'default'
        self.bind_records = binds

    # ------------------------------------------------------------------
    # guest memory helpers
    # ------------------------------------------------------------------
    def read_bytes(self, addr, size):
        try:
            return bytes(self.uc.mem_read(addr, size))
        except UcError:
            return None

    def read32(self, addr):
        b = self.read_bytes(addr, 4)
        if b is None or len(b) < 4:
            return None
        return struct.unpack('<I', b)[0]

    def read_words(self, addr, n):
        b = self.read_bytes(addr, n * 4)
        if b is None or len(b) < n * 4:
            return None
        return struct.unpack('<%dI' % n, b)

    def write32(self, addr, val):
        self.uc.mem_write(addr, struct.pack('<I', val & 0xFFFFFFFF))

    def write_bytes(self, addr, data):
        self.uc.mem_write(addr, data)

    def read_cstr(self, addr, maxlen=512):
        if not addr:
            return None
        cached = self.sel_cache.get(addr)
        if cached is not None:
            return cached
        out = bytearray()
        p = addr
        while len(out) < maxlen:
            b = self.read_bytes(p, 32)
            if not b:
                return None
            i = b.find(0)
            if i >= 0:
                out += b[:i]
                break
            out += b
            p += 32
        try:
            s = bytes(out).decode('latin1')
        except Exception:
            return None
        if len(self.sel_cache) < 20000:
            self.sel_cache[addr] = s
        return s

    def reg(self, r):
        return self.uc.reg_read(r)

    def wreg(self, r, v):
        self.uc.reg_write(r, v & 0xFFFFFFFF if r != UC_ARM_REG_CPSR else v)

    # ------------------------------------------------------------------
    # heap
    # ------------------------------------------------------------------
    def guest_alloc(self, size, zero=False):
        size = int(size) & 0xFFFFFFFF
        if size <= 0:
            size = 1
        if size > 0x4000000:            # 64 MiB single allocation cap
            self.log(f'[hle] refusing huge malloc({size:#x})')
            return 0
        ptr = align_up(self.heap_next)
        if ptr + size > HEAP_BASE + HEAP_SIZE:
            self.log('[hle] heap exhausted')
            return 0
        self.heap_next = ptr + size
        self.heap_sizes[ptr] = size
        if zero:
            try:
                self.uc.mem_write(ptr, b'\x00' * size)
            except UcError:
                return 0
        return ptr

    # ------------------------------------------------------------------
    # setup
    # ------------------------------------------------------------------
    def setup(self):
        a = self.args
        self.uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
        self.uc.mem_map(IMAGE_BASE, IMAGE_SIZE)
        self.uc.mem_map(HEAP_BASE, HEAP_SIZE)
        self.uc.mem_map(STACK_BASE, STACK_SIZE)
        self.uc.mem_map(THUNK_BASE, THUNK_SIZE)
        self.uc.mem_map(SENTINEL, 0x1000)

        # map file contents of each segment that fits
        for seg in self.m.segments:
            if seg['filesize'] == 0 or seg['vmaddr'] < IMAGE_BASE:
                continue
            if seg['vmaddr'] >= IMAGE_BASE + IMAGE_SIZE:
                continue
            n = min(seg['filesize'], IMAGE_BASE + IMAGE_SIZE - seg['vmaddr'])
            if n <= 0:
                continue
            self.uc.mem_write(seg['vmaddr'], self.raw[seg['fileoff']:seg['fileoff'] + n])

        # thunks + sentinel: ARM NOPs are also valid Thumb code (movs/lsl/b)
        nop_page = struct.pack('<I', ARM_NOP) * (THUNK_SIZE // 4)
        self.uc.mem_write(THUNK_BASE, nop_page)
        self.uc.mem_write(SENTINEL, struct.pack('<I', ARM_NOP) * 16)

        # apply binds
        for slot, sym, lib, addend, flags in self.bind_records:
            thunk = self.sym2thunk[sym]
            try:
                self.write32(slot, thunk)
            except UcError:
                self.log(f'[warn] bind slot {slot:#x} ({sym}) not writable')

        self.write32(ARGV_BASE, ARGV_STR)
        self.write32(ARGV_BASE + 4, 0)
        path = b'/var/mobile/Applications/ZombieInfectioniPadUS.app/ZombieInfectioniPadUS\x00'
        self.write_bytes(ARGV_STR, path)
        # stack: argc/argv/envp as the CRT start() routine expects
        self.write32(STACK_TOP, 1)
        self.write32(STACK_TOP + 4, ARGV_STR)
        self.write32(STACK_TOP + 8, 0)
        self.write32(STACK_TOP + 12, 0)

        # errno cell
        self.errno_ptr = self.guest_alloc(4, zero=True)

        self._parse_objc()
        self._install_hooks()

    def _reset_guest(self, sp=STACK_TOP):
        self.ret_stack.clear()
        self.fault = None
        self.redirect_info = None
        for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3):
            self.wreg(r, 0)
        self.wreg(UC_ARM_REG_SP, sp)
        self.wreg(UC_ARM_REG_LR, SENTINEL)
        try:
            self.wreg(UC_ARM_REG_CPSR, 0x400001D3)
        except UcError:
            pass

    # ------------------------------------------------------------------
    # objc metadata
    # ------------------------------------------------------------------
    def _section(self, name, seg=None):
        for s in self.m.sections:
            if s['name'] == name and (seg is None or s['seg'] == seg):
                return s
        return None

    def _parse_method_list(self, addr):
        out = {}
        if not addr or addr < IMAGE_BASE or addr >= IMAGE_SIZE:
            return out
        head = self.read_words(addr, 2)
        if not head:
            return out
        entsize_flags, count = head
        count &= 0x3FFFFFFF
        if count <= 0 or count > 4096:
            return out
        for i in range(count):
            w = self.read_words(addr + 8 + i * 12, 3)
            if not w:
                break
            namep, typesp, imp = w
            sel = self.read_cstr(namep)
            if sel and sel not in out:
                out[sel] = imp
        return out

    def _parse_class_at(self, ptr, meta=False):
        w = self.read_words(ptr, 5)
        if not w:
            return None
        isa, sup, cache, vtable, data = w
        ro = data & ~3
        if ro < IMAGE_BASE or ro >= IMAGE_SIZE:
            return None
        ro_w = self.read_words(ro, 10)
        if not ro_w:
            return None
        (flags, instart, instsize, ivarlayout, namep,
         methods, protocols, ivars, weaklayout, props) = ro_w
        name = self.read_cstr(namep) or f'class_{ptr:x}'
        mlist = self._parse_method_list(methods)
        info = dict(ptr=ptr, isa=isa, super=sup, ro=ro, flags=flags,
                    instance_start=instart, instance_size=instsize,
                    name=name, meta=meta, methods=mlist)
        return info

    def _parse_objc(self):
        sec = self._section('__objc_classlist')
        if sec is None:
            return
        n = sec['size'] // 4
        for i in range(n):
            p = self.read32(sec['addr'] + i * 4)
            if not p:
                continue
            info = self._parse_class_at(p, meta=False)
            if not info:
                continue
            self.classes[p] = info
            self.guest_class_order.append(p)
            isa = info['isa']
            if isa and isa not in self.host_thunks and isa not in self.classes:
                meta_info = self._parse_class_at(isa, meta=True)
                if meta_info:
                    self.classes[isa] = meta_info

    def class_name_of(self, obj):
        if not obj:
            return 'nil'
        if obj in self.host_thunks:
            return self.host_thunks[obj]
        if obj in self.classes:
            return self.classes[obj]['name']
        isa = self.read32(obj)
        if isa is None:
            return f'0x{obj & 0xFFFFFFFF:08x}'
        if isa in self.classes:
            return self.classes[isa]['name']
        if isa in self.host_thunks:
            return self.host_thunks[isa]
        return f'0x{obj & 0xFFFFFFFF:08x}'

    def _is_class_object(self, obj):
        if obj in self.classes:
            return not self.classes[obj]['meta']
        if obj in self.host_thunks:
            return True
        isa = self.read32(obj) if obj else None
        return bool(isa in self.classes and self.classes[isa]['meta'])

    def lookup_method_from(self, cls, sel):
        """Walk guest class chain starting at cls. Returns (imp, owner) or (None, None)."""
        guard = 0
        c = cls
        while c and guard < 64:
            guard += 1
            if c in self.host_thunks:
                return None, None
            info = self.classes.get(c)
            if info is None:
                return None, None
            imp = info['methods'].get(sel)
            if imp:
                return imp, info
            c = info['super']
        return None, None

    # ------------------------------------------------------------------
    # hooks
    # ------------------------------------------------------------------
    def _install_hooks(self):
        self.uc.hook_add(UC_HOOK_CODE, self._hook_thunk, begin=THUNK_BASE, end=THUNK_END - 1)
        self.uc.hook_add(UC_HOOK_CODE, self._hook_sentinel, begin=SENTINEL, end=SENTINEL_END - 1)
        self.uc.hook_add(UC_HOOK_BLOCK, self._hook_block)
        self.uc.hook_add(UC_HOOK_MEM_READ_UNMAPPED, self._mem_hook('read'))
        self.uc.hook_add(UC_HOOK_MEM_WRITE_UNMAPPED, self._mem_hook('write'))
        self.uc.hook_add(UC_HOOK_MEM_FETCH_UNMAPPED, self._mem_hook('fetch'))

    def _mem_hook(self, label):
        def cb(uc, access, address, size, value, user_data):
            self.fault = dict(access=label, addr=address, size=size, value=value,
                              pc=uc.reg_read(UC_ARM_REG_PC), lr=uc.reg_read(UC_ARM_REG_LR))
            return False
        return cb

    def _hook_block(self, uc, addr, size, user_data):
        if THUNK_BASE <= addr < THUNK_END or SENTINEL <= addr < SENTINEL_END:
            return
        key = (addr, size)
        n = self.block_len.get(key)
        if n is None:
            thumb = bool(uc.reg_read(UC_ARM_REG_CPSR) & 0x20)
            cs = _CS_THUMB if thumb else _CS_ARM
            n = 0
            if cs is not None:
                data = self.read_bytes(addr, size)
                if data:
                    try:
                        n = sum(1 for _ in cs.disasm(data, addr))
                    except Exception:
                        n = 0
            if n <= 0:
                n = max(1, size // 4)
            if len(self.block_len) < 200000:
                self.block_len[key] = n
        self.insn_count += n
        if self.insn_count >= self.next_limit_check:
            self.next_limit_check = self.insn_count + 250000
            self._check_limits()

    def _check_limits(self):
        if self.deadline is not None and time.monotonic() > self.deadline:
            if self.stop_reason is None:
                self.stop_reason = EXIT_REASON_TIMEOUT
            self.uc.emu_stop()
            return True
        if self.insn_count >= self.args.max_insns:
            if self.stop_reason is None:
                self.stop_reason = EXIT_REASON_MAX
            self.uc.emu_stop()
            return True
        return False

    # ------------------------------------------------------------------
    # thunk dispatch
    # ------------------------------------------------------------------
    def _hook_thunk(self, uc, addr, size, user_data):
        sym = self.thunk2sym.get(addr)
        if sym is None:
            self.stop_reason = EXIT_REASON_UNKNOWN_THUNK
            uc.emu_stop()
            return
        if self._check_limits():
            return

        a0 = uc.reg_read(UC_ARM_REG_R0)
        a1 = uc.reg_read(UC_ARM_REG_R1)
        a2 = uc.reg_read(UC_ARM_REG_R2)
        a3 = uc.reg_read(UC_ARM_REG_R3)
        lr = uc.reg_read(UC_ARM_REG_LR)

        self.call_index += 1
        self.call_counts[sym] += 1
        self.redirect_info = None

        note = ''
        key = sym
        if sym in OBJC_SEND and self.args.objc:
            note, key = self._decode_objc_call(sym, a0, a1, a2, a3)

        ev = dict(i=self.call_index, sym=sym, a0=a0, a1=a1, a2=a2, a3=a3,
                  lr=lr, site=(lr - 4) & 0xFFFFFFFF,
                  caller=self.sym_for((lr - 4) & 0xFFFFFFFF),
                  cat=self.category.get(sym, 'default'), note=note, ret=None)
        if sym not in self.seen_syms:
            self.seen_syms.add(sym)
            ev['first'] = True
        if len(self.calls) < 4000:
            self.calls.append(ev)
        if key not in self.trace_keys and len(self.trace) < self.args.trace_depth:
            self.trace_keys.add(key)
            self.trace.append(ev)

        h = self.handlers.get(sym)
        if h is not None:
            try:
                res = h(a0, a1, a2, a3)
            except Exception:
                self.internal_error = traceback.format_exc()
                self.stop_reason = EXIT_REASON_INTERNAL
                self.log('[internal] handler for %s raised:\n%s' % (sym, self.internal_error))
                try:
                    uc.emu_stop()
                except UcError:
                    pass
                return
        else:
            res = 0
            if sym not in self.notes:
                self.notes.add(sym)
                self.log(f'[unimplemented] {sym}({hexs(a0)}, {hexs(a1)}, {hexs(a2)}, {hexs(a3)}) at '
                         f'{self.sym_for((lr - 4) & 0xFFFFFFFF)} -> 0')

        if res is REDIRECT:
            ev['ret'] = 'redirect'
            if self.redirect_info:
                ev['note'] = (note + ' -> ' + self.redirect_info).strip()
        else:
            try:
                uc.reg_write(UC_ARM_REG_R0, res & 0xFFFFFFFF)
            except UcError:
                pass
            ev['ret'] = res & 0xFFFFFFFF
            try:
                uc.reg_write(UC_ARM_REG_PC, lr)
            except UcError:
                pass

        if self.call_index <= self.args.max_log_calls:
            self.log(f"[{self.call_index:6d}] {sym:<34} a0={hexs(a0)} a1={hexs(a1)} a2={hexs(a2)} a3={hexs(a3)}"
                     f" at {self.sym_for((lr - 4) & 0xFFFFFFFF)}"
                     + (f'  ; {note}' if note else '')
                     + (f'  -> {ev["ret"]}' if not isinstance(ev['ret'], str) else f'  -> {ev["ret"]}'))

    def _hook_sentinel(self, uc, addr, size, user_data):
        if self._check_limits():
            return
        if self.ret_stack:
            ret, lr = self.ret_stack.pop()
            self.objc_returns += 1
            self.wreg(UC_ARM_REG_PC, ret)
            self.wreg(UC_ARM_REG_LR, lr)
            return
        self.top_return = True
        uc.emu_stop()

    # ------------------------------------------------------------------
    # objc dispatch
    # ------------------------------------------------------------------
    def _decode_objc_call(self, sym, a0, a1, a2, a3):
        if sym == '_objc_msgSend':
            recv, selp = a0, a1
        elif sym == '_objc_msgSendSuper2':
            recv, selp = self.read32(a0) or 0, a1
        else:  # stret
            recv, selp = a1, a2
        sel = self.read_cstr(selp) if selp else None
        cls = self.class_name_of(recv) if recv else 'nil'
        if not sel:
            sel = f'<bad sel {hexs(selp)}>'
        sign = '+' if self._is_class_object(recv) else '-'
        return f'{sign}[{cls} {sel}]', (sym, sign, cls, sel)

    def _redirect_to(self, imp, args4):
        lr = self.uc.reg_read(UC_ARM_REG_LR)
        if not (TEXT_LO <= (lr & ~1) < TEXT_HI):
            self.log(f'[objc] cannot return to LR={hexs(lr)} (not code); returning 0')
            return False
        if imp in self.thunk2sym:
            # method resolved to a host import thunk: call it directly
            self.uc.reg_write(UC_ARM_REG_LR, lr)
            self.uc.reg_write(UC_ARM_REG_PC, imp)
            return True
        if len(self.ret_stack) >= 64:
            self.log('[objc] call depth limit reached; returning 0')
            return False
        self.ret_stack.append((lr, lr))
        self.objc_depth_max = max(self.objc_depth_max, len(self.ret_stack))
        for i, v in enumerate(args4):
            self.uc.reg_write((UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)[i],
                              int(v) & 0xFFFFFFFF)
        self.uc.reg_write(UC_ARM_REG_LR, SENTINEL)
        self.uc.reg_write(UC_ARM_REG_PC, imp)
        self.redirects += 1
        self.redirect_info = f'guest IMP {self.sym_for(imp & ~1)}'
        return True

    def _host_send(self, sym, recv, sel):
        name = self.class_name_of(recv)
        sign = '+' if self._is_class_object(recv) else '-'
        self.host_sends[(sign, name, sel)] += 1
        if not self.args.quiet_host:
            key = (sign, name, sel)
            if key not in self.notes:
                self.notes.add(key)
                self.log(f'[host-objc] {sign}[{name} {sel}] -> 0/nil')

    def _guest_send(self, sym, recv, sel, super_start=None, selptr=None):
        cls = super_start if super_start is not None else (self.read32(recv) if recv else 0)
        if not cls:
            return 0
        if cls in self.host_thunks:
            self._host_send(sym, recv, sel)
            return 0
        imp, owner = self.lookup_method_from(cls, sel)
        if imp is None:
            sign = '+' if self._is_class_object(recv) else '-'
            cname = owner['name'] if owner else self.class_name_of(recv)
            msg = f'missing selector {sign}[{cname} {sel}]'
            if msg not in self._missing_set:
                self._missing_set.add(msg)
                self.missing_selectors.append(msg)
                self.log('[objc] ' + msg)
            return 0
        if sel in ('alloc', 'allocWithZone:', 'new') and self._is_class_object(recv):
            self.instantiated[owner['name'] if owner else self.class_name_of(recv)] += 1
        if self.args.no_guest_imp:
            return 0
        if selptr is None:
            selptr = self.uc.reg_read(UC_ARM_REG_R1)
        if self._redirect_to(imp, (recv, selptr, self.uc.reg_read(UC_ARM_REG_R2),
                                   self.uc.reg_read(UC_ARM_REG_R3))):
            return REDIRECT
        return 0

    # ------------------------------------------------------------------
    # HLE handlers
    # ------------------------------------------------------------------
    def _install_handlers(self):
        H = self.handlers

        def reg(name, fn):
            H[name] = fn

        # ---- entry / exit --------------------------------------------
        reg('_exit', self.h_exit)

        # ---- memory ---------------------------------------------------
        reg('_malloc', lambda a0, a1, a2, a3: self.guest_alloc(a0))
        reg('_calloc', lambda a0, a1, a2, a3: self.guest_alloc(a0 * a1, zero=True))
        reg('_realloc', self.h_realloc)
        reg('_free', lambda a0, a1, a2, a3: 0)
        reg('_bzero', lambda a0, a1, a2, a3: self._bzero(a0, a1))
        reg('_memcpy', lambda a0, a1, a2, a3: self._memcpy(a0, a1, a2))
        reg('_memmove', lambda a0, a1, a2, a3: self._memcpy(a0, a1, a2))
        reg('_memset', lambda a0, a1, a2, a3: self._memset(a0, a1, a2))
        reg('_memcmp', lambda a0, a1, a2, a3: self._memcmp(a0, a1, a2))
        reg('_strlen', lambda a0, a1, a2, a3: len(self.read_cstr(a0) or ''))
        reg('_strcmp', lambda a0, a1, a2, a3: self._strcmp(a0, a1, 0))
        reg('_strncmp', lambda a0, a1, a2, a3: self._strcmp(a0, a1, a2))
        reg('_strcasecmp', lambda a0, a1, a2, a3: self._strcmp(a0, a1, 0, True))
        reg('_strncasecmp', lambda a0, a1, a2, a3: self._strcmp(a0, a1, a2, True))
        reg('_strcpy', lambda a0, a1, a2, a3: self._strcpy(a0, a1, None))
        reg('_strncpy', lambda a0, a1, a2, a3: self._strcpy(a0, a1, a2))
        reg('_strcat', lambda a0, a1, a2, a3: self._strcat(a0, a1))
        reg('_strlcpy', lambda a0, a1, a2, a3: self._strcpy(a0, a1, a2, ret_len=True))
        reg('_strchr', lambda a0, a1, a2, a3: self._strchr(a0, a1, False))
        reg('_strrchr', lambda a0, a1, a2, a3: self._strchr(a0, a1, True))
        reg('_strstr', lambda a0, a1, a2, a3: self._strstr(a0, a1))
        reg('_strcspn', lambda a0, a1, a2, a3: self._strcspn(a0, a1))
        reg('_strtok', lambda a0, a1, a2, a3: self._strtok(a0, a1))
        reg('_strtol', lambda a0, a1, a2, a3: self._strtol(a0, a1, a2))
        reg('_atoi', lambda a0, a1, a2, a3: self._strtol(a0, 0, 10))
        reg('_atof', lambda a0, a1, a2, a3: self._atof(a0))
        reg('_tolower', lambda a0, a1, a2, a3: (a0 + 32) if 65 <= (a0 & 0xFF) <= 90 else (a0 & 0xFF))
        reg('___tolower', self.handlers['_tolower'])
        reg('_strftime', lambda a0, a1, a2, a3: 0)

        # ---- stdio ----------------------------------------------------
        reg('_printf', lambda a0, a1, a2, a3: self._printf_fd(None, a0, 1, (a0, a1, a2, a3)))
        reg('_fprintf', lambda a0, a1, a2, a3: self._printf_fd(a0, a1, 2, (a0, a1, a2, a3)))
        reg('_sprintf', lambda a0, a1, a2, a3: self._sprintf(a0, a1, 2, (a0, a1, a2, a3), None))
        reg('_snprintf', lambda a0, a1, a2, a3: self._sprintf(a0, a2, 3, (a0, a1, a2, a3), a1))
        reg('_vfprintf', lambda a0, a1, a2, a3: 0)
        reg('_vsprintf', lambda a0, a1, a2, a3: 0)
        reg('_puts', lambda a0, a1, a2, a3: self._puts(a0))
        reg('_putchar', lambda a0, a1, a2, a3: self._putchar(a0))
        reg('_NSLog', lambda a0, a1, a2, a3: self._printf_fd(None, a0, 1, (a0, a1, a2, a3), prefix='NSLog: '))
        reg('_fopen', lambda a0, a1, a2, a3: self._fopen(a0, a1))
        reg('_fclose', lambda a0, a1, a2, a3: 0)
        reg('_fread', lambda a0, a1, a2, a3: 0)
        reg('_fwrite', lambda a0, a1, a2, a3: 0)
        reg('_fseek', lambda a0, a1, a2, a3: 0)
        reg('_ftell', lambda a0, a1, a2, a3: 0)
        reg('_fgets', lambda a0, a1, a2, a3: 0)
        reg('_sscanf', lambda a0, a1, a2, a3: 0)
        reg('_stat', lambda a0, a1, a2, a3: self._stat(a0))
        reg('_remove', lambda a0, a1, a2, a3: -1)
        reg('_rename', lambda a0, a1, a2, a3: -1)

        # ---- misc libc ------------------------------------------------
        reg('_gettimeofday', self.h_gettimeofday)
        reg('_time', self.h_time)
        reg('_localtime_r', self.h_localtime_r)
        reg('_usleep', lambda a0, a1, a2, a3: 0)
        reg('_nanosleep', lambda a0, a1, a2, a3: 0)
        reg('_srand', self.h_srand)
        reg('_rand', self.h_rand)
        reg('_sched_yield', lambda a0, a1, a2, a3: 0)
        reg('___error', lambda a0, a1, a2, a3: self.errno_ptr)
        reg('_sysctlbyname', lambda a0, a1, a2, a3: -1)
        reg('_uname', self.h_uname)
        reg('_realpath$DARWIN_EXTSN', self.h_realpath)
        reg('_chdir', lambda a0, a1, a2, a3: 0)
        reg('_getcwd', self.h_getcwd)
        reg('___assert_rtn', self.h_assert)
        reg('___cxa_atexit', lambda a0, a1, a2, a3: 0)
        reg('___cxa_guard_acquire', self.h_guard_acquire)
        reg('___cxa_guard_release', self.h_guard_release)
        reg('___cxa_pure_virtual', lambda a0, a1, a2, a3: 0)
        reg('_CC_MD5', self.h_cc_md5)
        reg('_pthread_create', lambda a0, a1, a2, a3: 0)
        reg('_pthread_cancel', lambda a0, a1, a2, a3: 0)
        reg('_pthread_setcanceltype', lambda a0, a1, a2, a3: 0)
        reg('_pthread_testcancel', lambda a0, a1, a2, a3: 0)

        # C++ runtime that the static constructors use
        reg('__Znwm', lambda a0, a1, a2, a3: self.guest_alloc(a0))
        reg('__Znam', lambda a0, a1, a2, a3: self.guest_alloc(a0))
        reg('__ZnwmRKSt9nothrow_t', lambda a0, a1, a2, a3: self.guest_alloc(a0))
        reg('__ZdlPv', lambda a0, a1, a2, a3: 0)
        reg('__ZdaPv', lambda a0, a1, a2, a3: 0)
        reg('__ZdlPvRKSt9nothrow_t', lambda a0, a1, a2, a3: 0)

        # ---- ObjC -----------------------------------------------------
        if self.args.objc:
            reg('_objc_msgSend', self.h_msgSend)
            reg('_objc_msgSendSuper2', self.h_msgSendSuper2)
            reg('_objc_msgSend_stret', self.h_msgSend_stret)
            reg('_objc_setProperty', self.h_setProperty)
            reg('_objc_begin_catch', lambda a0, a1, a2, a3: 0)
            reg('_objc_end_catch', lambda a0, a1, a2, a3: 0)
            reg('_objc_enumerationMutation', lambda a0, a1, a2, a3: 0)
            reg('___objc_personality_v0', lambda a0, a1, a2, a3: 0)

    # ---- objc handlers ---------------------------------------------------
    def h_msgSend(self, a0, a1, a2, a3):
        recv, selp = a0, a1
        if not recv:
            return 0
        sel = self.read_cstr(selp) if selp else None
        if not sel:
            return 0
        cls = self.read32(recv)
        if cls is None:
            return 0
        if recv in self.host_thunks or cls in self.host_thunks:
            self._host_send('_objc_msgSend', recv, sel)
            return 0
        return self._guest_send('_objc_msgSend', recv, sel)

    def h_msgSendSuper2(self, a0, a1, a2, a3):
        if not a0:
            return 0
        recv = self.read32(a0)
        if not recv:
            return 0
        sel = self.read_cstr(a1) if a1 else None
        if not sel:
            return 0
        cls_field = self.read32(a0 + 4) or 0
        if cls_field in self.host_thunks:
            self._host_send('_objc_msgSendSuper2', recv, sel)
            return 0
        info = self.classes.get(cls_field)
        start = info['super'] if info else None
        if start is None:
            return 0
        if start in self.host_thunks:
            self._host_send('_objc_msgSendSuper2', recv, sel)
            return 0
        return self._guest_send('_objc_msgSendSuper2', recv, sel, super_start=start)

    def h_msgSend_stret(self, a0, a1, a2, a3):
        # struct-return receiver in r1, selector in r2; we ignore the struct result.
        recv = a1
        if not recv:
            return 0
        sel = self.read_cstr(a2) if a2 else None
        if sel:
            if recv in self.host_thunks or (self.read32(recv) or 0) in self.host_thunks:
                self._host_send('_objc_msgSend_stret', recv, sel)
                return 0
            imp, owner = None, None
            if self.read32(recv) in self.classes:
                imp, owner = self.lookup_method_from(self.read32(recv), sel)
            if imp and not self.args.no_guest_imp:
                sp = self.uc.reg_read(UC_ARM_REG_SP)
                if self._redirect_to(imp, (recv, a2, a3, self.read32(sp) or 0)):
                    return REDIRECT
        return 0

    def h_setProperty(self, a0, a1, a2, a3):
        # objc_setProperty(self, _cmd, offset, newValue, atomic, customSel)
        if a0 and a2 < 0x10000:
            try:
                self.write32(a0 + a2, a3)
            except UcError:
                pass
        return 0

    # ---- libc helpers ----------------------------------------------------
    def _bzero(self, ptr, n):
        if not ptr or n <= 0:
            return 0
        n = min(n, 0x4000000)
        try:
            self.uc.mem_write(ptr, b'\x00' * n)
        except UcError:
            return -1
        return 0

    def _memcpy(self, dst, src, n):
        if not dst or not src or n <= 0:
            return dst or 0
        n = min(n, 0x4000000)
        data = self.read_bytes(src, n)
        if data is None:
            return 0
        try:
            self.uc.mem_write(dst, data)
        except UcError:
            return 0
        return dst

    def _memset(self, dst, c, n):
        if not dst or n <= 0:
            return dst or 0
        n = min(n, 0x4000000)
        try:
            self.uc.mem_write(dst, bytes([c & 0xFF]) * n)
        except UcError:
            return 0
        return dst

    def _memcmp(self, a, b, n):
        if not a or not b or n <= 0:
            return 0
        n = min(n, 0x100000)
        da = self.read_bytes(a, n) or b''
        db = self.read_bytes(b, n) or b''
        for x, y in zip(da, db):
            if x != y:
                return x - y if x < y else x - y
        return 0

    def _strcmp(self, a, b, n, ci=False):
        sa = self.read_cstr(a) if a else None
        sb = self.read_cstr(b) if b else None
        if sa is None or sb is None:
            return 0
        if ci:
            sa, sb = sa.lower(), sb.lower()
        if n and n <= 0x100000:
            sa, sb = sa[:n], sb[:n]
        if sa == sb:
            return 0
        return -1 if sa < sb else 1

    def _strcpy(self, dst, src, n, ret_len=False):
        s = self.read_cstr(src) if src else None
        if s is None or not dst:
            return 0
        if n is not None and n >= 0:
            s = s[:max(0, n - 1)]
        data = s.encode('latin1', 'replace') + b'\x00'
        try:
            self.uc.mem_write(dst, data)
        except UcError:
            return 0
        return len(s) if ret_len else dst

    def _strcat(self, dst, src):
        ds = self.read_cstr(dst) if dst else None
        ss = self.read_cstr(src) if src else None
        if ds is None or ss is None:
            return 0
        try:
            self.uc.mem_write(dst + len(ds), ss.encode('latin1', 'replace') + b'\x00')
        except UcError:
            return 0
        return dst

    def _strchr(self, s, c, last):
        st = self.read_cstr(s) if s else None
        if st is None:
            return 0
        c = c & 0xFF
        idx = st.rfind(chr(c)) if last else st.find(chr(c))
        if idx < 0:
            return 0
        return s + idx

    def _strstr(self, hay, needle):
        h = self.read_cstr(hay) if hay else None
        n = self.read_cstr(needle) if needle else None
        if h is None or n is None or not n:
            return 0
        i = h.find(n)
        return 0 if i < 0 else hay + i

    def _strcspn(self, s, reject):
        st = self.read_cstr(s) if s else None
        rj = self.read_cstr(reject) if reject else None
        if st is None or rj is None:
            return 0
        for i, ch in enumerate(st):
            if ch in rj:
                return i
        return len(st)

    def _strtok(self, s, delim):
        d = self.read_cstr(delim) if delim else None
        if d is None:
            return 0
        p = s if s else self.strtok_state
        if not p:
            return 0
        st = self.read_cstr(p)
        if st is None:
            return 0
        i = 0
        while i < len(st) and st[i] in d:
            i += 1
        if i >= len(st):
            self.strtok_state = 0
            return 0
        start = p + i
        j = i
        while j < len(st) and st[j] not in d:
            j += 1
        if j < len(st):
            self.write_bytes(p + j, b'\x00')
            self.strtok_state = p + j + 1
        else:
            self.strtok_state = 0
        return start

    def _strtol(self, s, endp, base):
        st = self.read_cstr(s) if s else None
        if st is None:
            return 0
        i = 0
        while i < len(st) and st[i] in ' \t\r\n':
            i += 1
        start = i
        sign = 1
        if i < len(st) and st[i] in '+-':
            if st[i] == '-':
                sign = -1
            i += 1
        b = base or 10
        digits = '0123456789abcdefghijklmnopqrstuvwxyz'
        num = 0
        consumed = False
        if b == 16 and st[i:i + 2].lower() == '0x':
            i += 2
        while i < len(st):
            c = st[i].lower()
            if c not in digits:
                break
            d = digits.index(c)
            if d >= b:
                break
            num = num * b + d
            i += 1
            consumed = True
        if not consumed:
            i = start
        if endp:
            self.write32(endp, s + i)
        return (sign * num) & 0xFFFFFFFF

    def _atof(self, s):
        st = self.read_cstr(s) if s else None
        if not st:
            return 0
        import re
        mm = re.match(r'\s*[-+]?(\d+(\.\d*)?|\.\d+)([eE][-+]?\d+)?', st)
        if not mm:
            return 0
        try:
            f = float(mm.group(0))
        except ValueError:
            return 0
        # single-precision float bits in r0
        return struct.unpack('<I', struct.pack('<f', f))[0]

    # ---- formatted output ------------------------------------------------
    def _format(self, fmt, first_reg, regs):
        sp = self.uc.reg_read(UC_ARM_REG_SP)
        idx = [0]

        def getarg():
            i = idx[0]
            idx[0] += 1
            reg = first_reg + i
            if reg < 4:
                return regs[reg] & 0xFFFFFFFF
            return self.read32(sp + 4 * (reg - 4)) or 0

        out = []
        i = 0
        while i < len(fmt):
            c = fmt[i]
            if c != '%':
                out.append(c)
                i += 1
                continue
            i += 1
            if i >= len(fmt):
                break
            if fmt[i] == '%':
                out.append('%')
                i += 1
                continue
            start = i
            while i < len(fmt) and fmt[i] in '-+ #0123456789.*':
                i += 1
            while i < len(fmt) and fmt[i] in 'hlqjztL':
                i += 1
            if i >= len(fmt):
                break
            conv = fmt[i]
            i += 1
            try:
                if conv in 'di':
                    v = getarg()
                    if v & 0x80000000:
                        v -= 0x100000000
                    out.append(str(v))
                elif conv == 'u':
                    out.append(str(getarg()))
                elif conv in 'xX':
                    out.append(format(getarg(), conv))
                elif conv == 'c':
                    out.append(chr(getarg() & 0xFF))
                elif conv == 's':
                    p = getarg()
                    s = self.read_cstr(p) if p else '(null)'
                    out.append(s if s is not None else '(badptr)')
                elif conv == 'p':
                    out.append(hexs(getarg()))
                elif conv == '@':
                    out.append('<objc ' + hexs(getarg()) + '>')
                elif conv in 'fFgGeE':
                    getarg()
                    getarg()
                    out.append('0.0')
                else:
                    out.append('%' + fmt[start:i])
            except Exception:
                out.append('%' + fmt[start:i])
        return ''.join(out), idx[0]

    def _printf_fd(self, fd, fmtp, first_reg, regs, prefix=''):
        fmt = self.read_cstr(fmtp) if fmtp else None
        if fmt is None:
            return 0
        try:
            text, n = self._format(fmt, first_reg, regs)
        except Exception:
            return 0
        text = text[:4096]
        self.log(prefix + text)
        self.notes.add(('printf', text[:120]))
        return len(text)

    def _sprintf(self, buf, fmtp, first_reg, regs, maxlen):
        fmt = self.read_cstr(fmtp) if fmtp else None
        if fmt is None:
            return 0
        text, n = self._format(fmt, first_reg, regs)
        data = text.encode('latin1', 'replace')
        if maxlen is not None:
            data = data[:max(0, maxlen - 1)]
        if buf:
            try:
                self.uc.mem_write(buf, data + b'\x00')
            except UcError:
                return 0
        return len(data)

    def _puts(self, s):
        st = self.read_cstr(s) if s else None
        if st is not None:
            self.log(st)
        return 0

    def _putchar(self, c):
        ch = chr(c & 0xFF)
        self.log(ch)
        return c & 0xFF

    def _fopen(self, pathp, modep):
        p = self.read_cstr(pathp) if pathp else None
        m = self.read_cstr(modep) if modep else None
        if p and p not in self._file_probe_set:
            self._file_probe_set.add(p)
            self.file_probes.append(('fopen', p, m))
        return 0

    def _stat(self, pathp):
        p = self.read_cstr(pathp) if pathp else None
        if p and p not in self._file_probe_set:
            self._file_probe_set.add(p)
            self.file_probes.append(('stat', p, None))
        return -1

    # ---- misc handlers ---------------------------------------------------
    def h_exit(self, a0, a1, a2, a3):
        self.exit_calls += 1
        self.exit_code = a0
        self.stop_reason = EXIT_REASON_EXIT
        self.uc.emu_stop()
        return 0

    def h_realloc(self, ptr, size, a2, a3):
        if not ptr:
            return self.guest_alloc(size)
        old = self.heap_sizes.get(ptr, 0)
        newp = self.guest_alloc(size)
        if newp and old:
            data = self.read_bytes(ptr, min(old, size))
            if data:
                try:
                    self.uc.mem_write(newp, data)
                except UcError:
                    pass
        return newp

    def h_gettimeofday(self, tv, tz, a2, a3):
        if tv:
            try:
                self.uc.mem_write(tv, struct.pack('<II', 1262304000, 0))
            except UcError:
                pass
        if tz:
            try:
                self.uc.mem_write(tz, b'\x00' * 8)
            except UcError:
                pass
        return 0

    def h_time(self, tp, a1, a2, a3):
        now = 1262304000
        if tp:
            try:
                self.write32(tp, now)
            except UcError:
                pass
        return now

    def h_localtime_r(self, timep, result, a2, a3):
        if result:
            try:
                self.uc.mem_write(result, b'\x00' * 36)
                self.write32(result + 20, 110)   # tm_year = 2010
            except UcError:
                pass
        return result

    def h_srand(self, seed, a1, a2, a3):
        self.rand_state = seed & 0xFFFFFFFF
        return 0

    def h_rand(self, a0, a1, a2, a3):
        self.rand_state = (self.rand_state * 1103515245 + 12345) & 0x7FFFFFFF
        return self.rand_state

    def h_uname(self, buf, a1, a2, a3):
        if buf:
            try:
                self.uc.mem_write(buf, b'\x00' * 512)
            except UcError:
                pass
        return 0

    def h_realpath(self, pathp, resolved, a2, a3):
        p = self.read_cstr(pathp) if pathp else None
        if resolved:
            try:
                self.uc.mem_write(resolved, (p or '').encode('latin1') + b'\x00')
            except UcError:
                pass
            return resolved
        return pathp or 0

    def h_getcwd(self, buf, size, a2, a3):
        if buf and (size is None or size < 1):
            return 0
        if buf:
            try:
                self.uc.mem_write(buf, b'/\x00')
            except UcError:
                pass
        return buf or 0

    def h_assert(self, func, file, line, expr):
        f = self.read_cstr(func) if func else '?'
        fl = self.read_cstr(file) if file else '?'
        e = self.read_cstr(expr) if expr else '?'
        self.log(f'[assert] {f}: {fl}:{line}: {e}')
        return 0

    def h_guard_acquire(self, guard, a1, a2, a3):
        if not guard:
            return 1
        b = self.read_bytes(guard, 1)
        if b and b[0]:
            return 0
        return 1

    def h_guard_release(self, guard, a1, a2, a3):
        if guard:
            try:
                self.write_bytes(guard, b'\x01')
            except UcError:
                pass
        return 0

    def h_cc_md5(self, data, length, md, a3):
        if md:
            try:
                self.uc.mem_write(md, b'\x00' * 16)
            except UcError:
                pass
        return md

    # ------------------------------------------------------------------
    # run
    # ------------------------------------------------------------------
    def _execute(self, pc, budget):
        """Run from pc until the sentinel with an empty return stack.

        Returns (status, detail) where status is one of:
        'returned', 'fault', 'exit', 'max', 'timeout', 'internal', 'aborted'
        """
        self.top_return = False
        self.fault = None
        self.ret_stack.clear()
        count = max(1, min(budget, self.args.max_insns - self.insn_count))
        try:
            self.uc.emu_start(pc, NEVER, 0, count)
        except UcError as e:
            if self.fault is None:
                self.fault = dict(access='?', addr=None, size=None, value=None,
                                  pc=self.uc.reg_read(UC_ARM_REG_PC),
                                  lr=self.uc.reg_read(UC_ARM_REG_LR))
            return ('fault', f'{e}')

        if self.stop_reason == EXIT_REASON_INTERNAL:
            return ('internal', self.internal_error or 'handler exception')
        if self.stop_reason == EXIT_REASON_TIMEOUT:
            return ('timeout', None)
        if self.stop_reason == EXIT_REASON_EXIT:
            return ('exit', None)
        if self.stop_reason == EXIT_REASON_UNKNOWN_THUNK:
            return ('aborted', 'thunk at unmapped symbol')
        if self.top_return:
            return ('returned', None)
        # emu_start returned without the sentinel and without an explicit stop:
        # the instruction count was exhausted.
        if self.stop_reason is None:
            self.stop_reason = EXIT_REASON_MAX
        return ('max', None)

    def run(self):
        a = self.args
        self.setup()
        self.log('=' * 78)
        self.log(f'boot trace: {os.path.basename(self.path)}')
        self.log(f'  size      : {len(self.raw)} bytes')
        self.log(f'  entry     : {hexs(self.entry)} ({self.sym_for(self.entry)})')
        self.log(f'  segments  : ' + ', '.join(f"{s['name']}@{s['vmaddr']:#x}+{s['vmsize']:#x}"
                                                for s in self.m.segments))
        self.log(f'  dylibs    : {len(self.m.dylibs)}')
        self.log(f'  binds     : {self.bind_count} slots, {len(self.sym2thunk)} unique symbols, '
                 f'{len(self.host_thunks)} host class objects')
        self.log(f'  objc      : {len(self.guest_class_order)} guest classes in __objc_classlist')
        self.log(f'  mode      : max-insns={a.max_insns} objc={a.objc} '
                 f'mod-init={a.mod_init} timeout={a.timeout}')
        self.log('=' * 78)

        if a.timeout:
            self.deadline = self.t0 + a.timeout

        # ---- constructors -------------------------------------------
        if a.mod_init:
            sec = self._section('__mod_init_func')
            if sec is not None:
                self.ctor_total = sec['size'] // 4
                self.log(f'\n--- __mod_init_func: {self.ctor_total} constructors ---')
                for i in range(self.ctor_total):
                    addr = self.read32(sec['addr'] + i * 4)
                    if not addr:
                        continue
                    self.ctor_invoked += 1
                    if i % 50 == 0 or i == self.ctor_total - 1:
                        self.log(f'[mod_init] {i}/{self.ctor_total} @ {hexs(addr)} '
                                 f'(insns={self.insn_count})')
                    self._reset_guest()
                    self.wreg(UC_ARM_REG_R0, 0)
                    status, detail = self._execute(addr, self.args.max_insns - self.insn_count)
                    rec = dict(index=i, addr=addr, status=status,
                               symbol=self.sym_for(addr & ~1))
                    self.ctor_records.append(rec)
                    if status == 'returned':
                        self.ctor_returned += 1
                    elif status == 'fault':
                        rec['fault'] = dict(self.fault or {})
                        rec['detail'] = detail
                        self.ctor_faults.append(rec)
                        self.log(f'[mod_init] CRASH in constructor #{i} @ {hexs(addr)} '
                                 f'({self.sym_for(addr & ~1)}): {detail} '
                                 f'fault pc={hexs((self.fault or {}).get("pc"))} '
                                 f'addr={hexs((self.fault or {}).get("addr"))}')
                    elif status in ('exit', 'timeout', 'internal', 'max', 'aborted'):
                        rec['detail'] = detail
                        self.log(f'[mod_init] stop at constructor #{i} @ {hexs(addr)}: {status} {detail or ""}')
                        if status in ('exit', 'timeout', 'internal', 'max', 'aborted'):
                            break
                self.log(f'--- constructors: invoked={self.ctor_invoked} '
                         f'returned={self.ctor_returned} crashes={len(self.ctor_faults)} ---')

        # ---- entry point --------------------------------------------
        if self.stop_reason is None:
            self.log(f'\n--- entry {hexs(self.entry)} ({self.sym_for(self.entry)}) ---')
            self._reset_guest()
            self.wreg(UC_ARM_REG_R0, 1)
            self.wreg(UC_ARM_REG_R1, ARGV_BASE)
            self.wreg(UC_ARM_REG_R2, 0)
            self.wreg(UC_ARM_REG_R3, 0)
            status, detail = self._execute(self.entry, self.args.max_insns - self.insn_count)
            self.log(f'--- entry returned: {status} {detail or ""}')
            if status == 'fault':
                self.stop_reason = 'unmapped access in entry'
                self._report_fault_console()
            elif status == 'returned':
                self.stop_reason = 'returned to sentinel from entry'
            elif status == 'max':
                self.stop_reason = EXIT_REASON_MAX
            elif status == 'timeout':
                self.stop_reason = EXIT_REASON_TIMEOUT
            elif status == 'exit':
                self.stop_reason = EXIT_REASON_EXIT
            elif status == 'aborted':
                self.stop_reason = detail or 'aborted'

        self.stop_pc = self.uc.reg_read(UC_ARM_REG_PC)
        self.stop_lr = self.uc.reg_read(UC_ARM_REG_LR)
        if self.stop_reason is None:
            self.stop_reason = 'stopped'

        self.summary()
        self.flush()

    def _report_fault_console(self):
        f = self.fault or {}
        self.log(f'[fault] {f.get("access")} at {hexs(f.get("addr"))} '
                 f'(size={f.get("size")}) from pc={hexs(f.get("pc"))} '
                 f'({self.sym_for(f.get("pc") or 0)}), lr={hexs(f.get("lr"))} '
                 f'({self.sym_for((f.get("lr") or 4) - 4)})')

    def summary(self):
        self.log('\n' + '=' * 78)
        self.log(f'STOP: {self.stop_reason}')
        self.log(f'  pc={hexs(self.stop_pc)} ({self.sym_for(self.stop_pc)})  '
                 f'lr={hexs(self.stop_lr)}  insns={self.insn_count}')
        if self.fault:
            self.log(f'  fault: {self.fault.get("access")} addr={hexs(self.fault.get("addr"))} '
                     f'size={self.fault.get("size")} pc={hexs(self.fault.get("pc"))} '
                     f'({self.sym_for(self.fault.get("pc") or 0)})')
        self.log(f'  imports: {sum(self.call_counts.values())} calls, '
                 f'{len(self.call_counts)} of {len(self.sym2thunk)} symbols hit')
        first_unimpl = next((e for e in self.calls if e['cat'] != 'hle'), None)
        if first_unimpl is not None:
            self.log(f'  first unimplemented: {first_unimpl["sym"]} at call #{first_unimpl["i"]} '
                     f'({first_unimpl["cat"]}) from {first_unimpl["caller"]}'
                     + (f'  ; {first_unimpl["note"]}' if first_unimpl.get('note') else ''))
        self.log('  top imports:')
        for sym, n in self.call_counts.most_common(25):
            self.log(f'    {n:6d}  {sym:<42} [{self.category.get(sym, "?")}]')
        if self.missing_selectors:
            self.log('  missing selectors:')
            for m in self.missing_selectors[:40]:
                self.log(f'    {m}')
        else:
            self.log('  missing selectors: none')
        if self.host_sends:
            self.log('  host-class messages:')
            for (sign, cls, sel), n in self.host_sends.most_common(20):
                self.log(f'    {n:6d}  {sign}[{cls} {sel}]')
        if self.instantiated:
            self.log('  classes instantiated: ' +
                     ', '.join(f'{k}x{v}' for k, v in self.instantiated.items()))
        else:
            self.log('  classes instantiated: none')
        if self.ctor_faults:
            self.log('  constructor crashes: ' +
                     ', '.join(f'#{r["index"]}@{hexs(r["addr"])}' for r in self.ctor_faults[:20]))
        self.log('=' * 78)

    # ------------------------------------------------------------------
    # report
    # ------------------------------------------------------------------
    def report(self):
        def fault_json():
            if not self.fault:
                return None
            f = dict(self.fault)
            for k in ('addr', 'pc', 'lr', 'value'):
                v = f.get(k)
                f[k + '_hex'] = hexs(v)
            f['pc_symbol'] = self.sym_for(f.get('pc') or 0)
            f['lr_symbol'] = self.sym_for((f.get('lr') or 4) - 4)
            return f

        top = []
        for sym, n in self.call_counts.most_common():
            top.append(dict(symbol=sym, count=n, lib=self.lib_of.get(sym),
                            category=self.category.get(sym, 'default')))

        def ev_json(e):
            return dict(i=e['i'], sym=e['sym'], a0=hexs(e['a0']), a1=hexs(e['a1']),
                        a2=hexs(e['a2']), a3=hexs(e['a3']),
                        lr=hexs(e.get('lr')), site=hexs(e.get('site')),
                        caller=e['caller'], note=e.get('note', ''), cat=e['cat'],
                        ret=(e['ret'] if isinstance(e['ret'], str) else hexs(e['ret'])))

        # first import whose implementation is still missing:
        #   'default'  -> not even categorised
        #   non-'hle'  -> generic framework/libstdc++ stub
        first_unknown = None
        before_unknown = []
        first_unimplemented = None
        before_unimplemented = []
        for ev in self.calls:
            if ev['cat'] == 'default' and first_unknown is None:
                first_unknown = dict(symbol=ev['sym'], index=ev['i'],
                                     caller=ev['caller'], note=ev.get('note', ''))
            if first_unknown is None:
                before_unknown.append(dict(sym=ev['sym'], index=ev['i'],
                                           caller=ev['caller'], note=ev.get('note', ''),
                                           cat=ev['cat']))
            if ev['cat'] != 'hle' and first_unimplemented is None:
                first_unimplemented = dict(symbol=ev['sym'], index=ev['i'],
                                           caller=ev['caller'], note=ev.get('note', ''),
                                           cat=ev['cat'])
            if first_unimplemented is None:
                before_unimplemented.append(dict(sym=ev['sym'], index=ev['i'],
                                                 caller=ev['caller'],
                                                 note=ev.get('note', ''), cat=ev['cat']))

        unseen = [dict(symbol=s, count=n, lib=self.lib_of.get(s),
                       category=self.category.get(s, 'default'))
                  for s, n in self.call_counts.most_common()
                  if self.category.get(s) in ('default', 'generic')]

        distinct_hit = []
        seen = set()
        for ev in self.calls:
            if ev['sym'] in seen:
                continue
            seen.add(ev['sym'])
            distinct_hit.append(dict(symbol=ev['sym'], first_index=ev['i'],
                                     count=self.call_counts[ev['sym']],
                                     caller=ev['caller'], note=ev.get('note', ''),
                                     lib=self.lib_of.get(ev['sym']),
                                     category=self.category.get(ev['sym'], 'default')))
        ctor_status = Counter(r['status'] for r in self.ctor_records)

        rep = dict(
            binary=self.path,
            binary_size=len(self.raw),
            entry=hexs(self.entry),
            entry_symbol=self.sym_for(self.entry),
            segments=[dict(name=s['name'], vmaddr=hexs(s['vmaddr']), vmsize=hexs(s['vmsize']),
                           filesize=s['filesize']) for s in self.m.segments],
            dylibs=self.m.dylibs,
            imports=dict(bind_slots=self.bind_count, unique_symbols=len(self.sym2thunk),
                         host_class_objects=len(self.host_thunks),
                         guest_classes=len(self.guest_class_order),
                         hit=len(self.call_counts),
                         never_hit=len(self.sym2thunk) - len(self.call_counts)),
            stop=dict(reason=self.stop_reason, pc=hexs(self.stop_pc), lr=hexs(self.stop_lr),
                      pc_symbol=self.sym_for(self.stop_pc), insn_count=self.insn_count,
                      exit_code=self.exit_code, fault=fault_json(),
                      internal_error=self.internal_error),
            mod_init=dict(total=self.ctor_total, invoked=self.ctor_invoked,
                          returned=self.ctor_returned,
                          status_counts=dict(ctor_status),
                          crashes=[dict(index=r['index'], addr=hexs(r['addr']),
                                        symbol=r['symbol'], detail=r.get('detail'),
                                        fault={k: (hexs(v) if k in ('addr', 'pc', 'lr', 'value') else v)
                                               for k, v in (r.get('fault') or {}).items()})
                                   for r in self.ctor_faults],
                          first_records=[dict(index=r['index'], addr=hexs(r['addr']),
                                              status=r['status'], symbol=r['symbol'])
                                         for r in self.ctor_records[:20]],
                          last_records=[dict(index=r['index'], addr=hexs(r['addr']),
                                             status=r['status'], symbol=r['symbol'])
                                        for r in self.ctor_records[-20:]]),
            calls=dict(total=sum(self.call_counts.values()),
                       distinct=len(self.call_counts), top=top,
                       before_first_unknown=before_unknown,
                       before_first_unimplemented=before_unimplemented,
                       first_unknown=first_unknown, first_unimplemented=first_unimplemented,
                       distinct_hit=distinct_hit,
                       ordered_first=[ev_json(e) for e in self.calls[:400]],
                       ordered_last=[ev_json(e) for e in self.calls[-80:]]),
            trace=[ev_json(e) for e in self.trace],
            missing_selectors=self.missing_selectors,
            objc=dict(enabled=self.args.objc,
                      msg_send_calls=self.call_counts.get('_objc_msgSend', 0),
                      super2_calls=self.call_counts.get('_objc_msgSendSuper2', 0),
                      stret_calls=self.call_counts.get('_objc_msgSend_stret', 0),
                      guest_imp_redirects=self.redirects,
                      guest_imp_returns=self.objc_returns,
                      max_depth=self.objc_depth_max,
                      host_messages=len(self.host_sends),
                      guest_classes_parsed=len(self.guest_class_order)),
            guest_classes=[dict(ptr=hexs(p), name=self.classes[p]['name'],
                                super=hexs(self.classes[p]['super']),
                                super_name=self.class_name_of(self.classes[p]['super'])
                                if self.classes[p]['super'] else 'nil',
                                methods=len(self.classes[p]['methods']),
                                meta=self.classes[p]['meta'])
                           for p in self.guest_class_order if p in self.classes],
            host_messages=[dict(message=f'{sign}[{cls} {sel}]', count=n)
                           for (sign, cls, sel), n in self.host_sends.most_common()],
            instantiated=[dict(cls=k, count=v) for k, v in self.instantiated.items()],
            needed_unimplemented=unseen[:120],
            file_probes=[dict(op=op, path=p, mode=m) for op, p, m in self.file_probes],
            elapsed_s=round(time.monotonic() - self.t0, 3),
        )
        return rep

    def write_json(self, path):
        rep = self.report()
        d = os.path.dirname(os.path.abspath(path))
        if d:
            os.makedirs(d, exist_ok=True)
        with open(path, 'w', encoding='utf-8') as f:
            json.dump(rep, f, indent=1)
        self.log(f'[json] wrote {path}')


def build_arg_parser():
    p = argparse.ArgumentParser(description='Unicorn boot tracer for the iOS ARMv7 binary')
    p.add_argument('--binary', required=True, help='path to the Mach-O executable')
    p.add_argument('--max-insns', type=int, default=20000000,
                   help='instruction budget for the whole run (default 20000000)')
    p.add_argument('--trace-depth', type=int, default=200,
                   help='number of distinct import calls kept in the ordered trace (default 200)')
    p.add_argument('--json', default=None, help='write the machine-readable report here')
    p.add_argument('--no-objc', dest='objc', action='store_false', default=True,
                   help='disable Objective-C dispatch (treat _objc_msgSend as a stub)')
    p.add_argument('--timeout', type=float, default=None,
                   help='wall-clock timeout in seconds (checked at import/sentinel hooks)')
    p.add_argument('--mod-init', dest='mod_init', action='store_true', default=True,
                   help='run __mod_init_func constructors before the entry point (default)')
    p.add_argument('--no-mod-init', dest='mod_init', action='store_false',
                   help='skip __mod_init_func constructors')
    p.add_argument('--no-guest-imp', dest='no_guest_imp', action='store_true', default=False,
                   help='do not call guest ObjC IMPs; just log and return 0')
    p.add_argument('--quiet-host', dest='quiet_host', action='store_true', default=False,
                   help='do not log every host-class message')
    p.add_argument('--log', default='work/boot_trace.log',
                   help='raw trace log path (default work/boot_trace.log, empty to disable)')
    p.add_argument('--max-log-calls', type=int, default=200000,
                   help='stop writing per-call lines after this many calls')
    return p


def main(argv=None):
    args = build_arg_parser().parse_args(argv)
    if not os.path.exists(args.binary):
        print(f'error: binary not found: {args.binary}', file=sys.stderr)
        return 2
    t = BootTracer(args.binary, args)
    try:
        t.run()
    except Exception:
        t.internal_error = traceback.format_exc()
        print('[fatal] tracer crashed:\n' + t.internal_error, file=sys.stderr)
        t.stop_reason = EXIT_REASON_INTERNAL
        try:
            t.stop_pc = t.uc.reg_read(UC_ARM_REG_PC) if t.uc else 0
            t.stop_lr = t.uc.reg_read(UC_ARM_REG_LR) if t.uc else 0
        except Exception:
            pass
        t.flush()
        if args.json:
            try:
                t.write_json(args.json)
            except Exception:
                print('[fatal] could not write json:\n' + traceback.format_exc(), file=sys.stderr)
        return 1
    if args.json:
        t.write_json(args.json)
    return 0


if __name__ == '__main__':
    sys.exit(main())
