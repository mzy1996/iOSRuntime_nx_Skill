# Building iOSRuntime_nx

`iOSRuntime_nx` runs the 32-bit iOS build of *Zombie Infection* on two targets:

| target | product | purpose |
| --- | --- | --- |
| Windows host (`host`) | `build_host/zombieinfection_host.exe` | automated testing, frame dumps, WAV capture |
| Nintendo Switch (`nx`) | `build_nx/zombieinfection.nro` | the actual homebrew |

Both are produced from one source tree through two CMake projects that share
`cmake/sources.cmake`:

```
CMakeLists.txt          host project (default) + dispatcher
CMakeLists.nx.txt       Switch project (included when IOSRT_TARGET=nx)
cmake/sources.cmake     source lists shared by both
tools/build_host.ps1    one-command host build
tools/build_nx.ps1      one-command Switch build
tests/                  platform smoke tests + NRO validator
```

`CMakeLists.txt` selects the Switch project automatically when the devkitPro
toolchain is in use (`CMAKE_SYSTEM_NAME == NintendoSwitch`), so the only
difference between the two configure commands is the toolchain file.

All targets are compiled as **C11** (`C_STANDARD 11`) with GNU extensions
enabled, i.e. `-std=gnu11`: the runtime core uses `strdup`/`strnlen`, which
strict `-std=c11` hides on both newlib and mingw-w64. Compile flags are
`-O2 -g -Wall -Wextra -Wno-unused-parameter` plus the devkitPro toolchain flags
on Switch (`-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft`,
`-ffunction-sections -fdata-sections`, `-fPIE -specs=switch.specs`, `-lnx -lm`).

> **Current state of the tree:** the platform layer (`platform_host.c`,
> `platform_nx.c`, `log.c`) is complete and its smoke targets build and run.
> The runtime core (`cpu_*.c`, `hle.c`, `fnd.c`, `objc.c`, `uikit.c`, `cg.c`,
> `openal.c`, `swgl_*.c`, `game/zombieinfection/*`) is still being written, so
> the *full* targets are configured but do not compile yet. Both build scripts
> therefore build the platform smoke targets first, print their artifacts, and
> then report the full-runtime build status. `-Smoke` skips the full target
> entirely; the scripts exit non-zero if the full target fails.


---

## 1. Requirements

* **devkitPro** in `C:\devkitPro` (or set `IOSRT_DEVKITPRO` / `DEVKITPRO` to
  the Windows path):
  * devkitA64 + libnx (Switch compiler, `elf2nro`, `nacptool`),
  * msys2 `usr/bin/cmake.exe` (4.x) and `ninja.exe`,
  * msys2 `mingw64/bin/gcc.exe` (x86_64-w64-mingw32, GCC 16) for the host.
* **PowerShell 5.1+** (the build scripts).
* **Python + pillow** only to regenerate the icon
  (`work\.venv\Scripts\python.exe` has both).

The devkitPro Switch CMake modules **refuse to run under a native Windows
CMake** (`dkp-initialize-path.cmake` aborts when `CMAKE_HOST_WIN32`), so
always use `C:\devkitPro\msys2\usr\bin\cmake.exe`. It reports
`CMAKE_HOST_SYSTEM_NAME=MSYS`, which is what the modules expect. That CMake
build only understands MSYS paths, therefore the scripts convert every path
with `cygpath -u` (e.g. `J:\work\repo` becomes `/j/work/repo`) and export
`DEVKITPRO`/`DEVKITA64` in MSYS form (`/opt/devkitpro`,
`/opt/devkitpro/devkitA64`).

`mingw64\bin` must be on `PATH` when compiling host code: `cc1.exe` lives in a
sub-directory and needs its DLLs, otherwise GCC dies with exit code 1 and no
diagnostics (`STATUS_DLL_NOT_FOUND`). The scripts prepend it.

---

## 2. Host build (Windows `.exe`)

```powershell
.\tools\build_host.ps1 -Clean          # platform smoke tests + full runtime (when it compiles)
.\tools\build_host.ps1 -Clean -Smoke   # only the platform smoke tests
.\tools\build_host.ps1 -Debug          # CMAKE_BUILD_TYPE=Debug (keeps symbols)
```

Equivalent manual command (note the MSYS paths):

