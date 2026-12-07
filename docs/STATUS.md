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

**Fixed** - the field was not corrupt: the interpreter loaded the wrong 32
bits. See the next section.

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

## Black screen fixed: two VFP load bugs

The NaN projection was not a guest bug. The interpreter got two load forms
wrong, and the projection builder tripped over both.

1. **`vldr`/`vstr` PC-relative literals used PC+4 instead of PC+8.** A32
   literal addressing is instruction address + 8, but `vfp_load_store()` used
   `c->r[15]`, which the step loop has already advanced to pc+4. Every VFP
   literal load therefore fetched the previous word: the projection builder's
   `vldr s16, [pc]` read `0xEAFFFFEB` (a branch instruction) where the literal
   was 0.0, so the zero positions of the projection matrix became 1e37/NaN.
   2660 `vldr`/`vstr` literals in this binary use that form. Fixed by passing
   the instruction address into `vfp_load_store()` and using `pc + 8`.
2. **Double loads converted the bit pattern numerically.** `vldr`/`vldm` of a
   D register did `set_dv(c, vd, (double)(lo | hi << 32))`, converting the
   64-bit *pattern* to a double (1.0 -> 4.6e18) instead of storing the raw
   bits. Fixed by writing `c->vfp.d[reg] = lo | (hi << 32)`.

Both are covered by `ZI_SELFTEST=1`, which now also executes a VFP literal load
(with a decoy word at pc+4) and a `vpush`/`vpop` round-trip.

With the fixes the presented frame is no longer black:

```
[gl] present #1 1024x768 draws=8 tris=7 tex=5 nonblack=45371/60495
```

and the title art is textured correctly (the PVRTC decode was verified against
the reference decoder as described below). `glLoadMatrixf` no longer receives
non-finite matrices.

Also in this pass: `statusBarOrientation`, `UIViewController
interfaceOrientation` and `UIDevice orientation` now report the app's landscape
orientation (3, as in Info.plist) instead of 0, and `userInterfaceIdiom` reports
iPad (1) instead of iPhone.

Remaining blocker: after the three splash presents the guest jumps to 0x1000
(`undefined ARM instruction feedface`), i.e. the already documented `drawView:`
path that runs before the engine object is constructed.

## PVRTC decoder: real block layout instead of a guess

Every texture the game uploads is PVRTC 1.0 - `0x8C00` (RGB 4bpp), `0x8C02`
(RGBA 4bpp) and `0x8C03` (RGBA 2bpp), 256x256 up to 1024x1024. The old decoder
treated the payload as a raster grid of 4x4 blocks, took the colours from the
wrong bits and ignored the modulation modes, so each texture decoded to noise
(compare the `ZI_DUMP_TEX` PPMs from before the fix in `work/texdump*`).

`iosruntime/src/pvrtc.c` now ports Imagination's reference decompressor:

* words are stored in **Morton (twiddled) order**, not raster order (the
  remaining bits of the larger dimension follow the interleaved ones);
* word[1] packs colour A at bits 1..14, colour B at 16..30, the two opaque
  flags at 15/31 and the punch-through modulation mode in bit 0;
* a pixel's colours are bilinearly interpolated from the four words whose
  centres surround it; the selected pair moves with the pixel's quadrant and
  wraps at the texture edge;
* 4bpp modulation uses {0,3,5,8} or {0,4,4,8} per word (code 2 is punch-through
  alpha); 2bpp mode 1 stores 16 codes on the even-parity texels and rebuilds
  the odd ones with a vertical/horizontal/4-way interpolation selected by
  modulation bits 0 and 20, with two corner texels hard-rounded to 0/8.

Verification, all nine payloads the host run uploads:

| texture | format | size | result vs reference |
|---|---|---|---|
| title art | `8C00` 4bpp RGB | 1024x1024 | 0 / 1 048 576 pixels differ |
| backdrop | `8C00` 4bpp RGB | 1024x1024 | 0 / 1 048 576 |
| UI atlases | `8C02` 4bpp RGBA | 512x512, 256x256 | 0 |
| scene textures | `8C02` 4bpp RGBA | 1024x1024 | 0 |
| loading spinner | `8C03` 2bpp RGBA | 1024x1024 | 0 / 1 048 576 |

`tools/pvrtc_check.c` decodes a dumped payload (`ZI_DUMP_TEXRAW=<dir>` writes
the raw payloads); the reference is the `texture2ddecoder` wheel, which is a
port of the same PVRTDecompress. A random-payload fuzz over 4bpp/2bpp and
square/rectangular sizes (8x8 up to 256x128) also matches bit-for-bit.
`tests/pvrtc_smoke.c` keeps two small vectors, the alpha-forced-opaque cases
and the rejection paths in the normal host build.

The texture path is now known-good.  (At the time this decoder landed the
frame was still black because of the VFP literal-load bug described above;
both fixes together produce the textured splash frame.)

## Upright presentation: portrait drawable, rotated by the compositor

Once the online-SDK crash was patched around (`ZI_PATCH_CX=1`) the game reached
its language menu - but rotated 90 degrees.  The reference iPad screenshots in
`iPad_Screenshot/` showed the menu must be upright in landscape.

The guest's own geometry explained it: it asks for `glViewport(0, 0, 768, 1024)`
and lays its UI out for the iPad's **native portrait drawable**; on the device
UIKit/the compositor rotates that drawable into the landscape interface
orientation.  Two things followed:

* the host surface is now `768x1024` (`cfg.width/height` in `main_host.c` and
  `main_nx.c`), so the whole frame is rendered instead of the top 768 rows of a
  1024x768 buffer;
* `IosrtConfig.present_rotate` (0/90/180/270 clockwise) rotates the drawable on
  present, before `plat_present_rgba`.  This game needs **270 (counter-
  clockwise)**, no flip: `present_rotate = 270` in both launchers.

`platform_posix.c` used to write PPM rows bottom-up; `swgl_present` now hands
every backend a top-down image, so the POSIX writer and `platform_host.c` both
write rows in memory order (the Switch `blit_scaled` already did).

Result: frame 27 of a 200-frame run matches `iPad_Screenshot/...IMG_0008.PNG`
(the language list) with a mean absolute difference of **0.53/255** - i.e. the
menu, including the CJK entries (中文 / 日本語 / 한국어), is pixel-identical to
the iPad once JPEG noise is discounted.

## Objective-C ABI: struct returns go through stret

Three ABI bugs made the guest see garbage whenever UIKit handed it a struct:

1. `arg_rect()` (CGRect arguments) read the words as `{w, h, x, y}`.  CGRect is
   `{x, y, w, h}`, so every `initWithFrame:`/`setFrame:`/`setBounds:` call was
   shifted; `setBounds:(0,0,1024,768)` only logged correctly after the fix.
2. Struct returns were written to `r0..r3`, but this ABI returns anything
   larger than 4 bytes through `objc_msgSend_stret` with a hidden buffer in r0.
   `-[UIScreen bounds]` therefore returned uninitialised stack (which happened
   to look like 768x1024) and `-[UITouch locationInView:]` returned garbage, so
   no tap could ever hit a button.  `objc.c` now sets `g_objc_stret_call` while
   dispatching to a host method, and `return_rect()` / `return_point()` write
   the struct to the caller's buffer in that case.
3. `-[NSString rangeOfString:options:]` was already handled this way; it now
   shares the same mechanism.

## Touch input: the set enumerates, the engine side is still missing

With the stret fix the synthetic `locationInView:` value is correct, and the
tap now travels all the way into `-[EAGLView touchesBegan:withEvent:]`.  Two
more gaps surfaced on the way:

* `NSSet` lacked `countByEnumeratingWithState:objects:count:`; the game
  fast-enumerates the touches set, so the handler bailed out immediately.  Both
  `NSArray` and `NSSet` now fill `NSFastEnumerationState` with the ABI layout
  `{state, itemsPtr, mutationsPtr, extra[5]}` (itemsPtr at +4, mutationsPtr at
  +8, and a stable zero word from `host_enum_mutations()`).
* `0x005dddc8` is `_glLive` (the Gameloft Live object our Thumb stubs never
  create).  It is only a red herring: when it is NULL the handler takes the
  offline path at `0x2ae14`, which does call the engine's touch entry
  (`0x730a8`).  The real defect was in our own run loop, described next.

### Input update: the whole chain runs, the menu still ignores it

Drilling further with register/memory watchpoints settled several things:

* `ZI_TAPS="frame:x:y;..."` scripts several taps, and a tap now holds for
  `ZI_TAP_HOLD` frames (default 8) so it looks like a real press.
* The "no touch" sentinel is `-1`, so `frames <= hold_until` with
  `hold_until = -1` compared a signed value against an unsigned frame counter
  and kept a phantom touch pressed from frame 0.  Every real tap was therefore
  delivered as `touchesMoved:` instead of `touchesBegan:`, and the engine never
  created a touch.  Fixed by testing `hold_until >= 0` first.
* With that fixed, `-[EAGLView touchesBegan:withEvent:]` (0x2ab44) enqueues a
  type-0 entry, `touchesEnded` (0x2a27c) a type-1 entry and `touchesMoved`
  (0x2a6e0) a type-2 entry in the `TouchScreenIPhone` queue at `[obj+0x20]`
  (count `[obj+0xc24]`).  The engine update drains the queue
  (`0x72244 -> 0x71e24`), and for a new touch it calls `0x72520`, which builds
  a 0x34-byte event object.
* The coordinates are converted before the queue: a view point `(x, y)` becomes
  `(y, 768 - x)` (landscape view -> portrait drawable).  A tap at view
  `(158, 440)` therefore arrives at the engine as `(440, 610)` - the exact
  pixel of the 中文 row - and the event dispatcher at `0x72520` is reached.
* Even so the language screen stays pixel-identical for ten candidate
  coordinates in both spaces (`ZI_TAPS` sweep), so the scene either ignores the
  constructed event or the list built at `0x72520` is never consumed.  The
  touch-screen object's public fields (`+0xc28..+0xc2e`, set once to the
  768x1024 screen rect by its constructor) are never updated by a tap, which is
  where the next investigation should start.

### Round 2: where the touch actually dies

The Vita port in `work/Zombie-Infection-vita` (`source/uikit.c`) documents the
contract: touches are delivered as `UITouch` objects in **portrait view
coordinates** and the game converts them to its landscape UI space.  Its
`to_view()` for orientation 3 is `(VIEW_W - ly, lx)`, i.e. the 中文 entry at
landscape `(610, 327)` must arrive as view `(441, 610)` - which is what the
`ZI_TAPS` sweeps now send (taps are scheduled on *presented* frames, because the
run-loop iteration counter races ahead during loading).

With that, the full chain was traced with watchpoints:

* `-[EAGLView touchesBegan:]` -> `TouchScreenIPhone` queue (type 0 for begin,
  1 for end, 2 for move) -> engine update drains it -> `0x72520` builds a
  0x34-byte event and inserts it into the touch screen's event map -> a second
  insert at `0x71fd4` initialises the touch node.
* The game's own button update (`0x5a058`) calls the touch screen's hit test
  (`0x716a4`) with the button rect and expects the touch id, or -1.  It always
  gets **-1**: the tree that the hit test walks (`[screen+0x10]`) is still the
  empty sentinel, while the insert writes the *event* map (`[screen+0xc]`).
  Forcing the hit test to return 1 with a temporary guest patch did not change
  the screen either, so the language menu is not driven by that path alone.

Also improved this round (fidelity, all verified by boot):

* `-[EAGLView layoutSubviews]` is now sent once after
  `applicationDidFinishLaunching:`, as the Vita port does - the guest's
  implementation creates/refreshes the framebuffer and may set the viewport.
* Each gesture gets a fresh `UITouch` object (UIKit identity semantics).
* `-initWithFormat:` (printf-style), `-isAbsolutePath`,
  `-writeToFile:atomically:encoding:error:` and
  `+[NSThread detachNewThreadSelector:toTarget:withObject:]` are implemented;
  the game now writes its `dateI` file instead of failing the save path
  (`dateI` currently contains `1970-01-01 00:00:00` because the guest clock
  starts at the epoch).

The next step is the touch map itself: find what populates `[screen+0x10]`
(the "is touched" tree) on a device, or locate the menu's real input path
(the language menu may be a `bsprite` scene with its own polling code).

### Round 3: the input architecture, now with symbols

The executable keeps its symbols, which finally made the architecture legible:

```
EAGLView touchesBegan/Ended/Moved
  -> TouchScreenIPhone::touchBegan/Ended/Moved      (0x730a8 / 0x732cc / 0x7331c)
  -> TouchScreenBase queue [obj+0x20], count [obj+0xc24]
  -> TouchScreenBase::update(float) -> ProcessTouchEvent   (0x72184 -> 0x71e24)
  -> std::map<long, _TouchPointInfo> insert (0x72520)
  -> game UI: VirtualButton::update / VisualControlButton::update
        -> CTouchElement::IsActive / IsTouchInsideElement
        -> CTouchPad::s_touchCurrentX/Y[]  (filled by CTouchPad::EventTouchDown)
  -> IMenu::Update -> control->Update -> OnControlAction
```

Other findings:

* `Application::ReadSavedLangaugeFromRecordStore` (0x2b6c4) reads
  `Documents/saveSettings.dat` (`/../Documents/saveSettings.dat` in the
  binary).  `Application::SaveSettings` writes `[int 30][bool][int language]
  [int]`, so the language is the third field.  Writing that file with
  language 6 does **not** skip the language menu - it is a deliberate
  first-run screen, not a fallback.
