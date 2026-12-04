# iOSRuntime_nx

**A runtime that runs 32-bit iOS games on the Nintendo Switch.**
Reference port: *Zombie Infection* (Gameloft, iOS 1.0.0).

The Nintendo Switch CPU (Cortex-A57) only executes AArch64 at EL0, so a 32-bit
ARMv7 iOS application cannot be run natively. This project loads the original
iOS Mach-O executable into a 32-bit guest address space, interprets its ARMv7
code, and replaces every Apple framework the game imports with a native
implementation built on libnx:

* Mach-O loader (no rebasing: iOS apps are non-PIE and we load at their linked
  addresses; only the dyld bind slots are filled with HLE thunks),
* ARMv7-A + VFPv3 + NEON interpreter,
* Objective-C 2.0 runtime with native Foundation/UIKit classes,
* a complete software OpenGL ES 1.1 renderer (the guest renders at 320×480;
  frames are scaled to the Switch's 1280×720 framebuffer),
* OpenAL + software mixer, Darwin libSystem, Darwin libstdc++ (COW strings,
  red-black trees, lists), CoreGraphics, MediaPlayer stubs,
* SD-card asset loading, saves, logs.

**Runtime + skill: <https://github.com/mzy1996/iOSRuntime_nx_Skill>**
**Reference port (game layer): <https://github.com/mzy1996/zombieInfection_nx>**

The game-specific layer lives in its own repository; this one is the reusable
runtime. To build the reference port, clone
<https://github.com/mzy1996/zombieInfection_nx> and copy its
`game/zombieinfection/` into this tree (see that repository's README).

## Status

| Area | State |
|---|---|
| Mach-O loading, 518 C++ constructors | ✅ all run |
| ObjC runtime, native classes, dispatch | ✅ 96 classes, 0 unresolved on the boot path |
| `UIApplicationMain`, nib emulation, run loop | ✅ app delegate executes |
| Graphics (software GLES1) | ✅ implemented + tested standalone (104 entry points) |
| Audio (OpenAL mixer) | ✅ implemented, not yet exercised by the game |
| Switch `.nro` build | ✅ `build_nx/zombieinfection.nro` (573 KiB, validated header) |
| Reaching the first rendered game frame | 🟡 blocked by C++ SjLj exception unwinding (see `docs/STATUS.md`) |

The runtime is honest about being a work in progress: it boots the real binary,
runs its constructors, launches the application object, executes the app
delegate and pumps the run loop — but the game's configuration code throws a
C++ exception that cannot yet unwind through the interpreter, so the first
gameplay frame has not been reached.

## Building

### Switch

```powershell
# devkitPro (devkitA64 + libnx) is required; set DEVKITPRO
.\tools\build_nx.ps1            # -> build_nx\zombieinfection.nro
.\tools\build_nx.ps1 -Smoke     # platform smoke test only
python tests/check_nro.py build_nx/zombieinfection.nro   # header validation
```

Deploy:

```
sdmc:/switch/zombieinfection_nx/zombieinfection.nro
sdmc:/switch/zombieinfection_nx/app/ZombieInfectioniPadUS.app/   <- from the IPA
sdmc:/switch/zombieinfection_nx/logs/log.txt                     <- created on first boot
```

The runtime streams its log to `logs/log.txt` while it runs (and to the console
when built with `-Debug`), so even a crash or a hang leaves a usable log.

### Host (headless, for development)

```powershell
.\tools\build_host_dev.ps1      # -> build_host_dev\zombie.exe (MSYS gcc)
$env:ZI_APP_DIR = "work\app\Payload\ZombieInfectioniPadUS.app"
$env:ZI_DATA    = "work\hostdata"
$env:ZI_INSNS   = "50000000"    # instruction cap
.\build_host_dev\zombie.exe
```

Frames are dumped as PPM and audio as WAV under `ZI_DATA`. The host build uses
the same runtime sources as the Switch build; only `platform_posix.c` differs.

## Documentation

* [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) — how the runtime works and why.
* [`docs/STATUS.md`](docs/STATUS.md) — exact boot status and remaining work.
* [`docs/boot-trace.md`](docs/boot-trace.md) — the Unicorn prototype used to
  discover the boot sequence.
* [`docs/build.md`](docs/build.md) — build system details.
* [`SKILL.md`](SKILL.md) — the reusable skill for porting other iOS games.

## Legal

This repository contains **no game code, binaries or assets**. It is a loader
and compatibility layer; you must provide your own legally obtained, decrypted
iOS application. *Zombie Infection* is a trademark of Gameloft; this project is
unofficial and not affiliated with or endorsed by Gameloft.

Runtime code: MIT (see `LICENSE`).
