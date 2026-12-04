---
name: iosruntime-nx
description: Run and port 32-bit iOS (ARMv7) games on Nintendo Switch. Use when porting an iOS .ipa/.app to Switch homebrew, when executing an iOS Mach-O binary on AArch64, or when building/extending the native HLE layer that replaces Foundation, UIKit, OpenGL ES, OpenAL, libobjc, libstdc++ and libSystem.
---

# iOSRuntime_nx — running iOS games on the Nintendo Switch

This skill packages a complete runtime layer that executes a **32-bit iOS
application binary** (ARMv7 Mach-O, non-PIE) on the **Nintendo Switch**, plus the
methodology used to port *Zombie Infection 1.0.0* (Gameloft) with it.

The runtime is not an emulator of a device: it is a *process loader + CPU
interpreter + framework HLE*. It maps the original executable at the addresses
it was linked at, decodes ARMv7/VFP instructions, and replaces every imported
Apple framework function with a native implementation on top of libnx.

```
 iOS .app (ARMv7 Mach-O)                    Nintendo Switch (AArch64)
 ┌───────────────────────┐                  ┌───────────────────────────┐
 │ ZombieInfection       │  macho.c         │ ARMv7 interpreter (cpu_*) │
 │ data.pack / *.pak     │───────────────►  │ HLE thunks (hle.c)        │
 │ Info.plist / nib      │                  │ objc.c + fnd/uikit/cg     │
 └───────────────────────┘                  │ swgl (software GLES1)     │
                                            │ openal (mixer) + libnx    │
                                            └───────────────────────────┘
```

## When to use this skill

- Porting a 32-bit iOS game to Switch without source code.
- Running an iOS Mach-O binary headlessly on a host PC for analysis.
- Extending the native implementations of Foundation/UIKit/GLES for a new game.

Do **not** use it for 64-bit (arm64) iOS binaries, for ARMv7 code that relies on
iOS kernel APIs (Mach traps, IOKit), or for DRM-encrypted (`cryptid != 0`)
executables, which cannot be executed at all.

## Non-negotiable facts (each one cost a debugging session)

1. **The Switch cannot run AArch32.** EL0 is AArch64-only, so the guest CPU must
   be interpreted (or JIT-compiled). This runtime interprets ARMv7-A + VFPv3 +
   the NEON subset the binary uses.
2. **iOS apps are non-PIE.** `LC_UNIXTHREAD` points at an absolute entry point
   and the linker has already resolved every internal reference. Load each
   `__TEXT`/`__DATA` segment at its **linked vmaddr** and no relocation is
   needed: literal pools, jump tables, vtables and RTTI stay valid.
3. **Only the dyld bind slots need fixing.** Decode `LC_DYLD_INFO_ONLY`
   `bind`/`weak_bind`/`lazy_bind` opcodes and write a thunk address into every
   slot. The bind opcode **segment index includes `__PAGEZERO`** — keep it in
   the segment array or every bind lands in the wrong segment (this produced
   thousands of "valid-looking" writes into `__LINKEDIT`).
4. **`objc_msgSend` must be a tail call.** Resolve the IMP and set PC to it,
   leaving the argument registers and stack frame untouched. A nested
   `cpu_call` would work but is slower and breaks `_stret` conventions.
   Conversely, **host code must never use `objc_msgSend`**: use `objc_call`,
   which runs the guest method synchronously. Mixing the two makes
   `UIApplicationMain` return before the app delegate has run.
5. **Guest pointers are 32-bit.** Back the whole guest address space with one
   host arena (`g2h()` is one add). Native objects must live in guest memory.
6. **Respect guest instance layout.** Subclasses of `UIView` in the game start
   their ivars at `instanceStart` (0x24 for `EAGLView`). Native `UIView` state
   must not exceed that: keep host payloads small and put extra state in a side
   table.
7. **Thumb code is usually the platform layer.** In this game all 179 Thumb
   functions are the Gameloft online SDK, sockets, `XP_API_*` helpers and C++
   static initialisers. Replacing them by symbol name (`hle_hook`) both avoids
   a full Thumb-2 decoder and disables online features by design. The
   interpreter still implements Thumb-1 and a useful Thumb-2 subset.
8. **SjLj C++ exceptions cannot unwind through the interpreter.** Register /
   Unregister are no-ops on the normal path; a real throw must either be made
   non-fatal (current behaviour) or implemented by walking the registered
   `SjLj_Function_Context` chain and resuming at the landing pad.
9. **Do not trust the guest blindly.** Trap writes into `__TEXT`, bounds-check
   every guest pointer passed to native code, and keep a PC/HLE-call ring
   buffer to make faults diagnosable.

