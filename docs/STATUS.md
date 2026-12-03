# Boot status

Runtime + skill: <https://github.com/mzy1996/iOSRuntime_nx_Skill>

Artifacts in this workspace: `build_nx/zombieinfection.nro`, `build_host_dev/zombie.exe`.


Sampled from the host runtime (`build_host_dev\zombie.exe`) on the real
`Zombie Infection HD 1.0.0` binary (thin ARMv7, decrypted).

## What works

```
[mem]     guest arena 512 MiB, heap 0x01000000-0x1fef0000
[objc]    68 native classes registered
[libc]    132 libSystem imports registered
[cxx]     C++ runtime registered (104 symbols, COW strings, rb-tree, list)
[al]      OpenAL mixer registered
[macho]   518 constructors, 6718 bind slots / 528 unique symbols, image 0x1000-0x8e8000
[objc]    28 game classes parsed from __objc_classlist
[game]    179 Thumb functions replaced by native implementations
[runtime] 518/518 constructors executed (0 failed)
[runtime] entry 0x260dc (crt1 start) reached
[uikit]   UIApplicationMain → nib emulated (window + EAGLView + app delegate)
[uikit]   -[ZombieInfectionAppDelegate applicationDidFinishLaunching:] executed
[uikit]   run loop pumping timers/input for the configured frame budget
```

Measured: ~80 ms from process start to the application delegate on the host.

## Known blocker

`applicationDidFinishLaunching:` initialises the engine and then hits a C++
exception (SjLj). The runtime cannot unwind through the interpreter yet:

```
[cxx] unwinding through _Unwind_SjLj_Resume at lr=000287bc -- continuing
[cxx] std::unexpected() called from __cxa_call_unexpected -- continuing
[cpu] pc out of range: ... (state corrupted by the failed unwind)
```

iOS ARMv7 C++ code uses **setjmp/longjmp (SjLj) exceptions**. `__cxa_throw`
lives in the binary and walks the `SjLj_Function_Context` chain registered by
`_Unwind_SjLj_Register`; the landing pad is reached by `__builtin_longjmp` into
the context's jmpbuf. Our `_Unwind_SjLj_Resume` handler currently returns
instead of transferring control, so the throw site continues with corrupted
stack state.

To fix: implement `_Unwind_SjLj_Resume` as a real unwind — walk the registered
contexts (`h_sjlj_register` can record them), invoke `__gxx_personality_sj0`
for the search phase, then load `{r4-r11, sp, pc}` from the selected context's
jmpbuf and continue execution at the landing pad. This is the single highest
value next step.

Secondary items observed on the path:

* `-[UIApplication setStatusBarOrientation:animated:]` and a handful of other
  UIKit selectors had to be added as no-ops (already done).
* `free()` was called with a pointer that looks like string data (`"load"`)
  while the exception state was corrupted; after fixing unwinding, re-check
  whether the COW `std::string` refcount path in `cxx.c` is involved.
* The app's own `__cxa_atexit` callbacks registered during construction are
  stored but never run (the process exits through `hle_exit`).

## What has not been exercised yet

* GLES rendering by the game itself (the software renderer passes its own
  test suite: lit textured cube, FBO round-trip, PVRTC, blending).
* OpenAL streaming by the engine.
* Save files (`Documents/` redirection is implemented in the platform layer).
* Video cutscenes (MPMoviePlayer is a stub that finishes immediately).
* Physical input mapping to the game's touch HUD.

## Verified build artifacts

| Artifact | Size | Validation |
|---|---|---|
| `build_nx/zombieinfection.nro` (deploy to `sdmc:/switch/zombieinfection_nx/`) | 619 603 B | `tests/check_nro.py`: NRO0 magic, 3 segments, ASET, NACP "Zombie Infection" |
| `build_nx/smoke.nro` | 246 867 B | platform smoke test |
| `build_host_dev/zombie.exe` | — | boots the guest as described above |
