# Boot status

## Verified on Nintendo Switch hardware (log: 412 KB)

The runtime starts on real hardware (handheld, 448 MB arena, 1280x720 output):

```
[iOSRuntime_nx Switch backend 1.0.0]
app root  : sdmc:/switch/zombieinfection_nx/app/ZombieInfectioniPadUS.app/
guest     : 320x480, arena 448 MB
heap      : 256 MB probe allocation succeeded
macho     : 518 constructors, 6718 bind slots / 548 unique symbols
objc      : 28 classes from the image (96 known total)
game      : 179 Thumb functions replaced by native implementations
runtime   : constructors done (0 failed)
runtime   : entering guest entry point 000260dc
uikit     : UIApplicationMain -> nib emulated -> applicationDidFinishLaunching: sent
```

## Fixed after the hardware log: two decoder/runtime bugs

1. **MOVW/MOVT decoded as extra load/store.** `0xE30F1FFF` (`movw r1,#0xffff`)
   has the low-byte pattern of an extra load/store (`1xx1`), and the decode
   order tested that pattern before the instruction class. Every `MOVW` in the
   constructors was executed as `STRH` with garbage registers, which is exactly
   what produced the `invalid write at b000ff5c` and `WRITE INTO __TEXT` lines
   and the cascade that corrupted literal pools. Fixed by requiring
   `bits 27:25 == 000` for that decode branch.
2. **Tail-called `objc_msgSend` clobbered `self`.** After redirecting execution
   into a guest method, the HLE dispatcher still wrote the handler's return
   value into `r0`; every guest method therefore started with `self = NULL`.
   Fixed by leaving the register file untouched when the handler redirects.

Result on the host after both fixes: 518 constructors complete in ~320 ms with
**zero faults**, `applicationDidFinishLaunching:` runs to completion, the
EAGLView animation `NSTimer` is created with the correct target and
`-[EAGLView drawView:]` is invoked.

## Also fixed in the same pass

* The nib emulation now sends `-initWithCoder:` to the EAGLView (UIKit does this
  when loading the nib); the guest creates its GL context and framebuffer there.
* `+[NSDictionary dictionaryWithObjectsAndKeys:]` implemented (the view uses it
  to set the CAEAGLLayer drawable properties).

## Interpreter completeness fixes (found while booting the engine)

Once `drawView:` ran, each new failure was a decoder gap. Fixed:

* **Extra load/store I-bit polarity was inverted.** `I == 1` selects the
  *immediate* offset form, not the register form. `ldrsb r3,[r5]` was executed
  as `ldrsb r3,[r5,r0]` (r0 = `this`), producing reads far outside the arena.
  This was the last "wild pointer" generator.
* `vmov s<2n>, Rt` / `vmov Rt, s<2n>` (core <-> single-precision move).
* `vmov.f32 s, #imm` was only accepted for imm8 == 0 (bits 7:4 must be 0000,
  the high nibble is part of the immediate).
* `vcvt.{f32,f64}.{u32,u64}` use opc3 == 0100 (unsigned) as well as 1100.
* `sxtab/sxtah/uxtab/uxtah` (extend-and-add).
* `vmov dN, rX, rY` / `vmov rX, rY, dN` (two core registers <-> doubleword);
  it shares the 1100 encoding space with VSTM/VLDM and was executed as one of
  them, writing to a garbage address (the `0x40656c` fault in the GL driver).
* The software GL entry points were never registered with the import registry
  (`swgl_imports()` was unused), so every `gl*` call was an unimplemented thunk.
  The runtime now registers all 104 of them at start-up.
* `rand()/srand()` now implement Darwin's FreeBSD LCG instead of forwarding to
  the host C library (different sequence, breaks deterministic data tables).

## Route A result: static decode census

`ZI_VALIDATE=1` runs every 4-byte word of `__text` through the decoder in a
sandbox and reports the encodings we reject. First run: **2350 rejects**;
grouped they were:

| encoding | occurrences | state |
|---|---|---|
| `vcvt.u32.f32` / `vcvt.u32.f64` (opc2 0xC = unsigned float->int) | 814 | implemented |
| `uxtb16` / `sxtb16` | 12 | implemented |
| data words in literal pools (`svc #0xcdab89` = MD5 constant, `cdp2`, `ldc2`, `rfe`) | ~1500 | false positives |
| `vst4`/`vld1`-looking words with `[pc]` base | ~15 | data |

After the fixes the census reports 1524 rejects and the remaining ones are the
literal-pool false positives. The pack-parsing crash did **not** change, so that
failure is a semantic divergence, not a missing instruction.

## Key evidence about the archive

* `CZipReader::scanLocalHeader` embeds the constant `50 4B 03 04` ("PK\x03\x04"),
  so the engine really does expect a ZIP.