```powershell
$env:PATH = "C:\devkitPro\msys2\mingw64\bin;C:\devkitPro\msys2\usr\bin;$env:PATH"
C:\devkitPro\msys2\usr\bin\cmake.exe -S /j/.../ZombieInfection_NX `
    -B /j/.../ZombieInfection_NX/build_host -G Ninja `
    -DCMAKE_C_COMPILER=/opt/devkitpro/msys2/mingw64/bin/gcc.exe `
    -DCMAKE_BUILD_TYPE=Release -DIOSRT_TARGET=host -DIOSRT_BUILD_SMOKE=ON
C:\devkitPro\msys2\usr\bin\cmake.exe --build /j/.../ZombieInfection_NX/build_host
```

Artifacts in `build_host/`:

| file | target |
| --- | --- |
| `smoke.exe` | `tests/host_smoke.c` + `platform_host.c` + `log.c` |
| `path_smoke.exe` | `plat_path()` mapping test (`tests/path_smoke.c`) |
| `zombieinfection_host.exe` | full runtime — only when `game/zombieinfection/main_*.c` exists |

### Options

| option | default | meaning |
| --- | --- | --- |
| `IOSRT_TARGET` | `host` | `host` or `nx` |
| `IOSRT_BUILD_SMOKE` | `ON` | build `smoke` / `path_smoke` (`smoke.nro` on Switch) |
| `IOSRT_BUILD_FULL` | `ON` | build the full runtime; skipped with a status line while `game/zombieinfection/main_*.c` does not exist |

The scripts build `smoke`/`path_smoke` (host) or `smoke_nro` (Switch) first and
on their own, so a broken runtime core never blocks the platform layer's
artifacts; the full target is then attempted and its result reported.

### Running

```powershell
cd build_host
.\smoke.exe --frames 3      # 3 PPM frames in data/frames, exits 0
.\path_smoke.exe            # verifies the guest path mapping table
.\smoke.exe                 # 3 frames, no dump (or IOSRT_SMOKE_FRAMES=1200)
```

The host backend is **headless**: it never opens a window. Outputs under
`build_host/data/` (created automatically):

```
data/log.txt                  stdout mirror, appended, flushed per line
data/frames/frame_00001.ppm   P6 PPM per presented frame (with --frames)
data/audio.wav                PCM16 stereo WAV (harmonic sink, no playback)
data/Documents/               guest Documents redirection
data/saves/                   created for parity with the Switch layout
```

### Runtime options (CLI takes precedence over environment)

| CLI | environment | effect |
| --- | --- | --- |
| `--app <dir>` | `IOSRT_APP_DIR` | extracted `.app` bundle |
| `--data <dir>` | `IOSRT_DATA_DIR` | writable directory (default `<exe dir>/data`) |
| `--frames N` | `IOSRT_MAX_FRAMES` | stop with `exit(0)` after N frames; **also enables PPM dumping** |
| `--dump-frames` | `IOSRT_DUMP_FRAMES=1` | enable PPM dumping (`=0` disables it for a bounded run) |
| `--arena MB` | `IOSRT_ARENA_MB` | arena size hint (default 512 MB) |
| `--width N` `--height N` | `IOSRT_WIDTH` `IOSRT_HEIGHT` | guest framebuffer size hint |
| `--flip-frames` / `--no-flip-frames` | `IOSRT_PPM_FLIP` | flip PPM rows (see the note below) |
| `--trace` | `IOSRT_TRACE=1` | verbose boot logging (`LOG_DEBUG`) |
|  | `IOSRT_LOG_LEVEL` | `trace|debug|info|warn|error|none` |

A host `main_*.c` does not have to duplicate the parser: `platform_host.c`
exports these helpers (declare them `extern` in the caller — `platform.h`
stays untouched):

```c
const char *plat_host_app_dir(void);        /* absolute, trailing slash */
const char *plat_host_data_dir(void);       /* absolute, trailing slash */
int         plat_host_max_frames(void);
int         plat_host_dump_frames(void);
uint32_t    plat_host_arena_mb(void);
int         plat_host_guest_width(void);
int         plat_host_guest_height(void);
```

`plat_init(NULL)` is valid and uses the CLI/environment values; passing an
`IosrtConfig` overrides the corresponding fields.

### Guest path translation (`plat_path`)

| guest path | host path |
| --- | --- |
| `Documents/save.dat`, `/Documents/save.dat`, `.../Documents/save.dat` | `<data>/Documents/save.dat` |
| `.../ZombieInfectioniPadUS.app/Info.plist`, `ZombieInfectioniPadUS.app/...` | `<app>/Info.plist` |
| `.../ZombieInfectioniPadUS.app` | `<app>/` |
| `file://...`, `file://localhost/...` | prefix stripped, then the rules above |
| `data.pack` (exists in the bundle) | `<app>/data.pack` |
| `data.pack` (not in the bundle) | `<data>/data.pack` |