## Workflow

1. **Analyze** the `.ipa` (a ZIP):
   `python tools/macho_report.py Payload/X.app/X` prints architecture,
   segments, sections, dylib list, bind slots, imports, symbol/Thumb stats.
   `tools/ipa_extract.py` unpacks it. Check `LC_ENCRYPTION_INFO.cryptid == 0`
   and that the slices include ARM (`cputype 12`).
2. **Stage** the `.app` on the SD card:
   `sdmc:/switch/<game>_nx/app/<Name>.app/*` plus writable `saves/`, `logs/`.
3. **Configure** an `IosrtConfig` (app dir, data dir, executable path, arena
   size, presentation size) and call `iosrt_run()`.
4. **Boot loop**: build the host target (`tools/build_host_dev.ps1`), run it,
   read the log, fix the next missing import/selector, repeat. The host harness
   is the fastest way to iterate; the Switch build only differs in the platform
   backend.
5. **Port-specific glue** lives in `game/<name>/`: the native replacement of
   the guest's platform functions (`platform_hooks.c`), patches, and the
   `main_nx.c` entry.
6. **Build** `tools/build_nx.ps1` → `build_nx/<game>.nro`, validate the header
   with `tests/check_nro.py`, copy to `sdmc:/switch/<game>_nx/`.

## What is implemented (reusable runtime)

| Module | Contents |
|---|---|
| `macho.c` | 32-bit ARM Mach-O loader, fat slice selection, segment mapping, dyld bind decoding, symbol lookup |
| `cpu_arm.c` / `cpu_thumb.c` / `cpu_vfp.c` | ARMv7-A, Thumb-1 + Thumb-2 subset, VFPv3, NEON vadd/vsub/vmul.f32 |
| `mem.c` | 32-bit guest arena + TLSF-style guest heap |
| `hle.c` | import registry, thunks, hooks, call history |
| `objc.c` | ObjC 2.0 metadata, dispatch cache, native classes, reference counting, autorelease pools |
| `fnd.c` | NSString/NSArray/NSDictionary/NSData/NSNumber/NSDate/NSURL/NSBundle/NSFileManager/NSTimer/NSNotificationCenter/NSUserDefaults + CoreFoundation subset |
| `uikit.c` | UIApplicationMain, nib emulation, UIView/UIWindow/UIApplication/UIViewController/UIScreen/UIDevice/UIColor/UIFont/UIImage/controls, EAGLContext/CAEAGLLayer, run loop |
| `cg.c` | CoreGraphics bitmap contexts/images/affine transforms |
| `swgl_*.c` | complete software OpenGL ES 1.1 (fixed pipeline, lighting, textures incl. PVRTC, FBOs, readpixels) |
| `openal.c` | OpenAL 1.1 + software mixer → platform audio |
| `libc.c` | Darwin libSystem: malloc/stdio/printf (`%@`, softfp varargs)/strings/file IO/stat/dirs/time/math/sockets(refused)/MD5 |
| `cxx.c` | Darwin libstdc++ COW `std::string`, `std::list` nodes, red-black tree helpers, divdi3, guards, RTTI data |
| `platform_nx.c` | libnx framebuffer blit, audout, pad + touchscreen, SD paths, logs |
| `platform_host.c` / `platform_posix.c` | headless Windows/POSIX backends: PPM frames, WAV audio |

## Reference port: Zombie Infection (Gameloft, iOS 1.0.0)

- Binary: thin ARMv7, non-PIE, `cryptid 0`, 9.3 MB, 14 dylibs, **528 unique
  imports**, 518 `__mod_init_func` constructors, 28 Objective-C classes.
- 96 native classes registered, 104 GL entry points, 179 Thumb functions
  replaced.
- Boot status and remaining work: `docs/STATUS.md`.
- The PS Vita port that inspired the architecture:
  <https://github.com/MetalSyntax/Zombie-Infection-vita>.

## Repository layout

```
SKILL.md                 this skill
README.md                project overview
docs/ARCHITECTURE.md     how the runtime works, ABI notes
docs/STATUS.md           exact boot status / TODO
docs/PORTING_GUIDE.md    step-by-step porting recipe
docs/boot-trace.md       Unicorn prototype findings (boot sequence)
docs/build.md            host + Switch build system
iosruntime/include/      public headers
iosruntime/src/          runtime implementation
game/<name>/             per-game glue (the reference port lives in
                         https://github.com/mzy1996/zombieInfection_nx)
tools/                   analyzer, boot tracer, build scripts
tests/                   smoke tests + NRO validator
cmake/ CMakeLists*.txt   host and Switch builds
```