* Neither `data.pack` (iPad, 61,310,881 B) nor the Vita/iPhone one
  (58,853,960 B) contains any ZIP structure; both start with `71 0b 3a 2b`.
* Renaming `data.pack` away changes the failure: the engine then runs 398,860
  instructions and stops elsewhere, so the archive is on the critical path.

Conclusion: the shipped archive is an encrypted container that the game decrypts
before the ZIP reader sees it, and our runtime is mis-executing that decryption
(or the decrypted buffer is landing in the wrong place).

## Experiments on the archive (route A continued)

* `ZI_WATCH_PK=1` scans guest memory for `PK\x03\x04` while the game runs: **0
  hits**, so the game never decrypts the archive into memory.
* `CZipReader` embeds the constant `50 4B 03 04`; it reads 30 bytes from
  `data.pack` and compares them with that signature.
* Feeding a **valid ZIP** in place of `data.pack` removes the crash entirely:
  the engine runs 1,463,342 instructions, dispatches 1,353 ObjC messages, calls
  15,589 imports and presents **167 frames** (320x480 PPM, solid black because
  the assets are missing). The engine side is therefore stable.
* With the real archive the crash happens in irrlicht's non-ZIP failure path
  (it destroys uninitialised `core::stringc` members).

Conclusion: the engine opens `data.pack` with a ZIP reader and expects a ZIP.
Both available archives (iPad 61,310,881 B and iPhone 58,853,960 B) start with
`71 0b 3a 2b 3e 76 61 73` and contain no ZIP structure, so they are encrypted or
repacked containers. A plain ZIP replacement proves the runtime is fine; the
remaining dependency is a clean `data.pack`.

## Engine verified without the archive

With `data.pack` replaced by a valid (dummy) ZIP, or removed entirely, the
engine now runs to the end of the frame budget with no faults:

| scenario | instructions | GL calls | frames |
|---|---|---|---|
| real (encrypted) data.pack | 500,139 then crash | 0 | 0 |
| dummy ZIP as data.pack | 1,463,342 | 94 (30 functions) | 167 |
| data.pack removed | 598,984 | 94 (30 functions) | 32 |

The GL calls include `glViewport`, `glClear`, `glClearColor`, `glMatrixMode`,
`glLoadMatrixf`, `glBindFramebufferOES`, `glBindRenderbufferOES`,
`glActiveTexture`, `glMaterialfv`, `glLightModelfv` - the fixed-function
pipeline is being driven correctly by the guest. No draw calls happen because
there is no geometry: the engine opens **only `data.pack`** (one `fopen` in the
whole run), so every asset comes from it.

The archive's magic `0x2b3a0b71` does not appear anywhere in the executable, so
the game does not know that container format at all - it expects a ZIP. The
copy shipped in this IPA has been replaced or encrypted by a repacker.

## How the Vita port handles the archive

The Vita port does **not** decode `data.pack`: its CPU executes the original
ARM and Thumb code natively, so the game's own reader parses the container. The
only fix their documentation mentions is emulating `chdir`/`getcwd` so that
Irrlicht's `changeWorkingDirectoryTo(bundle)` and the relative
`addPakFileArchive("data.pack")` resolve. Their `source/` contains no
decompression or decryption code at all.

Consequence for this port: the archive is readable by the game, so the crash is
an interpreter-fidelity problem in the reader path, not a missing format or key.

Checks done:

* The 179 hooked Thumb functions were replaced by `return 0` stubs. Tracing
  shows only one of them is called during boot (a static initialiser), so they
  are not involved in the crash.
* Only the online/network layer is stubbed now (27 functions); the other 152
  Thumb functions are executed by the Thumb interpreter, like on the Vita.
* The two archives share their first bytes and long byte runs (XOR analysis),
  i.e. they use the same container layout with a positional stream cipher.

## Differential testing against Unicorn

`ZI_STEP_TRACE=lo:hi:path` records every executed instruction in a code window
with its register state before/after, plus a snapshot of the image, heap and
stack (`path.mem`). `tools/diff_trace.py` replays each instruction on Unicorn
(reference ARM implementation) and reports the first instruction whose result
differs.

Current result on the archive reader window (`0x30e000..0x312000`): the first
42 instructions match exactly; the first divergence is an instruction that reads
memory written by an HLE call (`malloc`/`memset`/`fread`), whose effects Unicorn
cannot replay because the import handlers are native code.

Next step for this tool: implement the handful of imports the reader uses
(`fopen`, `fread`, `fseek`, `ftell`, `malloc`, `free`, `memset`, `strlen`) as
Python stubs in the harness so that the whole function can be replayed; the
first real mismatch then pinpoints the interpreter bug.

## SMULL/UMULL: the bug that broke the archive reader