`Documents` wins over `.app` because iOS hands out
`<bundle>/Documents/...` from some APIs but the directory is writable; the
bundle must stay read-only. `..` components are collapsed and can never
escape the roots (checked by `path_smoke.exe`).

---

## 3. Switch build (`zombieinfection.nro`)

```powershell
.\tools\build_nx.ps1 -Clean          # full runtime if it exists, plus smoke test
.\tools\build_nx.ps1 -Clean -Smoke   # only smoke.nro
.\tools\build_nx.ps1 -Debug          # console enabled (IOSRT_NX_CONSOLE=ON)
```

The script exports `DEVKITPRO`/`DEVKITA64` in MSYS form and configures with
`-DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/Switch.cmake` (converted from
`C:\devkitPro\cmake\Switch.cmake`).

Artifacts in `build_nx/`:

| file | meaning |
| --- | --- |
| `smoke.nro` | platform smoke test (gradient until Plus, L+R+Minus exits) |
| `zombieinfection.nro` | full runtime — once `game/zombieinfection/main_*.c` exists |
| `zombieinfection.nacp` | name "Zombie Infection", author "iOSRuntime_nx", version "1.0.0" |

Options: `IOSRT_BUILD_FULL` (ON), `IOSRT_BUILD_SMOKE` (ON), `IOSRT_NX_CONSOLE`
(default ON for `Debug`, OFF for `Release`).

### Deployment

```
sdmc:/switch/zombieinfection_nx/zombieinfection.nro  <- copy build_nx/zombieinfection.nro
sdmc:/switch/zombieinfection_nx/smoke.nro                            <- optional, for the smoke test
sdmc:/switch/zombieinfection_nx/                     <- created by the runtime at boot
sdmc:/switch/zombieinfection_nx/app/                 <- extracted ZombieInfectioniPadUS.app
sdmc:/switch/zombieinfection_nx/saves/
sdmc:/switch/zombieinfection_nx/logs/log.txt         <- boot log, streamed while running
```

Launch from hbmenu (or `nxlink -s build_nx/zombieinfection.nro` for stdio).
Hold **L + R + Minus for one second** to exit cleanly
(`iosrt_request_exit(0)`).

### Video

One 1280x720 `Framebuffer` (`PIXEL_FORMAT_RGBA_8888`, 2 buffers,
`framebufferMakeLinear`) on `nwindowGetDefault()`; the compositor scales it to
1080p when docked. The guest image is blitted on the CPU:

* aspect ratio preserved, centred, letterbox cleared to black,
* integer upscale (`k = min(1280/sw, 720/sh)`) when `k >= 2`: one expanded row
  is `memcpy`'d `k` times (memory-bandwidth bound),
* otherwise fractional nearest-neighbour with a precomputed column map
  (320x480 -> 480x720 fills the screen height),
* `IOSRT_NX_FILTER=bilinear|sharp` selects the optional filtering path
  (bilinear with a contrast-boosted fractional weight), default is nearest.

The guest buffer is **top-left origin and is not flipped** — exactly as
`platform.h` specifies. A 320x480 -> 960x540 blit is ~518k output pixels with
one load and one store per pixel plus a row buffer; it is expected to land well
inside the 8 ms budget on the A57, but it has **not been measured on hardware
here** (see "Verification limits").

`bool plat_screen_to_guest(int sx, int sy, int *gx, int *gy)` maps a screen
pixel to guest framebuffer coordinates (it returns false outside the image);
declare it `extern` in the UIKit HLE. `PlatInput.touch_x/touch_y` are in
**screen** pixels (0..1279 / 0..719) for the same reason.

### Audio

`audout` at 48000 Hz stereo PCM16. Three 1024-frame buffers (4 KiB each,
page-aligned `memalign`), submitted from the render thread: `plat_audio_write`
resamples the guest rate with linear interpolation
(`step = guest_rate / 48000`, one source-frame delay) and submits a buffer when
it is full or 3/4 full (~16-21 ms latency). If all buffers are in flight the
samples are dropped and counted (`logs` mention them at most once per second);
`plat_audio_close` submits the partial buffer and calls `audoutExit`.

### Input