* `VirtualButton::update` (0x5a058) asks
  `TouchScreenBase::getTouchIDInitiatedInRegion` (0x716a4) for a touch id and
  then `getTouchIDInRegion` (0x7174c).  Both walk the touch map and return -1.
* `VisualControlButton` embeds a `CTouchElement` at +0x40 and uses
  `CTouchElement::IsActive` / `IsTouchInsideElement`, which read
  `CTouchPad::s_touchCurrentX/Y[id]`.
* Feeding the game's pad directly (`ZI_CTOUCHPAD=1`, which calls
  `CTouchPad::EventTouchDown(id,x,y)` / `EventTouchUp`; `ZI_CTOUCHPAD_ID`
  selects the highest finger id to try) executes cleanly for ids 0..3 in both
  coordinate spaces but still does not move the menu, so the pad alone is not
  enough: something in the game's own event bookkeeping (`s_touchHasNewEvent`,
  the "current touch element" global at 0x5db008) is missing.
* Forcing both hit tests to return a fixed id (temporary guest patch) also
  leaves the screen unchanged, so the language menu is not driven solely by
  that poll either.
* `saveSettings.dat` written by the game itself (after the NSString file
  methods landed) confirms the format: `1e 00 00 00 01 <lang> ...`.

The concrete bug to chase next: `_M_insert_unique` is reached for a tap and the
map's node count goes 0 -> 1, but the tree's header (root/left/right at
`obj+0xc..0x14`) never changes, so every lookup walks an empty tree.  The heap
address of the touch-screen object drifts between runs, so the next step is a
runtime scan for the object (by its vtable 0x595570 / 0x5955dc) and a dump of
its map before/after a tap.

### Round 4-7: the language menu's own action handler

Symbols finally made the menu internals accessible.  `GS_NewMenu` owns a
`MainMenu` instance (vtable address point 0x5a60e8); the visible screen is the
`MenuMain_LanguageMenu` submenu (vtable 0x5a6954).  Its
`VisualControlDoAction(control, actionId)` (0x173800) maps action IDs to
languages:

| action id | language |
|---|---|
| 503 | English (0) |
| 504 | French (1) |
| 505 | German (2) |
| 506 | Italian (3) |
| 507 | Spanish (4) |
| 508 | Japanese (5) |
| 510 | Chinese (6) |
| 509 | Korean (7) |

The handler calls `CStringTable::SetLanguage(lang)` and then
`IMenu::Transition_Start(3, 501, 0, 0)` (vtable slot 0x30 from the address
point).  A new diagnostic `ZI_SELECT_LANG=<action>` scans the heap for the
language-menu instance (vtable 0x5a695c) and invokes the handler directly
(`ZI_SELECT_LANG_AT` selects the presented frame, default 20).

Verified: with `ZI_SELECT_LANG=510` the guest calls
`CStringTable::SetLanguage(6)` (watchpoint at 0xc338c, caller 0x1738e4) and
returns cleanly.  The screen nevertheless stays on the language list, even
when `IMenu::Transition_Finish` is called immediately after
`Transition_Start`.  So the *selection* works but the *submenu transition*
does not become visible - the next thing to check is whether the instance the
scan finds (only one has the vtable) is the one the `MainMenu` draws, or
whether the transition needs the parent menu's focus/visibility flags
(`IMenu+0xfe0`).

Other findings from this pass:

* A tap really does populate the touch map: scanning for the
  `TouchScreenIPhone` vtable (address point 0x5955e4) after a tap shows the
  map root/left/right pointing at a node and the count at 1; the node holds
  the converted coordinates at +0x20/+0x22 (`610, 327` for a `(441,610)`
  view tap).
* `VisualControlButton::Update` is called every frame from `IMenu::Update`,
  but `CTouchElement::IsTouchInsideElement` is never reached because
  `CTouchElement::IsActive()` returns byte[+1] of the element, which stays 0.
  `CTouchElement::UpdateElements()` (`0x14c4b0`) and
  `CTouchElement::Update(false)` (`0x14b558`) do run, so the remaining
  puzzle is the element/pad state machine, not a missing call.
* New diagnostics: `ZI_SCAN_VT="present:r<base|vtable>:path"` scans the guest
  heap for objects by vtable address point and dumps them (`ZI_DUMP_ELEMS`
  dumps `CTouchElement::s_elementArray`).

### Round 8: the main menu is reached

`ZI_SELECT_LANG=<action>` now also finishes the submenu transition: the action
is invoked, then ~30 presented frames later `IMenu::Transition_Finish`
(0x14e7f4) is called on the same instance.  With `ZI_SELECT_LANG=510` the
screen switches from the language list to the **main menu** (Zombie Infection
logo, five buttons) with the language set to Korean; with
`ZI_SELECT_LANG=509` the menu is Chinese - the "More Games" corner already
renders as "更多游戏！".

Language ids found: 503 English, 504 French, 505 German, 506 Italian,
507 Spanish, 508 Japanese, 509 Chinese, 510 Korean.

Remaining problem on the menu screen: the five main buttons' labels are empty
in the Chinese build (the "More Games" texture and the logo render fine), so
the next step is the CJK text path - the button captions come from
`CStringTable` through `CFontManager`, and either the Chinese table entry or the
glyph renderer drops them.

### Round 9: starting a new game

ZI_START_ACTION=<id> scans for the MenuMain_StartMenu instance (vtable
address point 0x5a6150) and calls its VisualControlDoAction.  Action ids are
100..120 (jump table on id - 100).  With the main menu reached
(ZI_SELECT_LANG=509) and ZI_START_ACTION=102, the guest starts a new game
and begins loading a level: the log shows physics (2AABB::IsValid) and
BaseSoundManager::play being used, then the process aborts (exit 134)
without a guest fault - next step is to identify the abort (Box2D assertion
from the unimplemented 2AABB::IsValid, or the sound manager path).

### Round 9-13: why the Chinese button captions are empty

English main menu renders perfectly (CONTINUE / NEW GAME / SURVIVAL / LEVELS /
OPTIONS), so the caption pipeline works.  In Chinese the captions are empty,
and the cause is now pinned down:

* the caption strings are correct - forcing CFont::FindChar (0x164b84) to
  return glyph 1 makes 2-4 marks appear per button, exactly the length of
  继续 / 新游戏 / 生存模式 / 关卡 / 设置;
* FindChar is reached with the CJK code points (0x7ee7, 0x65b0, ...) but
  returns 0, i.e. the font used for the captions has no CJK glyphs;
* the language menu's own CJK entries do render, so a CJK-capable font exists;
  the game swaps fonts per language through Fonts/fonts.xml
  (ChineseEquivalent / JapaneseEquivalent / KoreanEquivalent tags, strings
  at 0x43481c..0x434844) and CFontManager::GetFont (0x167638), and that
  substitution is not taking effect in the port.

Next step: trace CFontManager::GetFont / the fonts.xml load and find why the
Chinese equivalent font is not selected (or not loaded) for the main menu.

### Round 14-18: CJK captions are drawn but invisible

Follow-up on the empty Chinese captions.  With ZI_WSTR=<reg> (log an
irr::core::string<wchar_t> from a watch hit) the font loads were visible:
ZI_Normal, ZI_Pressed, language_select, **ChineseBig**,
language_select.

The CFont objects scanned through vtable 0x5a61a0 are:

| font | chars | sprite |
|---|---|---|
| 0x1288a38 (ChineseBig) | 1117 | 0x1288ae8, 1119 modules |
| 0x128be10 (small) | 28 | 0x128bf08, 28 modules |

ChineseBig contains all thirteen caption characters (0x7ee7 0x7eed 0x65b0
0x6e38 0x620f 0x751f 0x5b58 0x6a21 0x5f0f 0x5173 0x5361 0x8bbe 0x7f6e), and
CFont::DrawChar (0x164ca4) is called with font 0x1288a38, char 0x7ee7 and the
expected screen position.  CFont::DrawChar renders through
CSSprite::PaintFModule([font+0x14], ..., glyphIndex, ...), so the remaining
suspect is the font atlas texture itself (load/decode/upload), not the text
pipeline.  Forcing CFont::FindChar to return 1 makes tiny marks appear, which
confirms drawing works and only the glyph image is missing.

Next: trace the glTexImage2D upload of the ChineseBig atlas (size and format)
and compare it with the English atlas.

### Round 19: the atlas is bound and drawn, yet the CJK glyphs stay blank

More probes on the invisible Chinese captions:

* `CSSprite::PaintFModule` (0x1584d0) receives valid module indices for the
  captions (1635 calls, indices 187..945, all below the sprite's 1119 modules),
  so the lookup and the module table are fine.
* `ZI_TRACE_TEX=1` logs every upload (`tex2d` and PVRTC `ctex` with size and
  format).  The menu uploads only 128x128 uncompressed textures plus the usual
  PVRTC atlas set (512/1024, formats 0x8c00/0x8c02/0x8c03); nothing is rejected.
* `ZI_PVRTC_OPAQUE=1` (ignore the alpha channel of 4bpp PVRTC) does **not**
  make the captions appear, so a zero-alpha decode is not the cause either.

So the glyph is looked up, the module is valid, a draw call is issued at the
right position, and the textures upload - yet the CJK modules render nothing
while Latin glyphs from the same font family do.  The remaining suspects are
the per-module texture page bits (`CSSprite::PaintFModule` packs page/alpha bits
from the module entry) and the per-module UV/rect data for the CJK pages.

### Round 20: the playable level loads and renders

Root cause of the level-load abort was a chain of missing Box2D entry points,
not corrupt level data.  The runtime now implements:

| import | implementation |
|---|---|
| `b2Vec2::Normalize` | length + in-place normalisation, float bits in r0 |
| `b2Mul(b2XForm, b2Vec2)` | transform a point (sret) |
| `b2Abs(b2Mat22)`, `b2Mul(b2Mat22, b2Mat22)` | 2x2 matrix helpers (sret) |
| `b2Mat22::Set(float)`, `b2Mat22::Solve(b2Vec2)` | rotation matrix, 2x2 solve (sret) |
| `b2BodyDef::b2BodyDef()` | Box2D 2.1 defaults |
| `b2BroadPhase::InRange(b2AABB)` | debug bounds check, returns true |
| `b2Clamp(b2Vec2, b2Vec2, b2Vec2)` | component-wise clamp (sret) |

With these, `ZI_SELECT_LANG=509` + `ZI_START_ACTION=102` loads the first level
instead of aborting: the process exits 0, and the frames show the 3D street
scene (buildings, trees, ground) with the HUD blood overlay.  The level loads
through `data.pack` texture streaming; the software renderer presents roughly
0.5 fps in this configuration (69 frames over the 8000-iteration budget), which
is the next performance target.

The earlier Box2D assertions are gone: `ComputeOBB` (degenerate polygon),
`b2Shape::CreateProxy` (`inRange`) and `b2PairManager::AddPair` (pair
exhaustion) were all caused by a missing import returning 0.

Still open: the main-menu button captions are blank for CJK (glyph modules
draw nothing while Latin text from the same font renders), and the audio
decoder getters are unimplemented.

### Round 21: where the level frame time goes

`ZI_TRACE_GL` reports per-present draw counts.  During the intro of the first
level a frame is `draws=1613 tris=3271 tex=113` at 768x1024 (nonblack
58250/60495), and presents arrive roughly 250 ms apart while the level is still
streaming.  Only six presented frames fall in the first 6 s of the level, so the
cost is dominated by the guest's own loading/update work plus the ~1600 draw
calls per frame, not by a single slow blit.

Note that the level is currently entered through diagnostics
(`ZI_SELECT_LANG=509` + `ZI_START_ACTION=102`); real touch input still does not
drive the menus, so a user cannot reach it yet without those variables.

### Round 22: menu taps still do not register

A synthetic press on the main menu's "New Game" (`ZI_TAPS=45:385:512`, which
`TouchScreenBase` converts to the landscape point 512,383) leaves the screen
unchanged.  Forcing `CTouchElement::IsActive()` (0x14b0a8) to return true does
not help either, so the next gate is the coordinate test.

`CTouchElement::SetScreenCoordinates` (0x14b004) is called with element
rectangles in landscape display space (values up to 852x552 were observed), the
same space the converted touch point lands in, so the spaces match.

The leading hypothesis is the per-element finger id: `IsTouchInsideElement`
reads the id from `[element+0x28]` / `[element+0x2c]` and uses it to index
`s_touchCurrentX/Y[]`; the dumped elements had both fields set to -1, i.e. no
touch was ever assigned to them.  The assignment presumably happens in the
element's own update once the pad reports a new event, so the two are circular
until the pad's bookkeeping (`s_touchHasNewEvent` and the "current element"
global) is correct.

### Round 23-24: the press works, the click does not

`ZI_FORCE_TOUCHID=1` patches `CTouchElement::Update` (0x14b5b8/0x14b5bc) so an
element without a finger id gets id 0 instead of taking the "no touch" early
exit.  With that patch a real tap on the main menu's second button (New Game)
makes it **visibly press** (bright highlight), which proves the coordinate test
and the element rectangles are right.

The click still does not fire: after the 900 ms synthetic hold plus release the
button stays pressed, so the element never sees its touch end.  Forcing the id
every frame is precisely why - the release path needs the id to return to -1
when the pad's touch ends, and the engine normally does that assignment itself.

So the missing piece is the engine's own id bookkeeping (`DisableAllOtherElements`
at 0x14c69c is the likely assignment site, called when a control claims a
touch).  The fix should make elements that contain a *new* pad touch claim it,
and release it when the pad reports the touch ended, rather than pinning id 0.

### Round 25: what actually sets the element's active flag

