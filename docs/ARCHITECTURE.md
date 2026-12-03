# Architecture

## 1. Guest address space

One host allocation (default 512 MiB, configurable) backs the entire 32-bit
guest address space, so a guest pointer is just `arena + addr`:

| Range | Use |
|---|---|
| `0x00001000-0x00600000` | Mach-O image, mapped at its **linked** addresses |
| `0x01000000-0x1FEF0000` | guest heap (size-class allocator) |
| `0x1FEF0000-0x20000000` | guest stack (grows down) |
| `0x60000000-0x6007FFFF` | HLE import thunks (4 bytes each) |
| `0x60100000-0x601FFFFF` | host→guest call return sentinels |

Because the image is loaded where it was linked, **no relocation is needed**.
iOS applications are non-PIE (`MH_EXECUTE` without `MH_PIE`): the linker already
resolved literal pools, switch tables, vtables and RTTI to absolute addresses.
The only runtime fixups are the dyld bind slots.

`GuestMem` also carries the guest heap: a segregated-fit allocator with
boundary tags (pointer returned is header+8). The free-list links are stored as
`offset + 1` so that the block at offset 0 is not mistaken for the end-of-list
marker (a real bug this project hit).

## 2. Mach-O loading and binding

`macho_load()`:

1. Reads the file, selects the ARM slice of a fat binary (prefers armv7).
2. Maps `__TEXT`/`__DATA` at their `vmaddr`, skipping `__LINKEDIT` and
   `__PAGEZERO` (which is still recorded in the segment array — bind opcodes
   index segments by header order, `__PAGEZERO` included).
3. Parses `LC_DYLD_INFO_ONLY` and replays `bind`, `weak_bind` and `lazy_bind`
   opcode streams. For each `(segment, offset, symbol)` it writes
   `hle_resolve(symbol)` into the slot. This covers `__nl_symbol_ptr`,
   `__lazy_symbol_ptr`, ObjC superclass fields and every vtable that references
   an imported C++ symbol (6 718 slots for this game).
4. Records `__mod_init_func` (518 entries) and the absolute entry point from
   `LC_UNIXTHREAD`.

`hle_resolve()` handles three kinds of symbols: code (`hle_register`), data
(`hle_register_data`), and Objective-C class references
(`_OBJC_CLASS_$_Name`, `_OBJC_METACLASS_$_Name`), which are created on demand by
the ObjC runtime. Unknown symbols get an "unimplemented" thunk that logs its
first call and returns 0, so the guest never crashes on a missing import.

## 3. CPU interpreter

`Cpu` holds `r[16]`, CPSR, 32 VFP doubles and FPSCR. `cpu_run()` loops:

```
pc = r15
if pc in thunk space      -> hle_invoke(cpu, pc); pc = lr; continue
if pc == return sentinel  -> return
decode/execute one instruction (ARM or Thumb), bump counters
```

* **ARM**: data processing (immediate/register shifts), multiply/long multiply,
  loads/stores (immediate/register, halfword, signed byte/half, doubleword),
  LDM/STM, branches, BLX, MRS/MSR, CLZ, REV*, extend, bitfield, saturate,
  SMULxy/SMLAxy, SWP, MOVW/MOVT, media ops.
* **Thumb**: Thumb-1 complete; Thumb-2 subset needed by the compiler-generated
  initialisers (BL/BLX, B.W/Bcc.W, MOVW/MOVT, modified-immediate DP, LDM/STM,
  load/store single, VFP push/pop, IT blocks).
* **VFP**: VLDR/VSTR/VLDM/VSTM, VMOV (immediate/register/core), VADD/VSUB/VMUL/
  VNMUL/VDIV/VMLA/VMLS/VNMLA/VNMLS, VABS/VNEG/VSQRT, VCMP/VCMPE, VCVT (all
  float/int directions), VMRS/VMSR (FPSCR ↔ APSR for float comparisons).
* **NEON**: the binary uses exactly `vadd.f32`, `vsub.f32`, `vmul.f32` on
  D registers (two lanes) — implemented lane-wise.

**Function calls across the boundary.** `cpu_call(fn, nargs, args)` pushes stack
arguments, sets `lr` to a unique sentinel per depth, runs until that sentinel and
restores the register file (only `r0` survives as the result). The interpreter's
HLE dispatcher uses it for every host→guest call. `objc_msgSend` instead *tail
calls*: it sets `pc` to the IMP and lets the method return to the original
caller, preserving the AAPCS argument frame exactly (this matters for
`objc_msgSend_stret`, where r0 is a hidden struct-return buffer).

**Thumb hooks.** `hle_hook(addr, fn, name)` installs a native replacement for a
guest function. `thumb_step` consults the hook table first. This project hooks
all 179 Thumb functions (Gameloft online SDK, sockets, `XP_API_*` helpers) —
which also implements the offline policy.