`padConfigureInput(1, HidNpadStyleSet_NpadStandard)` + `padInitializeDefault`
(maps Pro Controller and handheld Joy-Cons), `padUpdate`/`padGetButtons`,
`padGetStickPos`, and `hidGetTouchScreenStates` for the front touch.
`PLAT_BTN_HOME`/`PLAT_BTN_CAPTURE` are always 0: on this libnx those are
`HidSystemButton`, not `HidNpadButton` bits.

---

## 4. Verified commands and outputs

Environment: Windows, `C:\devkitPro` (devkitA64 GCC 15.1.0 / libnx 4.x-next,
msys2 CMake 4.0.2, Ninja 1.13.2, mingw64 GCC 16.2.0).

### Host

```
PS> .\tools\build_host.ps1 -Clean -Smoke
== configure (Release) ==
-- iosrt: host build with /opt/devkitpro/msys2/mingw64/bin/gcc.exe
-- iosrt: smoke test ................................ enabled
-- iosrt: full runtime ............................... disabled (IOSRT_BUILD_FULL=OFF)
== build (platform smoke targets) ==
== build (all targets) ==
ARTIFACT: ...\build_host\smoke.exe (164583 bytes)
ARTIFACT: ...\build_host\path_smoke.exe (162373 bytes)
```

```
PS> cd build_host; .\smoke.exe --frames 3
[       0 ms] I [host] iOSRuntime_nx host backend 1.0.0
[       0 ms] I [host] frames    : dumping PPM (max 3, flip off)
smoke: audio open at 44100 Hz, wrote 882 frames, free=1048576
[      14 ms] I [present] reached max_frames=3, exiting
[      15 ms] I [host] shutdown: 3 frames presented, 0.019 s elapsed
PS> $LASTEXITCODE
0
PS> Get-ChildItem data\frames
frame_00001.ppm  460815 bytes
frame_00002.ppm  460815 bytes
frame_00003.ppm  460815 bytes
```

460815 bytes = 15-byte `P6\n320 480\n255\n` header + 320*480*3, verified with
pillow (`PPM 320x480 RGB`; pixel (10,10) is dark, (310,470) is bright, i.e.
upright). `data/audio.wav` is a valid 44-byte-header WAV: `wave` reports
`2 ch, 44100 Hz, 16 bit, 882 frames (20.0 ms)`.

`path_smoke.exe` prints one line per mapping and ends with
`path_smoke: all path mappings ok` (exit 0).

FPS reporting (once per second) was exercised with
`IOSRT_SMOKE_FRAMES=1200 .\smoke.exe`:

```
[    1001 ms] I [present] frame 506  505.1 fps  1.98 ms/frame  (320x480)
[    2003 ms] I [present] frame 999  492.3 fps  2.03 ms/frame  (320x480)
smoke: ok, 1200 frames presented
```

### Switch

```
PS> .\tools\build_nx.ps1 -Clean -Smoke
DEVKITPRO=/opt/devkitpro DEVKITA64=/opt/devkitpro/devkitA64
== configure (Release) ==
-- iosrt: Switch build with /opt/devkitpro/devkitA64/bin/aarch64-none-elf-gcc.exe (console=OFF)
-- iosrt: smoke test ................................ enabled
-- iosrt: full runtime ............................... disabled (IOSRT_BUILD_FULL=OFF)
== build (platform smoke target) ==
== build (all targets) ==
ARTIFACT: ...\build_nx\smoke.nro (246867 bytes)
deploy: copy ...\build_nx\smoke.nro to sdmc:/switch/zombieinfection_nx/ and launch it from hbmenu
```

```
PS> work\.venv\Scripts\python.exe tests\check_nro.py build_nx\smoke.nro --expect-name "Zombie Infection"
header layout   : current switch-tools (magic at 0x10, HOMEBREW marker)
magic           : b'NRO0' (0x304F524E) at 0x10
nro size field  : 0x34000 (212992 bytes)
segment 0       : offset 0x00000000 size 0x00028000
segment 1       : offset 0x00028000 size 0x00007000
segment 2       : offset 0x0002F000 size 0x00005000
bss size        : 0x8000
assets          : ASET at 0x34000
icon            : +0x38 (file 0x34038) size 17435
nacp            : +0x4453 (file 0x38453) size 16384
icon pattern    : ffd8 .. ffd9
nacp name       : 'Zombie Infection'
nacp author     : 'iOSRuntime_nx'
nacp version    : '1.0.0'
PASS: NRO structure is valid
```