`CTouchElement::Update` sets `[element+1]` (the flag `IsActive` returns) at
0x14b8ac with:

```
byte[+1] = (s_elementByTouch[id] == element[+0x20]) ? 1 : 0
```

where `id` is `[element+0x28]` (and optionally `[element+0x2c]` when the
`[element+0x24]`/`[element+0x25]` flags are set).  `s_elementByTouch` is
`CTouchElement::s_elementByTouch` at 0x5db010.

So an element is "active" exactly when the global per-finger slot points at its
own token (`[element+0x20]`).  Nothing populates that slot in the port yet -
which is why every element keeps `id = -1` and `Update` takes the early exit at
0x14b848.  `DisableAllOtherElements(id)` (0x14c69c) is the natural writer (it is
called by controls that win a touch), but reaching it requires `IsActive`, so
the very first claim must come from somewhere else - most likely the code that
distributes a *new* pad touch over the enabled element list.

Next: find the writer of `s_elementByTouch` (watch 0x5db010 with a real tap) and
call the same distribution path when the pad reports a new touch.

### Round 26: plan for the element assignment

Callers of `DisableAllOtherElements` are only `VisualControlButton`,
`VisualControlPane`, `VisualControlSlider` and `VisualControlPaneExtended` -
all of them after `IsActive()`, so they cannot provide the first claim.
`CTouchPad::UpdateCounters` (0x14aca8) is only gesture accumulation, and
`CTouchPad::EventTouchMove` touches `s_singleEnabledElement` for the
"single element" mode - neither distributes touches to elements.

Conclusion: the port has to do the distribution itself.  Bounded plan:

1. on a new pad touch (`s_touchHasNewEvent[id]`), read the element registry
   (`CTouchElement::s_elementArray` at 0x5de1ac: data pointer at +0, count at
   +8), walk it and pick the first enabled element whose rectangle
   (`[element+0x10..0x1c]`, landscape space) contains `s_touchCurrentX/Y[id]`;
2. write that element's token (`[element+0x20]`) into
   `CTouchElement::s_elementByTouch[id]` (0x5db010 + id*4) and give the element
   the finger id (`[element+0x28] = id`);
3. on release, clear the slot and reset `[element+0x28] = -1`.

That mirrors exactly what `CTouchElement::Update` expects
(`byte[+1] = s_elementByTouch[id] == element[+0x20]`) and keeps the guest's own
press/release state machine intact.

### Round 27: port-side element assignment (first attempt)

`ui_assign_touch_element()` in uikit.c implements the plan: on press it reads the
element registry (`count` at 0x5de1b4, data pointer at 0x5de1ac), walks it, and
for the first enabled element whose `[+0x10..0x1c]` rectangle contains
`s_touchCurrentX/Y[0]` it publishes `[element+0x20]` into `s_elementByTouch[0]`
(0x5db010) and sets `[element+0x28] = 0`; release clears both.  Enabled with
`ZI_ASSIGN_ELEMENTS=1`.

Status: the registry is readable and the converted touch point is right
(`data=0128eee0 count=647 touch=(512,383)`), but **every entry in that array is
null or out of range** - the loop never reaches an element.  So the vector at
0x5de1ac is either not the live element list, or it is rebuilt/cleared between
the registry update and the touch.  Next: find where the array is filled (the
`vector<CTouchElement*>` push_back site) or enumerate elements another way (for
example by scanning the heap for the CTouchElement layout).

### Round 28-31: code-cave activation (does not work yet)

`ZI_TOUCH_ACTIVE=1` allocates a small ARM cave in guest memory and patches
`CTouchElement::IsActive` (0x14b0a8) to jump to it.  The cave was meant to
return 1 while a synthetic touch is down and to write the element's finger id
(`[element+0x28] = 0`), so that `IsTouchInsideElement` can index
`s_touchCurrentX/Y`.

Result: the game aborts early (exit 2816, ~4 s in, before any menu) even with
no synthetic tap, so the patch itself is wrong - most likely because `IsActive`
is not always called with a real `CTouchElement*` in r0, and the cave's
`str r2,[r0,#0x28]` then corrupts unrelated memory.  The cave is disabled by
default and left in place for the next attempt, which should validate `r0`
against the element registry (or check `s_elementByTouch` first) before writing.

### Round 33: the code cave works once it stops living in the heap

The earlier "patch aborts the game" result was a red herring: the cave was
allocated with `gmem_alloc`, and the guest allocator hands that memory out
again, so the cave disappeared and the patched branch jumped into garbage.
Moving the cave to a fixed scratch page at **0x00F00000** (between the loaded
image and the heap base, with the flag byte at +0x100) makes every variant run
cleanly - including the flag-based one that returns 0 when no touch is down
(exit 0 over 800 loop frames).

So the mechanism is sound now:

* `ZI_TOUCH_ACTIVE=1` - cave returns the "touch down" flag and, while it is
  set, writes `[element+0x28] = 0` so `IsTouchInsideElement` can index
  `s_touchCurrentX/Y[0]`;
* `ZI_TOUCH_ACTIVE=2` - bare "return 1" through the cave (used to validate the
  branch itself).

A tap on the main menu still does not press the button with variant 1, so the
remaining gap is between "IsActive reports true" and "the control's hit test
passes": the element id write happens in `IsActive`, but the control may read
the id elsewhere (or call `IsActive` on a different sub-object), which is the
next thing to instrument.

### Round 34: a conditional finger id makes the menu button press

`ZI_TOUCH_ACTIVE=6` hooks `CTouchElement::Update` at 0x14b5b8 through a cave on
the fixed scratch page (0x00F00200).  While the synthetic touch is down the
hook sets the element's finger id (both `[+0x28]` and `[+0x2c]`) to 0; after
the release it restores -1.  A 2.5 s synthetic tap on "New Game" now shows the
button **visibly pressed** - the first time real input drives the menu.

The click still does not fire, and the cause is now understood: the button stays
pressed because `CTouchPad::EventTouchUp` (0x14bff4) stores the *final*
coordinates and only clears the per-finger state word, so
`IsTouchInsideElement` keeps reporting "inside".  In the real engine the
element's own state machine sees that state transition and emits the release;
forcing the id bypasses that machine entirely.

Proper fix (next): at touch-begin write the element's token into
`CTouchElement::s_elementByTouch[0]` (0x5db010) - the assignment the guest
never performs - instead of forcing the id.  Then `IsActive` returns true
through the engine's own path, `Update` observes the pad's end-of-touch state,
and the release fires normally.  The cave already runs with the element pointer
in r0, so it can publish `[r0+0x20]` there.

### Round 35: the click fires - and the game starts loading

`ZI_TOUCH_ACTIVE=7` publishes the element token into
`CTouchElement::s_elementByTouch[0]` (0x5db010) while the synthetic touch is
down and clears it after the release (plus the finger id on the element).  With
a 1.5 s tap on "New Game" the menu now **reacts**: the logo disappears, the
buttons start their transition, and the game calls `BaseSoundManager::play`
45 times - the level's audio is starting.  So press *and* release work; the
menu click is delivered to the game.

The run then stops presenting (51 frames total, last frame dark) while the
guest keeps running until the frame budget.  No assertion is logged; the only
missing entries at that point are the audio decoder getters and
`BaseSoundManager::play`, which is the next thing to implement (a sound system
that hands back garbage sizes can stall the loading screen).

### Round 36: after the menu click the render tick faults

With `ZI_TOUCH_ACTIVE=7` the New Game click is delivered (logo fades, the game
starts 45 sounds), then the frame loop reports:

```
guest call 00029998 faulted:  (pc=00000000 addr=43600028 write=1 lr=00028b38)
```

0x29998 is `-[EAGLView drawView:]`, the render tick.  The fault is a **store**
to 0x43600028, which is a float bit pattern (0x43600000 = 224.0), i.e. some
code is writing through a pointer that actually holds a coordinate.  All HLE
imports are now resolved (no "missing:" summary), so this is not a missing
entry point but a bad pointer in the newly started level.

That is why the click path stops presenting after ~51 frames while the
diagnostic path (`ZI_START_ACTION=102`) still renders the level.

Next: capture the PC history around the fault (watch `drawView` and the store
address) to find which object hands out the float-as-pointer, and check whether
one of the Box2D/audio stubs returns a value with the wrong width.

### Round 37: the float-store fault was our own cave bug

The PC history at the fault showed execution entering the touch cave and dying
on `str r3,[r4,#0x28]`: `IsActive` receives the element in **r0**, but the cave
used **r4** (a caller leftover holding a float), so the store went to
0x43030028.  `ZI_TOUCH_ACTIVE=8` is the corrected variant - it moves r0 into r5
first - and the float-store fault is gone.

What remains after the click is a different fault in the same render tick:

```
guest call 00029998 faulted:  (pc=00000000 addr=00000000 write=0)
```

`-[EAGLView drawView:]` now jumps to address 0 (a null function pointer, not a
bad store).  So the level-start path calls a virtual/function pointer that was
never initialised - the next thing to trace (identify which object's vtable slot
is null; the Box2D constructor stub is a prime suspect for leaving a field
zeroed).

### Round 38: the null call comes from the button's action dispatch

Instruction history at the null-call fault ends inside
`VisualControlButton::Update`:

```
00147418: e59500d8   ldr  r0,[r5,#0xd8]   ; the control's action target
00147430: e5903000   ldr  r3,[r0]         ; vtable
00147438: e593f014   ldr  pc,[r3,#0x14]   ; call slot 0x14
```

The jump goes to address 0, i.e. the object in `[button+0xd8]` has a null
`slot 0x14` (or r0 itself is zero).  `ZI_FAULT_DUMP=1` reports `sl=0`,
`[sl+0xc]=0`, so the object is not the menu we expect.

This only happens on the *real click* path; `ZI_START_ACTION` calls the menu's
`VisualControlDoAction` directly and skips this dispatch.  Next: log r0/r3 at
0x147438 (or dump the object at `[button+0xd8]`) to identify which class the
dispatch targets, then make sure its vtable slot is initialised - possibly a
control whose parent/menu pointer is only set when the menu is entered through
the normal submenu transition.

### Round 39: the dispatch target is a vtable address, not an object

Watching 0x147438 (the indirect call in `VisualControlButton::Update`) during a
real click gives exactly one hit - the one that faults:

```
WATCH_PC hit 1 at pc=00147438 r0=005a5e48 r1=00000181 r2=00000287 r3=00146d6c
```

`r0` (loaded from `[button+0xd8]`) is **0x5a5e48**, which is the address point of
`__ZTV19VisualControlButton` - the button's own vtable.  So the field that is
supposed to hold the action target holds a *vtable pointer* instead, and the
dispatch then does `ldr pc,[r3,#0x14]` on garbage.

This is the concrete bug to chase: something writes a vtable address into
`[button+0xd8]`.  Likely candidates are a constructor with a wrong `this`, a
struct-returning HLE call that overwrites the field, or a placement-new path -
the same class of bug as the earlier r0/r4 cave mistake.

### Presentation: pillarboxed 960x720 on the Switch

The Vita-style `WIDE_K` experiment was reverted.  It filled 1280x720 by
stretching the 1024x768 image (horizontal 1.25, vertical 0.9375), and even with
the projection compensation that leaves the UI 6.25% shorter vertically - text
looked squashed.  For a 4:3 guest on a 16:9 screen the only distortion-free
options are pillarboxing or cropping.

The port now pillarboxes: `platform_nx` scales uniformly by the smaller ratio
and centres the result, so 1024x768 becomes **960x720 with 160 px black bars**
on each side, exactly as verified in `work/pillarbox_preview.png`.

### Round 41: the post-click crash is the button's sound dispatch

`ZI_PATCH_BTNSND=1` patches 0x147418 (`ldr r0,[r5,#0xd8]`) to `mov r0,#0`.  The
release path already handles a null there, and with the patch the game no
longer faults after a menu click: it keeps presenting (2336 frames instead of
51) and stays on the menu.

So the crash was `[button+0xd8]` holding 0x5a5e48 (a vtable address) where a
sound object is expected - the button then calls through it and jumps to 0.
Forcing null avoids the fault but the click action still does not fire, so the
sound call is not the action itself.

Next: find who writes 0x5a5e48 into `[button+0xd8]` (a store watch would settle
it), or make the port supply a valid sound object there.

### Round 42: in-level touch destabilises the render tick

Running the quick-start path (`ZI_SELECT_LANG=509` + `ZI_START_ACTION=102`) with
the touch cave enabled (`ZI_TOUCH_ACTIVE=8`) and three synthetic taps inside the
level faults again in `-[EAGLView drawView:]`:

```
guest call 00029998 faulted:  (pc=00000000 addr=c53049ef write=0)
```

Without the cave the same path renders the level normally, so the cave's
"every element is active while touching" behaviour is pressing HUD elements
whose action dispatch hits the same kind of invalid target as the menu button
(+0xd8 holding a vtable address).  The touch cave therefore stays a diagnostic
and is not enabled by default.

Current stable configurations:

| goal | how | result |
|---|---|---|
| reach the level | `ZI_SELECT_LANG=509` + `ZI_START_ACTION=102` | 3D scene renders |
| menu press | `ZI_TOUCH_ACTIVE=6` + a tap | button highlights |
| no post-click crash | `ZI_PATCH_BTNSND=1` | menu stays stable |

### Round 43: one-flag quick start into the level

`ZI_QUICK_START=1` sets `ZI_SELECT_LANG=509` (Chinese) and
`ZI_START_ACTION=102` (New Game) at startup, so a single variable takes the port
from launch straight into the first level.  Verified: language action at 5.5 s,
start action at 8.4 s, and the 3D street scene renders
(`work/qs_last.png`).