`tools/diff_trace.py` (Unicorn differential) pinpointed it: `smull` is encoded
with bit 22 **set** (`0x0C...` in bits 27:20) and `umull` with it clear
(`0x08...`). The interpreter had the test inverted, so every signed 64-bit
multiply behaved as unsigned. That breaks the compiler's constant-division
sequences (`smull r2,r3,r1,#magic` + shifts) whenever the dividend is negative,
which is exactly what the archive reader does while walking its directory.

After the fix, on the real (encrypted-looking) `data.pack`:

| metric | before | after |
|---|---|---|
| pack reader | crash (free of garbage) | parses |
| instructions executed | 500,139 then crash | **32,383,902** |
| HLE calls | 1,945 | 332,079 |
| ObjC messages | 168 | 548 |
| rendered frames | 0 | 52 |

The game now runs its main loop and issues `glDrawElements`; the presented
frames are still black, which is the next thing to investigate (draw buffer vs
present buffer, or textures not decoding).

## Hardware run after the SMULL fix

The Switch log confirms the fix: constructors, `initWithCoder`, the animation
timer, then **8.6 seconds of continuous `drawView:` calls with no fault, no
out-of-heap free and no wild jump** (250 timer creations). Before the fix the
same binary died in the archive reader after ~0.5 s.

## Black screen: projection matrix is inf/NaN

With `ZI_TRACE_GL=1` the software renderer reports:

```
DrawElements mode=0004 count=6 type=1403 idx=0,1,2
tri eye : (1,1,0) (1,0,0) (0,1,0)        <- vertices are fine
tri clip: (nan,nan,nan,nan) x3           <- projection produced NaN
proj row0: -1.86e37 -inf -inf 1
```

The vertices and the modelview are correct (a 0..1 quad, i.e. the splash
screen); the projection matrix is garbage. It is computed in guest code and
loaded with `glLoadMatrixf(1feefbc0)` (a stack buffer), called from the GL
driver at `0x4052b4`.

Checks done:

* `ZI_SELFTEST=1` executes `vmul.f32 d7,d1,d2` / `vadd.f32 d7,d6,d7` on known
  inputs and gets `{8,15}` / `{9,16}` - the NEON two-lane arithmetic is correct.
* `ZI_NAN_WATCH=1` reports the first non-finite float register:
  `s8 = 0xFFFFFFF7` inside the projection setup at `0x4d0e4`, where the code
  does `vldr s8, [r1, #0x1c]` - the field holds the *integer* -9, not a float.
  So the projection parameters fed to the setup are corrupt, not the maths.

Next: find who writes that field (or which ABI/conversion produced an integer
in a float slot). The differential harness can be pointed at the camera setup
code once its entry point is known.

## Next blocker: the game data archive

The engine now initialises (Irrlicht device, file IO, zlib) and loads
`data.pack`, then dies in `irr::io::CZipReader::scanLocalHeader`: it frees three
garbage `core::stringc` buffers and finally jumps to a bogus address.

`data.pack` (61,310,881 bytes) contains **no ZIP structures at all** (no
`PK\x03\x04`, `PK\x01\x02` or `PK\x05\x06` anywhere in the file); its first
bytes are `71 0b 3a 2b`, so it is a proprietary container. On the PS Vita port
the same archive worked after emulating `chdir`, which suggests the game decrypts
it itself, and that our environment breaks the decryption (or the archive that
ships with this IPA differs from the one the Vita port used).

Next step: compare the archive with the Vita release, and if identical, trace
the game's own open/decrypt path (`CFileStream::Open`, `addPakFileArchive`) to
see which step produces the garbage.


`drawView:` is entered but the engine object it uses is not constructed:
`CSingletonManager::GetInstance()` returns a manager whose field at `+0x28`
(the engine/application object) is still NULL, so the first virtual call goes
through a NULL vtable and lands in the zero page. The engine initialisation
(`Application::Init` / Irrlicht startup) has not run yet; `drawView:` reaches it
before the app delegate does.

## Historical note: constructor stores through a bad pointer

Every constructor ends in a store to an address around `0xB000FF5C`
(`invalid write at b000ff5c (pc 00003768)`), and single bytes are zeroed inside
`__TEXT` (`WRITE INTO __TEXT at 000029b9`). The pattern:

* the constructor computes `r2 = pc + literal` for a static object in `__bss`
  (correct target ~`0x5DEE20`),
* at run time the literal pool entry has been overwritten with a value around
  `0xAFFFC7F8`, so the target becomes `0xB000FF5C`,
* the first such store therefore corrupts a literal pool, and the corruption
  cascades through the remaining constructors.

The literal value `0xAFFFC7F8` is not present in the file. Finding what writes
it is the next step: the likely candidates are an interface/ABI mismatch in one
of the C++ shims (the constructors call `__cxa_atexit`, `std::string` and
`std::ios_base::Init`) or an instruction decoded with a wrong addressing mode
that stores a computed address into the literal pool.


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