`smoke.nro` size 246867 bytes, SHA-256
`091196EAEBB9CB10A6C9F24CE048E6B1033578FC4F81B6313C5D8B5A6C2B8C3A`.
`smoke.elf` is 3047432 bytes, so the NRO is a real relocated image, not a stub.

A `-Debug` Switch build (`IOSRT_NX_CONSOLE=ON`) also compiles and links (the
`.nro` grows to ~300 KiB because the console font/renderer is linked in), which
is how the console code path is kept alive.

The default (no `-Smoke`) invocation currently ends like this, because the
runtime core does not compile yet — the platform artifacts are still produced
and reported, and the script exits 1:

```
== build (platform smoke targets) ==
== build (all targets) ==
ARTIFACT: ...\build_host\smoke.exe (164583 bytes)
ARTIFACT: ...\build_host\path_smoke.exe (162373 bytes)
error: build failed (1); the artifacts above are complete, but the
       full runtime did not compile (see the compiler errors above).
       Use -Smoke while the runtime core is still being written.
```


### Verification limits

* **No Switch hardware or emulator was available**, so the `.nro` is validated
  structurally (header, segments, icon JPEG, NACP fields) — not executed.
  Consequently the NX framebuffer blit, audout resampling and pad mapping are
  compile-verified and code-reviewed, not run.
* The host is fully headless; `plat_present_rgba` was only verified through its
  PPM output and its frame/FPS accounting.

---

## 5. libnx API quirks (for the runtime author)

These are specific to the libnx in `C:\devkitPro\libnx` (2026 snapshot,
"4.x-next"), and cost time to discover:

1. **`audout.h` moved** to `<switch/services/audout.h>` (included by
   `<switch.h>`). There is no `<switch/audio/audout.h>` any more, and
   `<switch/audio/driver.h>` is the new audren-based driver
   (`audrvCreate`/`audrvVoiceInit`). The classic `audout*` API is still
   available and is what `platform_nx.c` uses.
2. **Audio buffers must be 0x1000-aligned**, and `buffer_size` must be a
   multiple of 0x1000. 1024 stereo frames = 4096 bytes is exactly one page.
   `platform_nx.c` allocates with `memalign(0x1000, ...)` and calls
   `armDCacheFlush()` before every `audoutAppendAudioOutBuffer` (cheap, and
   safe whether or not libnx flushes internally).
3. **`Framebuffer` has no `width`/`height` members** — only `stride`,
   `width_aligned`, `height_aligned`, `num_fbs`, `fb_size`. Keep the size you
   passed to `framebufferCreate` yourself.
4. **`framebufferMakeLinear()` is required** if you want a plain row-major
   image; without it the buffer is Tegra block-linear and per-pixel writes
   produce garbage. `framebufferBegin` then returns the shadow buffer.
5. **`consoleInit()` and your own framebuffer fight over the default window.**
   Only one of them may own it. `platform_nx.c` boots with the console when
   `IOSRT_NX_CONSOLE=1` and calls `consoleExit(NULL)` on the first presented
   frame before creating the framebuffer.
6. **No `__nx_heap_size` symbol.** This libnx sizes the heap itself
   (`__nx_dynamic` / `svcSetHeapSize`); defining `__nx_heap_size` has no
   effect. `malloc` failure must be handled — hbmenu grants applets far less
   than 4 GB. `plat_init` probes a 256 MB allocation and logs the result.
7. **`HidNpadButton_Home`/`_Capture` do not exist** (they are
   `HidSystemButton` values), so those two `PlatInput` slots stay 0.
8. `hidInitialize()`/`hidInitializeTouchScreen()` are safe to call repeatedly;
   `hidInitialize` already runs at startup. `fsdevMountSdmc()` is a no-op when
   the SD card is already mounted, so calling it in `plat_init` is harmless.
9. `appletGetOperationMode()` returns `AppletOperationMode_Handheld` (0) or
   `_Console` (1); the layer logs it but always presents 1280x720, which the
   compositor scales.

---

## 6. Deliberate deviations / behaviour notes

* **PPM orientation.** The brief asked to "flip vertically so the image is
  upright", but `platform.h` (and the Switch path) define the guest buffer as
  top-left origin. Flipping that would produce an upside-down dump, so frames
  are written **without** a flip by default, matching what the Switch shows.
  `--flip-frames` / `IOSRT_PPM_FLIP=1` performs the flip for a bottom-up
  source (raw `glReadPixels` style).