This is the practical way to play the build today, because the menu-click path
still hits the bad dispatch target discussed above.

### Round 44: what the button's update returns

Watching the exit of `VisualControlButton::Update` (0x1471cc) over a whole run
gives 12072 hits; every one returns **0xfffe1dc0** (-123456), not -1.
`IMenu::Update` treats anything that is not -1 as an action id and forwards it
to `OnControlAction`, so the menu is being handed -123456 on every update, which
is clearly not a real action.  The value also looks like a *hit-test result*
rather than an action.

This suggests the button's Update is being driven through the wrong entry (or
the return value is being clobbered by our patch), so the menu never sees a
valid action for "New Game".

Next: compare with a run where the button is *not* pressed (does it also return
-123456?) to decide whether the value comes from our touch patch or is the
engine's normal "no action" value.

### Round 45: the touch cave was clobbering a callee-saved register

`ZI_TOUCH_ACTIVE=9` is the fixed cave: it publishes `s_elementByTouch[0]` and
sets the element's finger id using only **caller-saved** registers (r1-r3).
Previously the cave did `mov r5, r0`, and r5 is the control's `this` inside
`VisualControlButton::Update`, so the button's state machine received a
corrupted pointer - that is where the bogus `-123456` return value and several
crashes came from.

With the fix, a tap on "New Game" (language 509, tap at frame 45) runs the whole
9000-iteration budget: **1509 presented frames, no fault**, and the button shows
its pressed state.  The click action still does not fire (the button stays
pressed), so the release-to-action handoff is the remaining gap.

Also note: the work directory had accumulated ~107 GB of PPM frame dumps and
filled the disk, which truncated some outputs; the old `work/hostdata*`
directories were deleted.

### Round 46: no action id is ever produced

With the fixed cave (`ZI_TOUCH_ACTIVE=9`) `VisualControlButton::Update` returns
**-1 for all 3833 observed exits**, including during the synthetic tap - the
button never reaches the branch that returns an action id.

Tapping the five main-menu buttons in sequence shows two behaviours: the first
two taps change nothing, the third (the locked "Survival" button) faults in
`-[EAGLView drawView:]` with a null call.  So the menu action machinery itself
is fine (the diagnostic `ZI_START_ACTION` path proves it), but the button's
own press/release state machine never converts into an action.

Known-good entry point remains `ZI_QUICK_START=1`, which drives the language
action and the start action directly.

### Round 47: a port-side menu shim (partly working)

`ZI_MENU_SHIM=1` maps a tap on the five main-menu buttons to the start-menu
actions the port can invoke directly (100/102/104/106/108, `New Game` = 102).
The mapping, the deferred action and the touch swallowing all work - the log
shows `ZI_MENU_SHIM: cell 1 -> action 102` followed by `ZI_START_ACTION`.

It still ends in the same `-[EAGLView drawView:]` fault (`addr=c53049ef`) a few
seconds later, even though the *pure* `ZI_QUICK_START=1` path (no tap at all)
reaches the level.  So the tap itself - even when its delivery is suppressed -
leaves the game in a state that breaks the level start.  The shim is therefore
kept as a diagnostic and `ZI_QUICK_START=1` stays the supported entry point.

### Round 48 (next)

Diff the two runs around the start action: in the working path the start action
also fires at ~8.4 s, so compare what the tap changes *before* that point (the
`in.touch_active` bookkeeping, `hold_until_us`, and any guest-visible state).

### Round 49: the in-level crash is a corrupted grid node pointer

Both entry paths (quick start and the menu shim) fault at the same place inside
the level, about 20 s in:

```
guest call 00029998 faulted:  (pc=00000000 addr=c53049ef write=0)
```

The instruction history ends at

```
000b8e3c: e5903000   ldr r3,[r0]      ; r0 = c53049ef
000b8e4c: e593f00c   ldr pc,[r3,#0xc]
```

and 0x000b8dec is
`HierarchicalGridNode_Quad<char, -1, 1>::Get(int, int)` - the level's spatial
grid.  So a grid node pointer has been overwritten with 0xC53049EF (a value that
looks like floating-point bits, the same signature as earlier corruptions).

Next: find which allocation supplies the grid nodes and whether the node array
is overrun (a `new[]`/`memset` size mismatch would fit the symptom exactly).

### Round 50: the grid is deserialised from the level data

`HierarchicalGridNode_Quad<char,-1,1>` has a constructor taking a `DataStream`
(`0x000b9428`), so the spatial grid - and therefore the child pointers that
`Get(i,j)` walks - is **read from the level's data stream**.  The bogus
`this`/child value (0xC53049EF) therefore almost certainly comes from parsing
that stream, not from a stray write of ours: a field the deserialiser expects
to be rebased into a pointer ends up holding the raw value.

Next: trace the `Quad(DataStream&)` constructor for one level load and compare a
few parsed child values with the file contents - that will show whether the
stream is being read at the wrong offset/size (which in turn points at a read
helper of ours) or whether the value is genuine data.

### Round 51: the bad grid pointer is deterministic, not heap overflow