## 4. Objective-C runtime

Guest class metadata is the classic 32-bit ObjC 2.0 layout:

```
class_t   { isa, superclass, cache, vtable, data|flags }
class_ro_t{ flags, instanceStart, instanceSize, ivarLayout, name,
            baseMethods, baseProtocols, ivars, weakIvarLayout, baseProperties }
method_list_t { entsizeAndFlags, count, { name, types, imp } * count }
```

`objc_scan_image` reads `__objc_classlist`; `objc_register_class` creates the
same structures for native classes so guest code can message them uniformly.
Dispatch walks the superclass chain, consulting native method tables for host
classes and the guest's method lists for game classes, with a 4096-entry cache.
Selector strings are guest C strings, so selector comparison is `strcmp` and
`@selector(x)` needs no interning.

Native objects start with `{isa, refcount, flags}`. Reference counting uses a
side table (guest objects allocated by `+alloc` are tracked there too), and
autorelease pools are a stack of object arrays drained by `-drain`.

**Layout rule**: the game subclasses `UIView` (`EAGLView`) with
`instanceStart = 0x24`, so the native `HostView` payload is capped at 32 bytes
and all extra state (alpha, background, subviews, superview) lives in a C side
table. `UIViewController` subclasses start at 0x77, so its native payload is
16 bytes.

## 5. UIKit and the run loop

`UIApplicationMain` creates the UIApplication singleton and **emulates the main
window nib** (the real nib is a 1.2 KB `NIBArchive` containing exactly a
UIWindow, an EAGLView and the app delegate, wired through `window` and `glView`
outlets). It then calls `-[delegate applicationDidFinishLaunching:]`
synchronously (`objc_call`), and enters the run loop: fire due NSTimers, poll
player input, sleep 1 ms. Frame presentation happens inside the guest's
`-[EAGLView drawView:]` when it calls `-[EAGLContext presentRenderbuffer:]`,
which forwards to `swgl_present()`.

`NSTimer` objects store target/selector/interval; firing them invokes the guest
target synchronously, which is how the game's frame loop runs.

## 6. Graphics

There is no usable GPU driver from stock homebrew, so `swgl_*` is a complete
software implementation of fixed-function GLES 1.1: matrix stacks, lighting
(8 lights, materials, attenuation, two-sided), fog, texture environment
(modulate/replace/decal/blend/add), alpha test, blending, depth/stencil,
culling, scissor, vertex arrays and VBOs, texture formats incl. PVRTC 4/2 bpp,
OES framebuffer/renderbuffer objects (render-to-texture), `glReadPixels` and
`glCopyTexImage2D`. It rasterises into an RGBA8888 buffer which the platform
layer scales/rotates to the screen.

## 7. Audio

`openal.c` implements the 25 imported OpenAL entry points over a software
mixer: buffers are guest pointers to PCM (mono/stereo 16-bit), sources stream
them sample-by-sample into a 48 kHz stereo S16 stream and push it to
`audout`/WAV. The game decodes its own ADPCM.

## 8. Darwin C++ ABI

Darwin libstdc++ 4.2 uses **copy-on-write `std::string`** and 32-bit pointers:

```
_string { char *data }                       // one pointer!
rep header before data: { length, capacity, refcount }
```

`cxx.c` reimplements the 27 imported string methods (`_M_mutate`,
`_M_leak_hard`, append/assign/insert/resize/compare/find/substr), the
`_List_node_base` splice operations, and the red-black tree helpers with the
classic 16-byte node layout and the header sentinel. It also provides
`__divdi3`-family helpers, typeinfo vtables, guard variables and SjLj
register/unregister stubs.

## 9. ABI notes that bite

* **softfp**: floats are passed in integer registers as raw bits; `printf` with
  `%f` must read a double from two 4-byte words, 8-byte aligned.
* **`struct` returns**: AAPCS returns small structs in r0-r3 and large ones via
  a hidden pointer in r0 (`objc_msgSend_stret`). `CGRect` (16 bytes) is
  returned in r0-r3 as floats.
* **r9 is a temporary** in iOS ARM code (`-ffixed-r9` on the native side);
  the interpreter simply models it as a normal register, which is safe because
  no native code runs with a host r9 assumption.
* **stack alignment**: guest code assumes 4-byte alignment; host→guest calls
  align to 8 and never assume more.

## 10. Platform layer

`platform.h` is the only OS-dependent surface: init, path translation
(`plat_path` maps bundle-relative/Documents paths to SD or host paths), console
logging, time, presentation, audio, input. Two backends ship: `platform_nx.c`
(libnx: framebuffer blit, audout, pad/touch, SD paths) and `platform_posix.c` /
`platform_host.c` (headless: PPM frames, WAV audio) for development.