* **Host input script.** Not implemented: `plat_poll_input` returns a zeroed
  state (`touch_x/y = -1`). Scripted input belongs to the HLE test harness,
  not the platform layer.
* **Host frame dumping defaults.** An explicit `--dump-frames`/
  `IOSRT_DUMP_FRAMES` wins; otherwise frames are dumped when the run is
  bounded (`cfg->max_frames` or `--frames`), which is what
  `game/zombieinfection/main_host.c` (via `ZI_FRAMES`) expects. A long
  unbounded run dumps nothing.
* **Two option vocabularies.** `main_host.c` reads `ZI_APP_DIR` / `ZI_DATA` /
  `ZI_FRAMES` / `ZI_ARENA_MB` / `ZI_EXE` and puts them into `IosrtConfig`;
  `plat_init` honours `cfg->app_dir`/`cfg->data_dir`/`cfg->max_frames` and its
  own `--app/--data/--frames` + `IOSRT_*` variables for runs that pass
  `plat_init(NULL)`. They do not conflict: config fields win, CLI/env fill the
  gaps.
* **Host audio does not resample.** The WAV is written at the requested rate;
  `plat_audio_free()` always reports 1 MiB frames and `plat_audio_write()`
  never blocks. Only the Switch path resamples (to 48000 Hz).
* **Switch log is buffered.** `plat_write_console` `printf`s to the console
  (when enabled) and appends to a growable in-memory buffer, flushed to
  `logs/log.txt` at `plat_shutdown` (cap 2 MB, then truncated + marked). This
  keeps logging off the SD card during gameplay.
* **Icon source art is unusable.** `work\app\Payload\ZombieInfectioniPadUS.app\Icon.png`
  and `Default-Landscape.png` decode to fully transparent pixels and
  `iTunesArtwork` is absent (extraction artifacts), so
  `game/zombieinfection/assets/make_icon.py` draws a deterministic 256x256
  biohazard icon in the game palette; it will resample `--source` artwork once
  a valid image exists.
* `platform.h` briefly contained a duplicate parameter name in
  `plat_audio_write(const int16_t *frames, int frames)`, which made every
  include fail; the runtime lead fixed it (`... int frame_count`). No shim
  remains.

---

## 7. Adding runtime sources

`cmake/sources.cmake` globs:

* `iosruntime/src/*.c` (minus `platform_host.c` / `platform_nx.c`) — the
  runtime core,
* `game/zombieinfection/*.c` — game/HLE glue,
* `game/zombieinfection/main_*.c` — the entry point that enables the full
  target.

No CMake edit is needed when a new runtime file appears; re-running the build
re-runs the glob (`CONFIGURE_DEPENDS`). The full target appears automatically
as soon as a `main_*.c` exists; it must define `main()` and reach the platform
layer either directly (`plat_init`, `plat_present_rgba`, `plat_poll_input`,
`plat_shutdown`, as `tests/host_smoke.c` and `tests/nx_smoke.c` do) or through
`iosrt_run(&cfg)`.

---

## 8. Troubleshooting

| symptom | cause / fix |
| --- | --- |
| `CMake Error: The source directory "…/J:/…" does not exist` | a Windows path was passed to the MSYS CMake; use `cygpath -u` (the scripts do) |
| GCC exits 1 with no output | `mingw64\bin` (host) or `devkitA64\bin` (Switch) missing from `PATH` (cc1.exe DLLs) |
| `CMake Error: Could not find compiler set in environment variable CC: C:/…` | MSYS CMake only understands POSIX paths; pass `/opt/devkitpro/msys2/mingw64/bin/gcc.exe` |
| `CMake must be installed and launched from msys2` | you used a native Windows CMake with `Switch.cmake`; use `C:\devkitPro\msys2\usr\bin\cmake.exe` |
| `full runtime ... SKIPPED` | expected until `game/zombieinfection/main_*.c` exists (`-DIOSRT_BUILD_FULL=OFF` silences it) |
| default build exits 1 with `full runtime did not compile` | the runtime core is mid-flight; use `-Smoke`, or wait for the core to build |
| stale generator/compiler errors after changing tools | `.\tools\build_host.ps1 -Clean` / `.\tools\build_nx.ps1 -Clean` |
| `elf2nro` not found | install switch-tools (`nacptool`/`elf2nro`); the CMake platform file looks in `${DEVKITPRO}/tools/bin` |