Changing the `b2BodyDef` stub from 52 to 48 bytes (a suspected overrun of the
caller's stack) did **not** change anything: the level still faults at exactly
`addr=c53049ef`, the same value every run.  A deterministic bad pointer rules
out incidental heap/stack corruption and points at the **level data stream**:
the same bytes are parsed the same way into the same wrong pointer.

So the next step is the stream itself: instrument `DataStream::ReadShort` /
`ReadByte` (0x70690 / 0x7055c) during a level load and check the read positions
against the file, looking for a shifted or short read that would make the grid
deserialiser consume the wrong bytes.

### Round 52: the grid lookup cannot simply be stubbed

ZI_PATCH_GRID=1 makes HierarchicalGridNode_Quad::Get return null.  The
level then faults at ddr=00000000 instead of c53049ef, i.e. the callers do
dereference the result - the grid is required, and the real bug is the bogus
node pointer handed out about 20 s into the level.  The value is not present
literally in any game file, so it is computed (base + index*stride with an
out-of-range index, or a hash), which keeps pointing at the query coordinates
or the grid metadata rather than at the file bytes.

### Round 53: operator new must zero (and what that revealed)

operator new now zeroes every allocation, matching the device behaviour where
fresh pages are zero.  The in-level fault changed from ddr=c53049ef to
ddr=00000000 - i.e. the bogus child pointer was **stale bytes from a
recycled allocation**, and with zeroing the same slot is simply null.

So the grid node's child array is **never written** by the deserialiser in the
port: the value was leftover garbage before, and is 0 now.  Both mean the level's
grid is not being populated, which is the thing to chase next - the level grid
may be built asynchronously (a loading thread) or by a code path the port does
not reach.

### Round 54: the grid stream constructor does run (root + two children)

Watching HierarchicalGridNode_Quad::C2(DataStream&) (0xb9428) during a level
load gives exactly **3 constructions**, all with the same stream (stack
0x1feefe0c): the root plus two children.  So the grid is deserialised, but the
tree is tiny - the rest of the tree is presumably created on demand, and the
Get(159, 79) query then walks into a child slot that the port left null.

That makes the query itself (index range vs the node's stored dimensions at
+4/+6) the next thing to inspect: if the indices are legitimate the code should
be creating child nodes on demand, and the creation path is what the port
misses.

### Round 55: the 20-second crash is the sound dispatch

`ZI_PATCH_SND=1` replaces the in-binary
`BaseSoundManager::play(x, int, const char*, float, ...)` (0x28f734) with
`return 0`.  That function picks a sound object and calls its virtual play
(slot 0x24); in the port that slot is null, which is the jump to address 0.

With the patch the level **no longer crashes**: a 6000-iteration run presents
1162 frames over ~300 s (about 4 fps) with no fault.  So the long-standing
"in-level crash" was audio, not the spatial grid.

New symptom at the same point: the 3D scene renders brightly for ~70 frames,
then the framebuffer goes black (brightness 113 -> 0.1) while the HUD overlay
keeps drawing.  That looks like a transition the port does not complete (a
cutscene/movie or a fade waiting on something) rather than a rendering failure.

### Round 56: the black frames still draw the world

With the sound patch the level keeps running, and `ZI_TRACE_GL` shows the
black frames are *not* idle:

```
present #60  draws=1566 tris=3069  nonblack=58158/60495
present #120 draws=4600 tris=11805 nonblack=472/60495
present #180 draws=6400 tris=30267 nonblack=877/60495
```

Draw calls and triangles keep growing while the framebuffer goes black, so the
engine is rendering - the result is either covered by a full-screen black
overlay or everything is drawn with black material state.  That points at a
fade/overlay stuck at full opacity (the level intro), or at lighting state the
port never sets, rather than at missing draw work.

### Round 57: the script fade is not the cause

`ScriptManager::s_fadeIntensity` (0x5dac8c) and `s_fadeTime` (0x5dac90) are
**integers** holding the sentinel -999 (bytes `19 fc ff ff`) at both a bright
frame (60) and a black one (180).  So the script fade is idle and the black
screen comes from somewhere else.

Given the draw counts keep rising through the black frames, the next suspects
are (a) a full-screen black overlay drawn by the level's intro state, or
(b) the game switching to an off-screen target/post-process buffer that the
present path does not show.  Checking whether `cur_fbo` is non-zero during the
black frames will separate those two.

### Round 58: the off-screen target is not the cause either

The present stats now include the bound FBO:

```
present #60  fbo=1 nonblack=58158/60495   (bright)
present #120 fbo=1 nonblack=877/60495    (black)
present #180 fbo=1 nonblack=10/60495     (black)
```

The game renders into FBO 1 the whole time - including the bright frames - and
the present path already shows that target correctly, so a target switch is
ruled out.  Draws keep climbing (1471 -> 6686) while the image goes black, which
now really points at a full-screen black quad (or black material state) drawn
near the end of the frame.

Next: instrument the rasteriser to report any draw whose bounding box covers
~the whole viewport together with its vertex colour - if a full-screen black
quad is present, that is the overlay to chase.

### Round 59: black frames - what is left to check

Two hypotheses are already excluded: the script fade (statics hold the -999
idle sentinel) and the off-screen target (FBO 1 is bound in both the bright and
the black frames, and the present path shows it).  With draws climbing
(1471 -> 6686) while the image is black, the remaining candidates are:

1. a full-screen black quad drawn late in the frame (overlay), or
2. the world being drawn with black material/lighting state, or
3. the camera having moved somewhere that renders nothing visible (geometry
   submitted but off-screen).

The next probe is the rasteriser: report any draw whose bounding box covers
~the whole viewport, with its vertex colour, and compare the camera matrices
between frame 60 (bright) and frame 120 (black).

### Round 60: full-screen quads are white, and the projection never changes

Two more probes:

* `ZI_TRACE_MAT` shows the projection matrix is **identical** at frames 60
  (bright) and 120/180 (black) - the camera does not jump, so the black is
  something drawn on top rather than the view changing.
* `ZI_TRACE_FULLSCREEN` reports triangles whose bbox covers the viewport: the
  game draws a full-screen **white, textured** quad every frame
  (`rgba=(1,1,1,1) tex=2`, bbox 0,0-768,1024).  That is the overlay layer.

So the overlay exists; what changes between the bright and black frames is how
it is textured/blended.  Next: check what texture 2 is (format/size) and its
alpha in the black frames - an overlay whose sampled colour becomes black would
produce exactly this.

### Round 61: the full-screen overlay is not what blacks out the level

`ZI_SKIP_OVERLAY=1` drops every triangle whose bounding box covers the viewport
(the white textured quad reported by the probe).  The black frames stay black
(brightness 1.6 at frame 120, 3.4 at the end), so the overlay is innocent.

That leaves the world itself being drawn with nothing visible: same projection,
draws climbing, colours black.  The most economical next probe is to log, for a
handful of world triangles in a black frame, their transformed colour and the
bound texture - that separates "black material/lighting" from "geometry
off-screen".

### Round 62: the last layer over the screen centre changes texture

`ZI_TRACE_CENTRE=1` records, for every presented frame, the last triangle that
covered the screen centre:

```
centre last@60  rgb=(1 1 1) tex=29     (bright frame)
centre last@100 rgb=(0 0 0) tex=90     (black frame)
```

So the pixel at the centre is covered by a **black quad with texture 90** once
the level goes dark, while in the bright frames the same slot is a white quad
with texture 29.  That is a full-screen overlay whose texture/colour changes at
the transition - the black one has vertex colour (0,0,0), so it paints black
whatever the texture contains.

Next: find the code that binds texture 90 and draws this quad (watch the guest
`glBindTexture` with that id, or the sprite that owns it), then look at why it
stays opaque in the port.

### Round 63: the black layer is a 128x128 sprite stretched full-screen

`ZI_TRACE_BIND=<id>` logs the guest caller of `glBindTexture`: the overlay's
texture (GL id 90) is a **128x128** texture, bound through
`irr::video::CCommonGLDriver::setTexture` from `loadPVRTexture` and the sprite
draw path.

Combined with the centre probe, the situation is: the level's world is drawn
(hundreds of coloured triangles), then a **full-screen quad with vertex colour
(0,0,0) and this 128x128 texture** is drawn last, painting the screen black.
In the bright frames the same slot is a white quad with texture 29, so the game
is deliberately drawing a full-screen "effect" layer whose colour is black at
that moment - most likely a fade/vision sprite that never clears in the port.

Next: watch `setTexture`/sprite colour updates for that sprite (or find the
127x127-ish texture by name in the level's sprite set) and see which game state
should bring it back to transparent.

### Round 64: neither skipping black triangles nor tracing clears explains it

Two more negative results:

* `ZI_SKIP_BLACK=1` drops triangles that are both black and cover >=40% of the
  viewport - the black frames stay black (brightness 1.6 at frame 120).
* `ZI_TRACE_CLEAR=1` shows the clears are the normal double clear at the start
  of a frame (`glClear(0x100)` colour 0,0,0,0), nothing mid-frame.

So the final black layer is either drawn through a path that bypasses
`raster_triangle` (for example a direct blit), or the world geometry is being
drawn somewhere that never reaches the framebuffer.  Adding the bind-site trace
(`ZI_TRACE_BIND`) and clear trace gives the next session the hooks to settle it.

Practical state: the level renders correctly for ~70 frames and then a black
effect layer takes over; the engine keeps running (no fault) for minutes.

### Round 65: no copy path, no viewport change

Two more negative results:

* `ZI_TRACE_COPY=1`: the game never calls `glCopyTexImage2D` (0 hits), so there
  is no framebuffer-to-texture copy that could blacken the composite.
* `ZI_TRACE_VIEWPORT=1`: the viewport stays `0,0,768,1024` throughout (297
  calls, all the same) - the world is not being squeezed into a corner.

Combined with the earlier results, the black layer must be drawn as ordinary
triangles *whose colour is black at that point*, and the `ZI_SKIP_BLACK` test
did not remove it - which suggests it is a **tiled/多-quad overlay** (each quad
smaller than the 40% area threshold) rather than one full-screen quad.

Next: count centre-covering triangles per frame and their sizes; if the layer is
a tile grid, log the tile size and the texture, then find the sprite that owns
it.

### Round 66: exactly one triangle covers the centre - a full-screen quad

The centre probe now reports the count and the largest area:

```
centre last@100 rgb=(0 0 0) tex=90 count=1 maxarea=786432
```

786432 = 768x1024 = the whole viewport, and the count is 1: at that point only
one triangle covers the screen centre.  So the "scene" at the centre is a single
full-screen quad (the same pattern holds for the bright frames, where the quad is
white with texture 29).

That also explains why `ZI_SKIP_OVERLAY` made the frame *black rather than the
street*: with the quad removed there is nothing else at the centre, i.e. the
world geometry does not cover the middle of the screen in those frames.

Interpretation: the level is still early in its load - the visible frame is a
full-screen backing quad (loading/vision layer), and the 3D world is not yet
composited over it.  The next thing to check is the transition state at ~frame 70
(what the game thinks it is doing: loading, cutscene, or paused).

### Round 67: IsInLoading is never called; the centre probe needs care

`Application::IsInLoading` (0x2b66c) is never reached during the level (0 watch
hits), so the black frame is not that loading flag.

A caution about the centre probe: it reports `count=1` even for the bright
"street" frames, which cannot be right for a real 3D scene (buildings and ground
should cover the centre several times over).  The barycentric containment test in
the probe is therefore suspect, and the earlier "one full-screen quad" conclusion
should be re-checked with a directly rasterised read-back (sample the colour
buffer centre in `swgl_present`, which is unambiguous).

### Round 68: the iPhone (320x480) build loads but dies on a lazy stub

The iPhone/iPod IPA (`Zombie Infection.ipa`, app `ZombieInfection.app`, binary
9.9 MB, ARMv7, `UIDeviceFamily=1`, version 1.0.0) was unpacked to
`work/iphone`.  Running it with the existing runtime (plus the new
`ZI_WIDTH/ZI_HEIGHT/ZI_ROTATE` overrides, 320x480) starts the guest and then
faults after 73 instructions:

```
invalid read at 2fe01000 (pc 2fe01000) lr=0x24594
```

`_main` calls a lazy symbol stub at 0x3ef614 (`ldr ip,[pc] / ldr pc,[ip]`) whose
`__la_symbol_ptr` slot contains **0x2fe01000** - the pre-bound address of
`dyld_stub_binder` from the device.  Our import binding does not overwrite that
slot for this binary, so the stub jumps into nowhere.

So the runtime needs lazy-stub binding (write the HLE address into each
`__la_symbol_ptr` slot, or bind `dyld_stub_binder`) before the iPhone build can
run.  That is a bounded loader change; once it works the 320x480 build should be
several times faster than the 1024x768 one.

### Round 69: lazy symbol pointers bound - the iPhone build now starts

Added `apply_symbol_pointers()` to the loader: it walks `__la_symbol_ptr` /
`__nl_symbol_ptr`, reads the indirect symbol table (LC_DYSYMTAB), resolves each
symbol through `hle_resolve()` and writes the address into the slot.  On the
iPhone build this binds **769 symbol pointers**, and the guest now reaches its
entry point and `main`.

Progress stops in `-[EAGLView layoutSubviews]` (0x24900): the call jumps to
address 0, i.e. a null function pointer inside that method.  The iPad build's
layoutSubviews works, so the iPhone build takes a different path (probably a
selector or C function pointer that our HLE does not provide).

Next: disassemble 0x24900 and find the null call site (watch the PC-0 trap with
`ZI_TRAP_PC0=1` and read the caller).

### Round 70: the iPhone build dies in drawView on a null C++ vtable slot

With `ZI_TRAP_PC0=1` the null call is at `-[EAGLView drawView:]+0xb0`
(0x25408):

```
0x253f4: ldr r3,[r2]        ; vtable of the object in r2
0x25400: ldr r3,[r3,#0x34]  ; slot 0x34
0x25408: blx r3             ; -> 0
```

So `drawView:` calls a C++ virtual method through an object whose vtable slot
0x34 is null.  The iPad build executes the same method fine, so either the
object in r2 is not what this binary expects (class/ivar layout differs between
the iPhone and iPad builds) or the object was never constructed by the guest
because the port creates the view itself.

Next: dump the object in r2 (vtable address, class) at that point and compare
with the iPad run, then check whether our view creation path leaves an ivar
unset for this binary.

### Round 71: layer fallback added; the null call is a C++ virtual dispatch

Two things this round:

* the ObjC dispatch now answers `layer` for guest UIView subclasses that do not
  implement it (the iPhone build's EAGLView asks for one) - no change to the
  crash, but one less missing selector;
* the null call in `drawView:` comes from the C++ side: the code takes the
  singleton (`CSingletonManager::GetInstance()` -> `[+4]+0x18`, the
  Application), then dispatches through its vtable.  In the iPhone build the
  slot it reaches is null.

So the iPhone binary and our host-side `Application` object do not line up: the
port registers its own class/instance for the singleton while this build expects
the guest's layout.  Next: log which vtable/slot is used at that call and
compare the guest Application class layout between the two builds.

### Round 72: the null call is inside layoutSubviews, before the engine exists

Re-checking the symbol boundaries: 0x24900 is `-[EAGLView layoutSubviews]` and
it spans well past 0x25400, so lr=0x2540c is *inside layoutSubviews* (the
symbol lookup printed `drawView:` only because it is the nearest preceding
symbol).

At that point the code does:

```
bl  CSingletonManager::GetInstance
ldr r2,[r2,#0x28]   ; Application + 0x28 -> the Irrlicht device/scene manager
ldr r3,[r2]         ; vtable
ldr r3,[r3,#0x34]
blx r3
```

and `Application+0x28` is **null** in the iPhone build, i.e. the engine device
has not been created yet when our runtime sends `layoutSubviews`.  In the iPad
build the same members exist by then, so its `applicationDidFinishLaunching:`
must have created them; the iPhone build's launch path (different nib/delegate)
apparently does not.

Next: check which delegate the iPhone nib selects and whether
`applicationDidFinishLaunching:` actually ran the engine setup for it (trace the
selectors it sends), or delay our `layoutSubviews` until the device exists.

### Round 73: the iPhone delegate runs but the engine is still absent

The launch trace now prints the delegate class and whether it implements the
callback:

```
sending applicationDidFinishLaunching: to delegate (ZombieInfectionAppDelegate, responds=1)
```

So the delegate exists and the method is invoked - yet `Application+0x28` (the
Irrlicht device/scene manager) is still null when `layoutSubviews` runs a moment
later.  The iPhone build's delegate therefore either fails silently during the
engine setup, or defers it (the iPad build sets it up synchronously).

The ObjC message trace during launch shows only the EAGLView plumbing
(setStatusBarHidden, setAnimationInterval, startAnimation, setAnimationTimer,
destroyFramebuffer, createFramebuffer, layer, drawView) - no engine-creation
selectors, which supports the "setup happens elsewhere/fails silently" theory.

### Round 74: the iPhone build never calls createDevice

Watching `irr::createDevice` (0x27d474) during the iPhone run gives **0 hits**,
so the engine is never created - which is exactly why `Application+0x28` is null
in `layoutSubviews`.

Two facts from the loader log for this binary:

```
W [macho] image has no LC_DYLD_INFO: import slots were not resolved
I [hle] imports: 877 registered (408 unimplemented), 30 called, 591 calls
```

The iPhone build predates LC_DYLD_INFO and uses classic lazy binding (handled by
the new `apply_symbol_pointers`), but 408 of its imports are unimplemented, and
one of the 30 that *are* called during launch is presumably the reason the
delegate bails out before creating the device.

Next: log every import call during launch (name + return) and look for one that
returns 0 where the game expects a real object - that is the one to implement.

### Round 75: lazy binding limited to old binaries; a new splash crash appeared

`apply_symbol_pointers()` now runs **only when the image has no LC_DYLD_INFO**,
so newer images keep their normal bind-stream results (the pass must not
overwrite them).

While re-testing the iPad build (quick start + sound patch) it now faults at
~3.4 s inside the splash with a jump to 0 whose caller is
`CXPlayerManager::Update` (0x1aae34+0xfc) - GLive/online code calling a null
callback.  Earlier runs of the same configuration reached the level, so this is
either a latent bug that the recent allocation/zeroing changes exposed, or a
timing-dependent path (GLive login) that the quick-start action now races.

### Round 76: GLive update was the flaky splash crash

`CXPlayerManager::Update` (0x1aae34) is the GLive/online subsystem; without a
network it ends up calling a null callback and takes the frame down a couple of
seconds into the splash (intermittently, which is why earlier runs sometimes got
past it).

`ZI_PATCH_GLIVE=1` replaces its entry with `return 0`.  With that patch the iPad
build runs the whole 2001-frame budget (~290 s, 454 presents) with **no fault**.

The black frames remain: brightness 113 at frame 60, 0.1 from ~frame 80 on.

### Round 77: centre coverage with bbox test

The centre probe now uses bounding-box containment (the barycentric version was
unreliable) and also reports alpha:

```
centre last@60 rgba=(1 1 1 1) tex=29 count=5 maxarea=196608   (bright)
```

so several triangles cover the centre and the last one is a white, textured quad
of a quarter-screen stripe (196608 = 768x256).  The black frames are the same
geometry with the final quad black.

Note: runs with `ZI_QUICK_START=1 ZI_PATCH_SND=1 ZI_PATCH_GLIVE=1` now survive
the splash reliably (one run reached the 2001-frame budget with 454 presents);
shorter runs (frame budget 400) can end after ~78 presents when the guest stops,
so frame counts vary between runs.

### Round 78: GL state is identical in bright and black frames

`ZI_TRACE_STATE=<present>` dumps scissor, depth mask, alpha test, colour mask,
blend and texture units at a given present:

```
state@50  scissor=0 [0,0 768x1024] depth_mask=0 alpha_test=0 color_mask=1111 blend=1 tex=00
state@120 scissor=0 [0,0 768x1024] depth_mask=0 alpha_test=0 color_mask=1111 blend=1 tex=00
```

Identical - so the black frames are not caused by a stuck enable/disable, a
zero colour mask, an empty scissor box or a lost texture unit.  Brightness in the
same runs drops from 113 to 1.6, so the difference is in *what* is drawn.

Given that the last triangle covering the centre is a black full-screen-stage
quad in black frames and white in bright ones, and depth writes are off, the
next thing to inspect is the draw order (a late background quad winning because
depth testing is disabled for it).

### iPhone: engine now initialises and draws - remaining fault inside drawView

**Diagnostic added.** `ZI_TRACE_IMPORTS=<max>` (in `iosruntime/src/hle.c`,
`hle_invoke`) logs every HLE import call in order, with its arguments, the value
it returned and the guest return address:

```
IMPCALL #706 _CFBundleGetMainBundle(...) = 01004150 lr=000284b4
IMPCALL #707 _CFBundleGetVersionNumber(...) = 00010000 lr=000284b8
```

**Root cause found and fixed.** During `applicationDidFinishLaunching:` the
iPhone build sends

```
-[MPMusicPlayerController iPodMusicPlayer]        <-- unrecognised, returned nil
```

which the port only implemented as `applicationMusicPlayer`.  Added to
`iosruntime/src/media.c`:

* `+iPodMusicPlayer` -> a shared `MPMusicPlayerController` instance;
* `-playbackState`, `-volume`, `-shuffleMode`, `-repeatMode` -> 0;
* `-setVolume:`, `-setShuffleMode:`, `-setRepeatMode`,
  `-begin/endGeneratingPlaybackNotifications` -> no-op.

**Result.** With that one import implemented the iPhone build goes from
"crashes in `-[EAGLView layoutSubviews]` a few ms after launch" to:

* OpenGL ES initialisation and real draw traffic
  (`glGetIntegerv`, `glVertexPointer`, `glColorPointer`, `glDrawElements`);
* resource loading (reads of 18 KB / 330 KB pack chunks);
* UI construction (`UILabel`, `OrientationViewController`) and the
  `-[EAGLView drawView:]` timer at 60 Hz;
* the launch sequence now matches the iPad build's (cutscene hand-off:
  `MPMoviePlayerController`, `CutSceneViewController`).

**Remaining blockers (evidence).**

1. The game never sends `-[EAGLContext presentRenderbuffer:]`, so no frame is
   presented (the run-loop counter reaches its budget but `plat_present` is
   never called; `frames/` stays empty).  The trace shows `EAGLContext`
   alloc/init/setCurrent and `renderbufferStorage:fromDrawable:` only.
2. A null call still occurs inside the draw path:
   `guest call 00029998 faulted (pc=0 lr=00028b38)`, where 0x29998 is
   `-[EAGLView drawView:]` (from the class dump).  The caller address
   0x28b38 falls in a region that does not disassemble cleanly as ARM or Thumb,
   so the next step is to dump the object/vtable used just before the call
   (watch `ZI_TRAP_PC0=1` plus a vtable dump) rather than guessing from the
   disassembly.

**Repro command.**

```
$env:ZI_DATA="work\hostdata_iphone"; $env:ZI_APP_DIR="work\iphone\Payload\ZombieInfection.app";
$env:ZI_EXE="work\iphone\Payload\ZombieInfection.app\ZombieInfection";
$env:ZI_WIDTH="320"; $env:ZI_HEIGHT="480"; $env:ZI_ROTATE="270";
$env:ZI_FRAMES="60"; $env:ZI_INSNS="40000000";   # always bound the run
& .\build_host_dev\zombie.exe
```

Note: without `ZI_INSNS` the interpreter runs until the frame budget, which can
take minutes - always bound it while bringing this build up.

### Round 79: depth is not the cause; iPhone gains the iPodMusicPlayer fix

* `ZI_NO_DEPTH=1` disables depth testing for every draw: the black frames stay
  black (last frame brightness 0.0), so the world is not being depth-rejected.
* The iPhone work landed (see the `### iPhone:` section): the missing
  `+[MPMusicPlayerController iPodMusicPlayer]` selector was returning nil and
  stalling the delegate; with it implemented the engine initialises, resources
  load and the game schedules `drawView:` at 60 Hz.  Two blockers remain there:
  no `presentRenderbuffer:` is ever sent, and a null call inside `drawView:`.
* `ZI_SKIP_LAYOUT=1` (skip our own `layoutSubviews` call) avoids that null call,
  confirming it is an ordering issue rather than a missing class.

### Round 80: iPhone drawView - the device-creation branch

`irr::createDevice` sits at 0x255b0 *inside* `-[EAGLView drawView:]`
(0x2535c-0x25748), reached only when a static flag read at 0x253e8 is non-zero;
when it reads zero the code takes the "device already exists" path and
dereferences `Application+0x28` (null) at 0x25408 - hence the jump to 0.

`ZI_PATCH_IPHONE=1` patches 0x253f0 to an unconditional branch to 0x25550 (the
creation path).  The null-deref disappears, but the run then faults executing
"Thumb" code at 0x342608 with `lr=1feef717` (a stack address), i.e. something in
the creation path jumps to a garbage pointer.  That is the next thing to chase.

### Round 81: what the bright frames actually show

Frame 76 of a level run (`work/tr_76.png`) is the **level intro composite**: the
3D street scene (buildings, a truck, fence) under a heavy grunge/nightmare
overlay - black distressed edges, white splatter, blood in the top-right corner,
and yellow text lines (the intro subtitles).  That overlay is the full-screen
textured quad the probes kept finding.

From present 79 on, the same layer turns into a **black cover** (vertex colour
0,0,0, alpha 1) and never lifts.  So the port is showing the intro's overlay
layer but the game never advances it to the "fade out reveal gameplay" state -
most likely a script/timeline driving that overlay's alpha that the port does
not run (no threads are created at all, so any deferred update path is suspect).

Also added: `ZI_TRACE_BLACK` (first all-black present with draw stats) and
`ZI_TRACE_TEXSET` (per-frame texture set changes) - both useful for the next
round, with the caveat that the texture-set log is noisy.

### Round 82: the black cover is CSSprite::PaintModule, twice per frame

`ZI_TRACE_DRAW=1` logs the guest return address of every viewport-covering
triangle.  A stack scan (the immediate `lr` is inside
`CCommonGLDriver::drawVertexPrimitiveList`) finds the game-level caller:

```
black fullscreen draw lr=0040a088 a=0.588235 tex=14
    [sp+312] = 00158470   -> CSSprite::PaintModule+0x3fc
```

So the black cover is a **sprite module** painted over the whole screen with
vertex colour black at **alpha 0.588**, texture 14 - and it is painted **twice per
frame** (counter over presents 8..38 shows exactly 2 each).

Two passes at 59% black leave only (1-0.588)^2 = 17% of the underlying picture,
which is why the level reads as black even though hundreds of world triangles are
still drawn.  The same code paints the grunge/subtitle overlay while the intro is
running; once the intro ends the game keeps calling it with a black colour and
never releases it.

Practical consequences for the port: the overlay is *not* a rendering bug, it is a
sprite whose state the game does not advance - consistent with the earlier finding
that `ScriptManager`'s fade statics stay at their idle sentinel.

### Round 83: the overlay's call chain, and a negative cinematic test

Watching the paint entry points gives the chain:

```
CSpriteInstance::Render (0x16b084)  -> CSSprite::PaintAFrame (0x1587d0)
     -> CSSprite::PaintModule (0x158074) -> CCommonGLDriver::drawVertexPrimitiveList
```

so the black cover is a **sprite instance** rendered by the scene, not a
post-process.  `ZI_PATCH_CINEMA=1` (forcing `ScriptManager::isInCinematic` to
return false) does **not** lift it - the last frame is still black with only the
subtitle text visible - so the cinematic flag is not the gate.

Important correction to Round 82: the per-frame counter only counted modules
covering >=90% of the viewport (2 per frame).  The sprite is actually painted as
a series of **strips** (e.g. 768x256 each), so the real number of 59%-black
passes per frame is higher - which explains brightness reaching ~0 rather than
the ~17% two passes would leave.

Next: count *all* black CSSprite modules per frame (drop the bbox filter, key on
the texture/colour instead) to get the true pass count, then find the sprite
instance that owns them.

### Round 84: the black screen is the cinematic narration, and all text is broken

Two conclusions this round:

1. **The black frames are a scripted cinematic step, not a rendering failure.**
   With `ZI_SKIP_BLACK=1` (all large black triangles dropped) the frames are
   *still* black apart from text, which means the 3D world is not being drawn at
   all there - the game has moved from "street + grunge overlay + subtitles" to
   "black + subtitles", i.e. narration.  The per-frame triangle counter confirms
   it is tiny (153 triangles/frame at the transition) and contains only 2 black
   quads, so the earlier "overlay stacking" theory is wrong.

2. **Every glyph renders as a diagonal slash** - visible both in the yellow
   intro subtitles and in the black narration screen.  That is the same bug that
   makes the Chinese buttons look blank.

   `CSSprite::PaintFModule` (0x1584d0) reads a **7-byte glyph record**
   (`idx*7`) with fields x = signed16 from bytes 0-1, y from bytes 2-3, and a
   page/dimension byte at +6 whose top two bits are folded into the UV.  If the
   port mis-reads that layout the quad degenerates into a streak, which is
   exactly what we see.

So the port is further along than the screenshots suggest: the level loads, the
intro plays, and the game is in its narration cinematic.  The visible blocker is
font/atlas decoding, not 3D rendering.

### Round 85: PVRTC constants are correct; the font lives in gll_font.pak

Checked the texture path before blaming it for the streaky glyphs:

* the GL constants in `swgl_internal.h` agree with iOS
  (0x8C00 RGB/4bpp, 0x8C01 RGB/2bpp, 0x8C02 RGBA/4bpp, 0x8C03 RGBA/2bpp), and the
  upload sizes the game passes match exactly (e.g. 0x8C02 at 1024x1024 = 524288
  bytes, 0x8C03 at 1024x1024 = 262144), so the decode path is fed correctly;
* every upload is `CompressedTexImage2D` - there is **no** uncompressed
  `glTexImage2D`/`glTexSubImage2D`, so the font atlas is PVRTC like the rest.

The font is stored in `gll_font.pak` (321 600 bytes) in the app bundle; it begins
with a small table of 32-bit values rather than a header magic, i.e. it is a
metrics/glyph table, and the atlas itself is one of the PVRTC textures.

Conclusion: the streaky glyphs are not explained by the PVRTC decoder or by the
format constants.  The next step is to decode the font atlas texture to a PNG and
look at it: if the atlas itself contains vertical strokes, the game is fine and
the text really is a stylised font; if it contains readable glyphs, the UV math in
`CSSprite::PaintFModule` is where to look.

### Round 86: the font atlas decodes correctly - the "slashes" are not text

`ZI_DUMP_TEXPNG=<dir>` writes every decoded texture as raw RGBA.  Converting them
shows the Chinese atlas is **perfect**: `id 26` (1024x1024, PVRTC) decodes to a
fully readable CJK font page containing the whole common-character set, so the
PVRTC decoder and the atlas itself are fine.

Tracing triangles that sample that atlas (`ZI_TRACE_GLYPH=26`) explains the
"streaky text":

```
glyph tri: xy=(735.1,787.0)(733.9,784.1)(711.2,774.9) uv0=(0,0)(0,0)(0,0) uv1=(0,0)...
```

These are **thin diagonal slivers about 1 px wide** with UVs pinned at (0,0) -
they are decorative scratch/particle quads that happen to use the font page as
their texture, not glyph quads.  So the yellow/white diagonal marks in the intro
and narration are an intentional visual effect, and "text renders as slashes" is a
misreading.

The CJK font is therefore available; the earlier blank Chinese buttons must come
from the menu simply not drawing that text (state/timing), not from the atlas.

### Round 87: the long run stays black - it is a stuck state, not a cutscene

A 4000-frame run was sampled: brightness is ~113 up to frame ~78 and then **0.0
from frame 240 through 515** (the run was stopped there).  With no text and no 3D
world, this is not a narration screen - the game is stuck on a black frame.

Two observations that matter for whoever picks this up:

* the physics imports are called tens of thousands of times and are **unimplemented**,
  each returning 0: `b2Island::Add(b2Body)` (20597 calls), `Hash(unsigned,unsigned)`
  (34805), `DistanceGeneric<...>` (12255), `b2MulT(b2XForm,b2Vec2)` (12642),
  `b2PolyAndCircleContact::GetManifolds` (43) and a few destructors;
* a naive `Hash` that returns a constant is still self-consistent for a hash map,
  but `b2Island::Add` returning garbage silently corrupts the contact solver.

So the plausible cause of "the game stops drawing and never comes back" is the
physics step failing (the scene graph / culling ends up with no visible nodes),
not the renderer.

### Round 88: three more Box2D imports implemented

Added to `cxx.c`:

* `b2MulT(const b2XForm&, const b2Vec2&)` - transpose(R) * (v - position), sret
  convention matching the existing `b2Mul`;
* `Hash(unsigned, unsigned)` - a proper 32-bit mix instead of the constant 0 the
  auto-stub returned (34 805 calls were all collapsing into one bucket);
* `b2PolyAndCircleContact::~` and `b2CircleContact::~` - no-ops.

After the change the exit summary no longer lists `Hash`, `b2MulT` or those
destructors.  Still unimplemented and heavily called:
`DistanceGeneric<...>` (9215), `b2Island::Add(b2Body*)` (15461),
`b2Island::Add(b2Contact*)` (426), `b2Body::GetLinearVelocityFromLocalPoint`
(852), `b2PolyAndCircleContact::GetManifolds` (59).

The black frame is unchanged by these fixes, so physics is *not* the trigger for
the world disappearing - but the island/contact stubs still return 0, so the
simulation itself is not trustworthy yet.

Note: runs are flaky in length (some stop after 2 presents, others reach 500+),
which makes A/B comparisons noisy; a deterministic run length is worth fixing
before further rendering work.

### Round 89: stability patches are now default-on (and what that fixed)

The "random run length" was self-inflicted: the GLive patch was only applied when
`ZI_PATCH_GLIVE` happened to be set, and without it the run dies at ~2 s in
`CXPlayerManager::Update`.  `ZI_PATCH_SND` and `ZI_PATCH_GLIVE` are now enabled by
default (`zi_opt_on()` - set the variable to `0` to disable one for diagnostics),
so a plain run is reproducible:

```
ZI_PATCH_SND: BaseSoundManager::play disabled (silent)
ZI_PATCH_GLIVE: CXPlayerManager::Update disabled
frame budget reached (601), 136 presents, no fault
```

With a reproducible run the triangle counter finally tells a coherent story:

```
present 56 : black=2  total=169
present 147: black=11 total=895
```

so the 3D world is **still being drawn** after the transition (895 triangles/frame,
up from 169) - the black image is a *cover*, not an empty scene.  Skipping
large black triangles (`ZI_SKIP_BLACK`) still leaves the frame black with only the
decorative slashes visible, so the cover is not one of those black-vertex quads.

`ZI_TRACE_FBO` shows the game binds **only FBO 1** (59 binds, never 0, never
another id) for the whole run, so presenting the wrong target is ruled out too.

### Round 90: the cover is textured, and its blend mode cannot darken

* `ZI_FLAT_TEX=1` (every texture flattened to red) turns the "black" frame fully
  red (mean rgb 255,25,24) - so the cover really is a **textured quad**, and the
  darkness comes from what the texture samples, not from a solid black fill.
* The cover draw reports `blend=1 src=0x302 dst=0x303` = `GL_SRC_COLOR` /
  `GL_ONE_MINUS_SRC_COLOR`, i.e. a multiply-style blend.  `blend_factor()` in
  `swgl_raster.c` maps those correctly, and with a **black** source colour
  (`s[ch] = 0`) the result is `0*src + 1*dst = dst` - it should leave the frame
  untouched.  So this particular sprite cannot be what makes the screen black.
* Vertex alpha on that quad is exactly 150/255 = 0.588235, a constant, so it is a
  fixed-strength overlay (a vignette), present in bright frames too.

Net: the cover geometry/blend are innocent; the blackness must come from a
different draw.  The next probe should sample the texture at the screen centre and
report the sampled colour *and* which texture id produced the darkest result -
`ZI_TRACE_GLYPH` already logs per-texture quads and can be pointed at the
remaining candidate ids (14, 16, 17 are the dark 1024x1024 pages).

### Round 91: the cover draws with a texture id that no longer exists

`ZI_TRACE_CENTR2=<present>` logs, for every triangle covering the screen centre,
the sampled texel and the texture state:

```
centr2: tex=90 found=0 0x0 px=0 texel=ffffffff rgba=(0 0 0 1)
```

So the black cover is a full-screen quad with vertex colour **black, alpha 1**,
bound to **texture id 90 which is not in the texture table at all** - the game
deleted it and keeps drawing with it.  `swgl_sample_texture()` returns white for
a missing texture (correct GL behaviour), and white * black = black, so the quad
paints solid black.

Two follow-up experiments, both negative:

* `ZI_KEEP_DELETED=1` (deletion keeps the pixels) - still black, which means the
  id is not merely emptied, it is gone from the table;
* `ZI_SKIP_MISSING_TEX=1` (do not draw triangles whose texture is missing) -
  still black with only the decorative slashes, so the 3D world is genuinely
  absent from the centre at that point even though ~895 triangles/frame are
  submitted.  Those triangles are therefore degenerate or off-screen.

That points the next investigation at the **model-view matrix / vertex transform**
after the transition (the projection matrix was already shown to be unchanged).

### Round 92: triangle degeneracy is not the difference

Added a per-frame degenerate counter (triangles whose screen bounding box is
smaller than 2x2 px):

```
present 56 : black=2  total=187 degen=114   (bright frame)
present 169: black=11 total=587 degen=340   (black frame)
```

The *proportion* is the same (~60% in both), so the world is not collapsing into
degenerate geometry after the transition - the earlier "the geometry must be
off-screen" hypothesis is not supported either.

Also checked: the modelview matrix sampled at present time is identity in both
cases (that is the 2D HUD pass, so it says nothing about the 3D pass).

Summary of what the black frame is, after 20+ rounds of elimination: a
full-screen quad with black vertex colour, alpha 1, bound to a texture id the
game has already deleted, painted twice per frame over a scene that keeps being
submitted with a normal triangle profile.  Everything else (fade, FBO, camera,
clear, viewport, copy, depth, GL state, blend factors, missing-texture skip,
degenerate geometry) has been ruled out with data recorded in this file.

### Round 93: cutscene view-controller selectors implemented (Vita-informed)

Reviewing the Vita port showed it plays the game's `.m4v` cutscenes and then
defers `MPMoviePlayerPlaybackDidFinishNotification`; the missing piece on our
side was the **view-controller** half of that flow.  Implemented in the UIKit HLE:

* `-presentMoviePlayerViewControllerAnimated:` (no-op),
* `-dismissMoviePlayerViewControllerAnimated` (no-op),

and on the media side:

* `+[MPMusicPlayerController iPodMusicPlayer]` (returns a shared object - the
  earlier fix had been lost in a sync),
* `-playbackState`, `-volume`, `-shuffleMode`, `-repeatMode`,
  `-begin/endGeneratingPlaybackNotifications`, the matching setters,
* movie-player `-setUseApplicationAudioSession:`, `-setMovieControlMode:`,
  `-playbackState`, `-duration`, `-currentPlaybackTime`,
  `-setCurrentPlaybackTime:`.

Result: the run has **no unresolved selectors left**, and the game now proceeds
past the cutscene to ~3.9 s where it hits a **host-side SIGSEGV** (exit 0xB00,
no guest fault line) after `NSTimer ... drawView:` is scheduled.  That is new
progress - previously the flow simply stalled on the black view.

So the immediate next task is to find that host crash (likely an unchecked
guest pointer in a path that is only reachable now).

### Round 94: the new host crash was caused by +iPodMusicPlayer returning an object

Bisected the SIGSEGV that appeared after the media work (exit 0xB00, no guest
fault, ~3.9 s in):

| uikit | media | result |
|---|---|---|
| new | old | runs (172 frames) |
| old | new | **crash after 7 frames** |
| new (only the `iPodMusicPlayer` accessor, returning a real object) | old | **crash after 7 frames** |

So the crash came from handing the guest a real `MPMusicPlayerController`
object for `+iPodMusicPlayer`; the iPad build never uses it and takes a bad path
when it exists.  The accessor now returns nil unless `ZI_IPOD_MUSIC=1` (the
iPhone build wants the object), which restores the iPad run (204 frames, no
fault) while keeping the code for the iPhone line.

Also kept: the harmless instance-level additions (`playbackState`, `volume`,
`shuffleMode`, `repeatMode`, notification toggles, movie-player
`setUseApplicationAudioSession:` / `duration` / `currentPlaybackTime`), which only
silence "unrecognized selector" noise.

Still open: `-[CutSceneViewController dismissMoviePlayerViewControllerAnimated]`
stays unresolved - `CutSceneViewController` is a **guest** class whose superclass
chain never reaches our host `UIViewController` stand-in, so registering the
method there does not help.  A guest-class fallback in the ObjC dispatch is the
place to fix it.

Measured cutscene parameters (for the video work): H.264 **Baseline** profile,
level 2.1, **480x320**, 33.7 s per clip, AAC audio - trivial for software
decoding, so NVDEC is not warranted.

### Round 95: guest-class selector fallbacks - zero unresolved selectors now

The ObjC dispatcher now answers, for receivers whose class chain never reaches
our host stand-ins (guest subclasses such as `CutSceneViewController` and the
guest NSString subclasses):

* `dismissMoviePlayerViewControllerAnimated`, `presentMoviePlayerViewControllerAnimated:`,
  `dismissModalViewControllerAnimated:` -> 0
* `stringByReplacingOccurrencesOfString:withString:` -> routed to the real
  implementation (`fnd_string_replacing`, exported from `fnd.c`)

After this a full run reports **no "unrecognized selector" lines at all**
(previously 4-5 per run).  The run is stable at ~175 frames, and the picture is
still black from ~frame 79 on, so the missing selectors were noise rather than the
cause of the black frame.

### Round 96: 3815 frames of evidence - the game stalls on the cutscene it cannot play

Ultra-long run (20000-frame budget, took 433 s):

* **3815 presented frames**, of which only **66 are bright**: frames 0-77 (level
  intro with the grunge overlay) and 607-609 (a full-white flash with black bars -
  a scene cut).
* From frame 610 to 3814 - **3200 consecutive black frames, ~50 minutes of wall
  clock** - the picture never comes back.
* Asset loading **finished at 22 s** (163 big reads, then nothing), so the black
  state is *not* "still loading".
* The loop keeps running: 3816 NSTimers, 27 009 ObjC messages, 3950 live objects
  at exit.  No fault, no unresolved selectors.

Interpretation: after the intro the game enters the **cutscene** and waits for
the video to actually play.  We stub `MPMoviePlayerController` to "finish
instantly", but the game evidently keeps its cutscene view (black) and never
advances - which matches the Vita port, whose `movie_play` really decodes and
displays the clip before posting the finish notification.

Conclusion: **video playback is not cosmetic, it is on the critical path.**
The clips are H.264 Baseline level 2.1 at 480x320, 33.7 s each - software decoding
is cheap, so the next milestone is a minimal H.264 Baseline decoder (or
libavcodec) plus a textured-quad blit through the existing software GL.

### Round 97: deferring the movie notification crashes the game's callback

Added `host_defer_notification()` / `host_notifications_tick()` (the equivalent of
the Vita port's `defer_notification`) and delivered the queued notifications from
`host_timers_fire()`, i.e. from the run loop rather than from inside
`-[MPMoviePlayerController play]`.

Result: the game **crashes at frame 8** (host SIGSEGV) as soon as the deferred
`MPMoviePlayerPlaybackDidFinishNotification` reaches its observer.  Delivering the
same notification synchronously (inside `play`) has always been harmless, so the
difference is purely *when* the callback runs: by the next run-loop turn the
cutscene observer is live and its callback takes a path the port cannot survive
(it is the code that would normally talk to the movie player while the clip is
playing).

Therefore the deferral is now behind `ZI_DEFER_MOVIE=1` (default: immediate, which
keeps the build stable at ~175 frames).  Fixing the cutscene callback is a
prerequisite for real video playback.

State of the cutscene question after this round: the game *does* want the movie to
play (see Round 96), and the callback that consumes the "finished" notification is
exactly what the port cannot satisfy yet.  Implementing playback (or faithfully
emulating its state transitions) is the unblocking step.

### Round 98: a real playback clock for cutscenes (behind ZI_MOVIE_CLOCK)

Implemented the "plausible player state" the cutscene callback needs:

* `m4v_duration_seconds()` - a minimal MP4 scan for `moov`/`mvhd` that returns the
  clip length (falls back to the measured 33.7 s when the URL cannot be decoded,
  because the guest passes an NSString our `host_cstr` does not always read);
* `g_movie_duration` / `g_movie_started` / `g_movie_playing` plus
  `media_tick()`, which posts `MPMoviePlayerPlaybackDidFinishNotification` once
  the clock elapses;
* `-duration`, `-currentPlaybackTime` (float, seconds), `-playbackState`
  (1 while playing, 0 after) now report those values instead of zero.

With `ZI_MOVIE_CLOCK=1` the log shows the clock starting
(`MPMoviePlayerController play: clock 33.70 s`) but the run **crashes at 522 ms**,
i.e. simply *not* delivering the immediate notification is enough to break the
game.  So the cutscene path is not satisfied by a clock alone - it genuinely
depends on the movie being shown.

Default behaviour is unchanged and stable (171 frames, no fault).  The clock code
stays behind the flag as the foundation for real playback.

### Round 99: cutscenes decoded offline (ffmpeg is available)

Rather than writing an H.264 decoder, the two cutscenes are now **pre-decoded on
the PC** by `tools/extract_cutscenes.ps1` (ffmpeg `scale=240:160 -r 15
-pix_fmt rgb565le`):

| clip | frames | size |
|---|---|---|
| cinematic_02_lab | 507 | 37.1 MB |
| cinematic_03_fin | 752 | 55.1 MB |

A sample frame (`work/cut_300.png`) shows the lab/operating-room scene decoding
correctly, so the pipeline works and the content is real.

Runtime status: `media_tick()` is now wired into the run loop, and the playback
clock (`ZI_MOVIE_CLOCK`) plus deferred notifications are in place, but the clock
alone still crashes the game at ~0.6 s - the cutscene callback genuinely wants the
picture on screen, not just a plausible player state.

Next step is therefore playback of the extracted frames: on `-play`, memory-map
the clip, upload frame N as a texture (or blit it straight into the software
framebuffer) scaled to the cutscene view, advance N with the clock, and post the
finish notification after the last frame.

### Round 100: cutscene playback works and unblocks the game

The runtime now plays the pre-decoded clips (`ZI_MOVIE_VIDEO=1`,
`ZI_CUTSCENE_DIR=<dir>`):

* `-play` picks the clip from the ordered list (this build never calls
  `initWithContentURL:`, so the URL-based path could not be used);
* `media_tick()` derives the frame index from the wall clock at 15 fps,
  `media_overlay_tick()` (called from `swgl_present`) blits it RGB565->RGBA into
  the current software-GL target, scaled to fit and centred;
* after the last frame the layer posts `MPMoviePlayerPlaybackDidFinishNotification`
  and closes the clip.

Measured log:

```
[  2667 ms] cutscene ready: work/frames_cut/cinematic_02_lab.rgb565 (507 frames)
[  2667 ms] MPMoviePlayerController play: playing 507 decoded frames
[ 40889 ms] cutscene finished (frames exhausted)
[ 50275 ms] big fread ... / NSTimer ... drawView:      <- the game resumed loading
```

**This is the first time the game moves past the cutscene**: after it finishes the
engine goes back to reading assets and scheduling `drawView:` again.

Two follow-ups:
1. the run still ends with a host SIGSEGV later on (exit 0xB00);
2. the cutscene is not *presented* (the guest stops calling `presentRenderbuffer:`
   while the movie plays), so the port has to force a present itself each frame
   while a clip is active - otherwise the user sees nothing even though the blit
   happens.

### Round 101: the cutscene is now visible (sizing still wrong)

`media_tick()` forces a `swgl_present()` whenever the clip advances, because the
guest stops calling `-presentRenderbuffer:` while a movie plays.

The clip does appear now (`work/c5_13.png`): the frame is visible, but it is drawn
into a **narrow vertical band** in the middle of the screen instead of filling it,
and the game's own title art is still visible either side.  So two things remain:

* `media_overlay_tick()` uses `swgl_target()` dimensions, which at that moment are
  not the 768x1024 present surface - the band suggests it scaled against a much
  smaller target;
* the forced present happens while the guest is still on the previous frame, so
  the composite mixes the old game image with the new clip.

Fix direction: blit into the *default* colour buffer (`swgl_color_buffer()` /
`swgl_width()` / `swgl_height()`), and force the present only from the point in
the frame where the guest has finished drawing (or mark the whole surface opaque
first).

### Round 102: overlay now targets the default colour buffer - picture is clean

`media_overlay_tick()` was rewritten to blit into `swgl_color_buffer()` sized by
`swgl_width()/swgl_height()` (the surface the presenter shows) instead of the
bound render target, and it clears the rest to black first so nothing from the
previous game frame shows through.

`work/c6_13.png` is the result: the **title screen renders full screen and
correctly** (no more bands or mixed frames), which also confirms the presenter
path is healthy once the overlay stops fighting it.

Remaining: the run still ends with a host SIGSEGV (exit 0xB00) fairly early, and
the cutscene frames themselves have not yet been captured on screen (the frames we
can dump are from before the clip starts).  Next: confirm the clip is visible
during playback and then chase that crash.

### Round 103: debugger status on this machine

* WinDbg is installed (`C:\Program Files\WindowsApps\Microsoft.WinDbg_1.2612.1001.0_x64__...`),
  but launching its `cdb.exe` from the agent's sandbox fails with
  `0x80070057 (E_INVALIDARG)` - the WindowsApps package cannot be started from
  this context.
* An in-process **vectored exception handler** was added to `main_host.c`
  (`AddVectoredExceptionHandler`): it prints the exception code, the faulting
  address relative to the module base and a frame-pointer walk.
  It does **not** fire for this crash, and the log simply stops after the last
  `NSTimer created ... drawView:` line without the runtime's usual shutdown
  messages - so the process is going down in a way that bypasses both the handler
  and the normal exit path (or stderr is lost with it).

To get the stack, run WinDbg **manually** (outside the sandbox):

```
cdb -g -G -c "g; kb; q" -- build_host_dev\zombie.exe
```

with `ZI_DATA`, `ZI_QUICK_START=1`, `ZI_MOVIE_VIDEO=1`,
`ZI_CUTSCENE_DIR=work/frames_cut` in the environment.  The binary is built with
DWARF, so the addresses can also be resolved with
`addr2line -e build_host_dev\zombie.exe -f -C <addr>`.

### Round 104: why the in-process crash reporting does not fire

Tried every in-process route to get the fault location, all negative:

| attempt | result |
|---|---|
| `AddVectoredExceptionHandler` | never called |
| `sigaction(SIGSEGV/SIGBUS/SIGABRT, SA_SIGINFO)` | never called |
| deliberate `*(int*)8 = 1` with `ZI_TEST_CRASH=1` | still exit 2816, no report |
| `-fsanitize=address` build | link fails (no libasan in this msys2 gcc) |

`2816 == 11 << 8`, i.e. the msys wait status for **signal 11 (SIGSEGV)** - so the
crash is real, but the msys/Cygwin runtime bypasses both the Win32 vectored
handler and POSIX signal handlers (even for a deliberate null write).  This is an
environment property, not something the port can work around.

Conclusion: the stack has to come from a real debugger.  On this machine WinDbg is
installed but its `cdb.exe` cannot be started from the agent sandbox
(`0x80070057`), so it needs to be run manually:

```
cdb -g -G -c "g; kb; q" -- build_host_dev\zombie.exe
```

with `ZI_DATA`, `ZI_QUICK_START=1`, `ZI_MOVIE_VIDEO=1`, `ZI_CUTSCENE_DIR` set.
`ZI_TEST_CRASH=1` reproduces a guaranteed fault for verifying the debugger setup,
and the binary carries DWARF so `addr2line -e build_host_dev\zombie.exe -f -C` maps
any address back to a source line.

### Round 105: the crash follows the cutscene playback, not the forced present

Isolated the two suspects:

* the forced `swgl_present()` is now opt-in (`ZI_MOVIE_PRESENT=1`) - **the crash
  persists without it**, so re-entrant presenting is not the cause;
* with `ZI_MOVIE_VIDEO=1` the run dies at ~19.8 s, i.e. **during** the 33.8 s clip
  (it never even reaches "cutscene finished"); without clip playback the same
  configuration runs 170+ frames happily.

So the fault is inside the playback path itself.  The remaining candidates, in the
order worth checking next:

1. `media_tick()` fires from `host_timers_fire` many times per second and does
   `fseek`/`fread` on a shared `FILE*` plus a full-screen `memset`-style clear of
   the default colour buffer each time - a prime suspect for a stack/heap problem
   under the guest's recursion depth;
2. the overlay writes `swgl_color_buffer()` while the guest may be mid-frame in a
   draw call (the timer can fire inside guest code), i.e. re-entrancy again but on
   the colour buffer rather than on `swgl_present`.

Cheap experiment for the next session: make `media_tick()` only advance an index
(no I/O, no blit), and do the blit exclusively from `swgl_present`.  If the crash
disappears, the timer-context I/O is the culprit.

Debugger note: in-process handlers cannot catch this under msys (see Round 104),
so the stack still needs `cdb`/WinDbg run manually.

### Round 106: what actually precedes the crash

Breadcrumbs (`ZI_TRACE_MOVIE=1`) show the playback path itself is healthy:

```
[ 1072 ms] overlay_tick #1 idx=0 w=768 h=1024
[ 1210 ms] media_tick #1 playing=1 idx=0
[ 3067 ms] media_tick #21 playing=1 idx=36      <- 15 fps as intended
```

and two kill-switch tests rule out the rendering side:

* `ZI_NO_CUT_BLIT=1` (skip the overlay blit) - **still crashes**
* `ZI_MOVIE_PRESENT=0` (no forced present) - **still crashes**

So the fault is triggered by **merely not delivering `PlaybackDidFinish` immediately**.
Tracing the ObjC traffic (`ZI_TRACE_OBJC=1`) right before death shows a file-write
sequence, not movie calls:

```
-[NSFileManager fileExistsAtPath:]
-[NSDate date] / -[NSDateFormatter stringFromDate:]
-[NSString writeToFile:atomically:encoding:error:]
-[NSString stringByReplacingOccurrencesOfString:withString:]
-[NSString release]
```

The guest-class fallback in the dispatcher used to route that last selector into the
host implementation for objects we do not own; that has been made safe (it returns
the receiver when the class is unknown), but the crash persists, so the fault is
further along that save-path/teardown sequence.

Next: instrument the save path (`writeToFile:`, `NSDateFormatter`,
`stringByReplacingOccurrencesOfString:withString:` on guest strings) - the crash
happens while the game persists state after the cutscene starts.

### Round 107: correction - the ObjC trace tail is not the crash point

`ZI_TRACE_OBJC` only logs the **first 400 messages** (`g_msgs < 400`), so the
"last lines" seen in Round 106 are simply message #400, not what the game was doing
when it died.  That clue is void, and neutralising
`stringByReplacingOccurrencesOfString:withString:` everywhere
(`ZI_SAFE_STRING=1`) does not stop the crash either.

Established so far, with kill-switch tests:

| variable | effect on the crash |
|---|---|
| `ZI_NO_CUT_BLIT=1` | still crashes |
| `ZI_MOVIE_PRESENT=0` | still crashes |
| `ZI_SAFE_STRING=1` | still crashes |
| `ZI_MOVIE_VIDEO=0` (finish notification delivered immediately) | **no crash** |

So the trigger is precisely "the game is told the movie is still playing": the code
it runs while waiting is what faults.

Proper next step is a **ring buffer of the last N ObjC messages** (flushed to disk),
not a first-N trace - that will show the real tail of the sequence without a
debugger.

### Round 108: true tail of the ObjC traffic (ring buffer)

Added `ZI_TRACE_OBJC_RING=1`: a 64-entry ring of the last dispatched messages,
rewritten to `work/objc_tail.txt` every 4 messages.  With it the real end of the
sequence is visible:

```
-[NSString writeToFile:atomically:encoding:error:]
-[NSString alloc]
-[NSString initWithFormat:]
-[NSString stringWithUTF8String:]
-[NSString stringByReplacingOccurrencesOfString:withString:]
-[NSString release]
-[?  stringByReplacingOccurrencesOfString:withString:]   <- unknown receiver class
```

Two follow-ups were tried against that tail, neither stops the crash:

* validating the receiver with `gmem_valid()` before dereferencing it;
* `ZI_SAFE_STRING=1`, which returns the receiver for every caller.

Since no `guest call ... faulted` line is ever printed, the fault is host-side, and
it happens *around* that unknown-class message - either inside the dispatch of it or
in the guest code immediately after it.  That is the exact place to put a debugger
breakpoint when `cdb` can be run.

### Round 109: CRASH FIXED - it was a use-after-free in `objc_release`

The ring-buffer trace ended on `-[? stringByReplacingOccurrencesOfString:withString:]`
whose receiver class could not be resolved (`?`).  A receiver whose class pointer
does not resolve is the signature of a **freed object**, and the message right
before it was `-[NSString release]`.

`objc_release()` freed the guest storage as soon as the refcount hit zero.  Our
retain/release bookkeeping is an approximation, so the guest keeps using objects we
have already freed; the dangling class pointer then makes the dispatcher walk
garbage and the process dies with SIGSEGV - with no guest fault line, which is why
every in-process handler looked "dead".

Fix: `objc_release()` no longer returns the storage to the heap (leak instead of
dangling).  `ZI_KEEP_OBJECTS=0` restores the strict behaviour for comparison.

Result, same command line that used to die at ~4 s:

```
[   480 ms] MPMoviePlayerController play: playing 507 decoded frames
[ 35906 ms] cutscene finished (frames exhausted)
[host] runtime exited with 0            <- no crash, 597-800 frames
```

Remaining: the picture is still the black subtitle screen during/after the cutscene;
the forced `swgl_present()` path (`ZI_MOVIE_PRESENT=1`) runs without crashing now but
the blitted frames do not show, so the presentation point still needs work.

### Round 110: blit targets the bound surface; frames still not visible

`media_overlay_tick()` now picks its destination from `swgl_target()` (falling back
to `swgl_color_buffer()`, i.e. the default framebuffer), because the game renders
into its own FBO and writing to the default buffer only is invisible.  The forced
`swgl_present()` is enabled by default now that the use-after-free is fixed
(`ZI_MOVIE_PRESENT=0` disables).

Run result: stable, 684 frames, exit 0, but the frames sampled during the movie
(200, 400, 700) are still the black subtitle screen with the decorative slashes.
Bright ranges over the whole run are `21-24, 41-42, 47-105, 465-467` - i.e. only
the intro and one flash, so the blitted clip is reaching neither surface the
presenter shows.

Next: verify at runtime which surface `swgl_present()` actually reads (log
`swgl_target()` vs `swgl_color_buffer()` and the FBO id at that moment) - the clip
blit needs to land in exactly that buffer.

### Round 111: the blit IS landing in the presented buffer

`ZI_TRACE_BLIT=1` prints the destination each time the overlay runs:

```
blit #1  dst=0x...0010 768x1024 target=0x...0010 768x1024 default=0x...0010 fbo=1
blit #21 dst=0x...0010 768x1024 target=0x...0010 768x1024 default=0x...fce0010 fbo=1
```

`dst` == `target` == the colour attachment the presenter reads when `cur_fbo != 0`,
at the correct 768x1024 size, and `swgl_present()` does read `g_gl.target.color` in
that case.  So the write target is right - the frames are simply not on screen,
which means either the presenter copies the pixels before the overlay runs, or the
guest redraws over them in the same present.

Next experiment: move the `media_overlay_tick()` call to the very start of
`swgl_present()` (before `pixels` is captured) and, if that is still black, place it
after the rotation copy instead.

### Round 112: the cutscene is on screen

Root cause of the invisible clip: `media_overlay_tick()` was called **after**
`swgl_present()` had already captured `pixels` and started the frame, so the blit
landed in the buffer but was consumed by the next present only after the guest had
redrawn over it.

Moving the call to the **start of `swgl_present()`** (before `pixels` is captured)
fixes it.  `work/m_150.png` shows the lab cutscene on screen: the operating room,
surgeon, lamps - correct content, centred with black bars.

Status now: the port boots, shows the Chinese menu, loads the level, plays the
cutscenes on screen, and returns to the engine afterwards without crashing.

### Round 113: cutscene renders full screen and upright

The presenter rotates the portrait drawable by 270 degrees, so the landscape clip
had to be **pre-rotated** in the overlay.  `media_overlay_tick()` now samples the
source rotated 90 degrees and fits it to the height, clearing the rest to black.

`work/best.png` shows the result: the laboratory cutscene filling the frame with
thin letterbox bars, correct orientation, correct content.

That completes the cutscene pipeline: decode offline (ffmpeg) -> play from the
media layer -> blit pre-rotated before the presenter captures the frame.

## What has not been exercised yet

* Gameplay rendering beyond the language menu (the splash and the menu now
  render and match the iPad; the software renderer passes its own test suite:
  lit textured cube, FBO round-trip, PVRTC, blending).
* Touch selection in the menu - see the missing engine singleton above.
* OpenAL streaming by the engine.
* Save files (`Documents/` redirection is implemented in the platform layer).
* Video cutscenes (MPMoviePlayer is a stub that finishes immediately).
* Physical input mapping to the game's touch HUD.

## Verified build artifacts

| Artifact | Size | Validation |
|---|---|---|
| `build_nx/zombieinfection.nro` (deploy to `sdmc:/switch/zombieinfection_nx/`) | 793 218 B | `tests/check_nro.py`: NRO0 magic, 3 segments, ASET, NACP "Zombie Infection" |
| `build_nx/smoke.nro` | 246 867 B | platform smoke test |
| `build_host_dev/zombie.exe` | — | boots the guest as described above |
