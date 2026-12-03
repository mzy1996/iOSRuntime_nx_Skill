# Boot trace — `ZombieInfectioniPadUS` (iOS ARMv7) on the Unicorn HLE prototype

Status: diagnostic prototype (`tools/trace_boot.py`), **not shipping code**.
Binary: `work/app/Payload/ZombieInfectioniPadUS.app/ZombieInfectioniPadUS`
(thin ARMv7, non-PIE, 14 dylibs, 6605 bind slots / 485 unique imports,
entry `0x000260dc` = `start+0x0`, 518 `__mod_init_func` entries).

Reproduce (PowerShell, from the repository root):

```powershell
work\.venv\Scripts\python.exe tools\trace_boot.py --binary "work\app\Payload\ZombieInfectioniPadUS.app\ZombieInfectioniPadUS" --max-insns 5000000 --json work\boot_trace.json
```

Artifacts produced by that run:

* `work/boot_trace.log` — raw trace, one line per import call plus constructor progress
* `work/boot_trace.json` — machine-readable report (stop reason, per-symbol counts, ordered trace, ObjC decode, faults)

The run took **0.34 s** and executed **30260 guest instructions** with
**683 import calls**; **7 of 485** imported symbols were reached
(478 never called).

---

## 1. How far execution gets

**Summary: all 518 constructors run and return, `_main` is reached and returns, and the process leaves through
`_exit(0)`. The trace never enters the application's own Objective-C code**, because `UIApplicationMain` is a
generic stub in this HLE layer and `+[NSAutoreleasePool alloc]` resolves to the host `NSObject` chain and
returns nil.

| fact | value |
|---|---|
| `__mod_init_func` constructors invoked | **518 / 518** |
| constructors that returned normally | **518** |
| constructor crashes / faults | **0** |
| `_main` reached | **yes** — `bl _main` at `0x26100` (`start+0x24`) |
| guest instructions executed | **30260** |
| import calls | **683** (7 distinct symbols) |
| unmapped read/write/fetch faults | **0** |
| ObjC messages | **3** `_objc_msgSend` calls, **0** guest IMP calls, **0** guest classes instantiated |
| stop | `explicit exit (_exit)`, exit code 0, final PC `0x00028b4c` (`_main+0x5c`) |

Constructor details:

* Every entry is a GCC-style static initializer `__GLOBAL__I_<name>`; all 518 names are unique.
* first: #0 `0x000029b4` `__GLOBAL__I_igp+0x0`, #1 `0x00002a30` `__GLOBAL__I_main+0x0`, #2 `0x00002aac` `__GLOBAL__I_g_moudlePath+0x0`, #3 `0x00002d7c` `__GLOBAL__I_MovieCallback+0x0`, #4 `0x00002df8` `__GLOBAL__I__ZN4Logs12s_newSessionE+0x0`
* last: #515 `0x00026014` `__GLOBAL__I__ZNK3irr7collada15animation_track15CTransparencyEx10applyValueEPvS3_+0x0`, #516 `0x00026074` `__GLOBAL__I__ZN3irr18CProcessBufferHeapC2Ei+0x0`, #517 `0x000260cd` `__GLOBAL__I__ZN22GLXPlayerSereverConfig14s_isLoadConfigE+0x0`
* **517 constructors are ARM; only #517 (`0x260cd`) is Thumb** (odd function pointer) — both modes are handled.
* Each wrapper branches into a per-translation-unit `__Z41__static_initialization_and_destruction_0ii`
  routine that registers destructors with `___cxa_atexit` and constructs `std::string` / `std::ios_base::Init`
  globals (see §3).

### 1.1 First 100 import calls

Calls 1–100 are dominated by `___cxa_atexit` (98 of 100): this is the C++ static-initialization
storm (`__GLOBAL__I_*` → `__Z41__static_initialization_and_destruction_0ii` → `___cxa_atexit`). The first
non-libc call is `_memset` at #8; the first *unimplemented* call is `__ZNSt8ios_base4InitC1Ev` at #29.

| # | import | arguments | call site (sym+off) | LR |
|---|--------|-----------|---------------------|----|
| 1 | `___cxa_atexit` | dtor=0x00425490 obj=0x005deaa0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000029a0` |
| 2 | `___cxa_atexit` | dtor=0x00425560 obj=0x005deac4 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00002a1c` |
| 3 | `___cxa_atexit` | dtor=0x004255a0 obj=0x005deae4 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00002a98` |
| 4 | `___cxa_atexit` | dtor=0x00425670 obj=0x005deb04 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00002b14` |
| 5 | `___cxa_atexit` | dtor=0x004256b0 obj=0x005debb8 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00002de4` |
| 6 | `___cxa_atexit` | dtor=0x004256f0 obj=0x005debd8 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00002e60` |
| 7 | `___cxa_atexit` | dtor=0x00425730 obj=0x005debf8 | `__Z41__static_initialization_and_destruction_0ii+0x68` | `0x00002eec` |
| 8 | `_memset` | dst=0x005ddff4 val=0x00000000 n=0x00000040 | `__Z41__static_initialization_and_destruction_0ii+0x7c` | `0x00002f00` |
| 9 | `___cxa_atexit` | dtor=0x00425770 obj=0x005dec18 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00002f98` |
| 10 | `___cxa_atexit` | dtor=0x004257b0 obj=0x005dec38 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00003014` |
| 11 | `___cxa_atexit` | dtor=0x004257f0 obj=0x005dec58 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00003090` |
| 12 | `___cxa_atexit` | dtor=0x00425830 obj=0x005dec78 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x0000310c` |
| 13 | `___cxa_atexit` | dtor=0x00425870 obj=0x005deda0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000035e8` |
| 14 | `___cxa_atexit` | dtor=0x004258b0 obj=0x005dedc0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00003664` |
| 15 | `___cxa_atexit` | dtor=0x004258f0 obj=0x005dede0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000036e0` |
| 16 | `___cxa_atexit` | dtor=0x00425930 obj=0x005def08 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00003bbc` |
| 17 | `___cxa_atexit` | dtor=0x00425970 obj=0x005df030 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00004098` |
| 18 | `___cxa_atexit` | dtor=0x004259b0 obj=0x005df050 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00004114` |
| 19 | `___cxa_atexit` | dtor=0x004259f0 obj=0x005df178 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000045f0` |
| 20 | `___cxa_atexit` | dtor=0x00425a30 obj=0x005df198 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x0000466c` |
| 21 | `___cxa_atexit` | dtor=0x00425a70 obj=0x005df1b8 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000046e8` |
| 22 | `___cxa_atexit` | dtor=0x00425ab0 obj=0x005df1d8 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00004764` |
| 23 | `___cxa_atexit` | dtor=0x00425af0 obj=0x005df1f8 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000047e0` |
| 24 | `___cxa_atexit` | dtor=0x00425b30 obj=0x005df218 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x0000485c` |
| 25 | `___cxa_atexit` | dtor=0x00425b70 obj=0x005df238 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000048d8` |
| 26 | `___cxa_atexit` | dtor=0x00425bb0 obj=0x005df258 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00004954` |
| 27 | `___cxa_atexit` | dtor=0x00425bf0 obj=0x005df278 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000049d0` |
| 28 | `___cxa_atexit` | dtor=0x00425c4c obj=0x005df298 | `__Z41__static_initialization_and_destruction_0ii+0x60` | `0x00004a54` |
| 29 | `__ZNSt8ios_base4InitC1Ev` | this=0x005df2b8 | `__Z41__static_initialization_and_destruction_0ii+0x6c` | `0x00004a60` |
| 30 | `___cxa_atexit` | dtor=0x00425c30 obj=0x005df298 | `__Z41__static_initialization_and_destruction_0ii+0x80` | `0x00004a74` |
| 31 | `___cxa_atexit` | dtor=0x00425c8c obj=0x005df2bc | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00004af8` |
| 32 | `___cxa_atexit` | dtor=0x00425ccc obj=0x005df2dc | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00004b74` |
| 33 | `___cxa_atexit` | dtor=0x00425d0c obj=0x005df2fc | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00004bf0` |
| 34 | `___cxa_atexit` | dtor=0x00425d4c obj=0x005df31c | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00004c6c` |
| 35 | `___cxa_atexit` | dtor=0x00425d8c obj=0x005df444 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005148` |
| 36 | `___cxa_atexit` | dtor=0x00425dcc obj=0x005df464 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000051c4` |
| 37 | `___cxa_atexit` | dtor=0x00425e0c obj=0x005df550 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005494` |
| 38 | `___cxa_atexit` | dtor=0x00425e4c obj=0x005df570 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005510` |
| 39 | `___cxa_atexit` | dtor=0x00425e8c obj=0x005df590 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x0000558c` |
| 40 | `___cxa_atexit` | dtor=0x00425ecc obj=0x005df5b0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005608` |
| 41 | `___cxa_atexit` | dtor=0x00425f0c obj=0x005df5d0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005684` |
| 42 | `___cxa_atexit` | dtor=0x00425f4c obj=0x005df5f0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005700` |
| 43 | `___cxa_atexit` | dtor=0x00425f8c obj=0x005df610 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x0000577c` |
| 44 | `___cxa_atexit` | dtor=0x00425fcc obj=0x005df630 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000057f8` |
| 45 | `___cxa_atexit` | dtor=0x0042600c obj=0x005df650 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005874` |
| 46 | `___cxa_atexit` | dtor=0x0042604c obj=0x005df670 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000058f0` |
| 47 | `___cxa_atexit` | dtor=0x0042608c obj=0x005df690 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x0000596c` |
| 48 | `___cxa_atexit` | dtor=0x004260cc obj=0x005df6b0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000059e8` |
| 49 | `___cxa_atexit` | dtor=0x0042610c obj=0x005df6d0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005a64` |
| 50 | `___cxa_atexit` | dtor=0x0042614c obj=0x005df6f0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005ae0` |
| 51 | `___cxa_atexit` | dtor=0x0042618c obj=0x005df710 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005b5c` |
| 52 | `___cxa_atexit` | dtor=0x004261cc obj=0x005df730 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005bd8` |
| 53 | `___cxa_atexit` | dtor=0x0042620c obj=0x005df750 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005c54` |
| 54 | `___cxa_atexit` | dtor=0x0042624c obj=0x005df770 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005cd0` |
| 55 | `___cxa_atexit` | dtor=0x0042628c obj=0x005df790 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005d4c` |
| 56 | `___cxa_atexit` | dtor=0x004262cc obj=0x005df7b0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005dc8` |
| 57 | `___cxa_atexit` | dtor=0x0042630c obj=0x005df7d0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005e44` |
| 58 | `___cxa_atexit` | dtor=0x0042634c obj=0x005df7f0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005ec0` |
| 59 | `___cxa_atexit` | dtor=0x0042638c obj=0x005df810 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005f3c` |
| 60 | `___cxa_atexit` | dtor=0x004263cc obj=0x005df830 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00005fb8` |
| 61 | `___cxa_atexit` | dtor=0x0042640c obj=0x005df850 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00006034` |
| 62 | `___cxa_atexit` | dtor=0x0042644c obj=0x005df978 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00006510` |
| 63 | `___cxa_atexit` | dtor=0x0042648c obj=0x005df998 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x0000658c` |
| 64 | `___cxa_atexit` | dtor=0x004264cc obj=0x005dfc38 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00006a68` |
| 65 | `___cxa_atexit` | dtor=0x0042650c obj=0x005dfc74 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00006ae4` |
| 66 | `___cxa_atexit` | dtor=0x0042654c obj=0x005dfc94 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00006b60` |
| 67 | `___cxa_atexit` | dtor=0x0042658c obj=0x005dfcb4 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00006bdc` |
| 68 | `___cxa_atexit` | dtor=0x004265cc obj=0x005dfcd4 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00006c58` |
| 69 | `___cxa_atexit` | dtor=0x0042660c obj=0x005dfcf4 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00006cd4` |
| 70 | `___cxa_atexit` | dtor=0x0042664c obj=0x005dfd14 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00006d50` |
| 71 | `___cxa_atexit` | dtor=0x0042668c obj=0x005dfd34 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00006dcc` |
| 72 | `___cxa_atexit` | dtor=0x004266cc obj=0x005dfd54 | `__Z41__static_initialization_and_destruction_0ii+0x68` | `0x00006e58` |
| 73 | `___cxa_atexit` | dtor=0x0042670c obj=0x0059609c | `__Z41__static_initialization_and_destruction_0ii+0x94` | `0x00006e84` |
| 74 | `___cxa_atexit` | dtor=0x0042673c obj=0x005dfd74 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00006f0c` |
| 75 | `___cxa_atexit` | dtor=0x0042677c obj=0x005dfd94 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00006f88` |
| 76 | `___cxa_atexit` | dtor=0x004267bc obj=0x005dfdb4 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007004` |
| 77 | `___cxa_atexit` | dtor=0x004267fc obj=0x005dfdd4 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007080` |
| 78 | `___cxa_atexit` | dtor=0x0042683c obj=0x005dfdf4 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000070fc` |
| 79 | `___cxa_atexit` | dtor=0x0042687c obj=0x005dfe14 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007178` |
| 80 | `___cxa_atexit` | dtor=0x004268bc obj=0x005dfe34 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000071f4` |
| 81 | `___cxa_atexit` | dtor=0x004268fc obj=0x005dfe54 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007270` |
| 82 | `___cxa_atexit` | dtor=0x0042693c obj=0x005dfe74 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000072ec` |
| 83 | `___cxa_atexit` | dtor=0x0042697c obj=0x005dfe94 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007368` |
| 84 | `___cxa_atexit` | dtor=0x004269bc obj=0x005dfeb4 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000073e4` |
| 85 | `___cxa_atexit` | dtor=0x004269fc obj=0x005dfed4 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007460` |
| 86 | `___cxa_atexit` | dtor=0x00426a3c obj=0x005dfef4 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000074dc` |
| 87 | `___cxa_atexit` | dtor=0x00426a7c obj=0x005dff14 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007558` |
| 88 | `___cxa_atexit` | dtor=0x00426abc obj=0x005e003c | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007a34` |
| 89 | `___cxa_atexit` | dtor=0x00426afc obj=0x005e005c | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007ab0` |
| 90 | `___cxa_atexit` | dtor=0x00426b3c obj=0x005e007c | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007b2c` |
| 91 | `___cxa_atexit` | dtor=0x00426b7c obj=0x005e009c | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007ba8` |
| 92 | `___cxa_atexit` | dtor=0x00426bbc obj=0x005e00bc | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007c24` |
| 93 | `___cxa_atexit` | dtor=0x00426bfc obj=0x005e00dc | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007ca0` |
| 94 | `___cxa_atexit` | dtor=0x00426c3c obj=0x005e00fc | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007d1c` |
| 95 | `___cxa_atexit` | dtor=0x00426c7c obj=0x005e011c | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007d98` |
| 96 | `___cxa_atexit` | dtor=0x00426cbc obj=0x005e013c | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007e14` |
| 97 | `___cxa_atexit` | dtor=0x00426cfc obj=0x005e015c | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007e90` |
| 98 | `___cxa_atexit` | dtor=0x00426d3c obj=0x005e017c | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007f0c` |
| 99 | `___cxa_atexit` | dtor=0x00426d7c obj=0x005e019c | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00007f88` |
| 100 | `___cxa_atexit` | dtor=0x00426dbc obj=0x005e01bc | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00008004` |

---

## 2. The exact boot sequence discovered

### 2.1 Phase A — CRT startup (`start`, `0x260dc`)

`start` does **not** use the `r0`/`r1` entry arguments; it reads the process stack the way the iOS kernel
leaves it:

```asm
0x0260dc  ldr   r0, [sp]        ; argc
0x0260e0  add   r1, sp, #4      ; argv
0x0260e4  add   r4, r0, #1      ; argc+1
0x0260e8  add   r2, r1, r4, lsl #2   ; envp = argv + (argc+1)*4
0x0260ec  bic   sp, sp, #7
0x0260f0  mov   r3, r2
0x0260f4  ldr   r4, [r3], #4    ; scan envp for NULL
0x0260f8  cmp   r4, #0
0x0260fc  bne   #0x260f4
0x026100  bl    #0x28af0       ; _main(argc, argv)
0x026104  b     #0x592ccc      ; exit stub (lazy slot 0x5932a8 = _exit)
```

The prototype therefore seeds the stack with `[SP]=1` (argc), `[SP+4]=argv[0]`, `[SP+8]=NULL`,
`[SP+12]=NULL` (envp) **and** sets the prototype's documented `r0=1`, `r1=argv` at `0x1F000000`.

### 2.2 Phase B — C++ static constructors (before entry, as dyld/libSystem would run them)

* 518 `__mod_init_func` pointers, called in order with `r0=0`, `LR` = the HLE sentinel `0x60100000`.
* Constructors are `__GLOBAL__I_*` wrappers that call a per-TU
  `__Z41__static_initialization_and_destruction_0ii(1, 0xffff)`; the observed import call sites are return
  addresses inside those routines (e.g. `0x29a0` = `__Z41..._0ii+0x58` for the first `___cxa_atexit`).
* Result: 518/518 returned, 0 crashes, 0 unmapped accesses.
* Totals from this phase: **588 `___cxa_atexit`** registrations, **81 `__ZNSsC1EPKcRKSaIcE`** (libstdc++
  `std::string` from a literal) and **7 `__ZNSt8ios_base4InitC1Ev`** (`std::ios_base::Init`).

### 2.3 Phase C — `_main` (`0x28af0`)

`_main` is the canonical iOS 3.x `main`:

```asm
0x028b00  ldr   r0, [pc, ...]   ; bias -> __objc_classrefs[0x5d6fc4] = _OBJC_CLASS_$_NSAutoreleasePool
0x028b04  ldr   r1, [pc, ...]   ; bias -> selref 0x5d6924 = "alloc"
0x028b08  ldr   r0, [pc, r0]    ; r0 = NSAutoreleasePool class object (thunk 0x6000000c)
0x028b0c  ldr   r1, [pc, r1]
0x028b10  bl    #0x592f00       ; _objc_msgSend  -> +[NSAutoreleasePool alloc] -> nil
0x028b14  ldr   r1, [pc, ...]   ; selref = "init"
0x028b18  ldr   r1, [pc, r1]
0x028b1c  bl    #0x592f00       ; _objc_msgSend  -> [nil init] -> 0
0x028b20  mov   r2, #0
0x028b24  mov   r1, r6          ; argv
0x028b28  mov   r3, r2
0x028b2c  mov   r5, r0          ; r5 = pool (nil)
0x028b30  mov   r0, r4          ; argc
0x028b34  bl    #0x592ae4       ; _UIApplicationMain(argc, argv, nil, nil) -> 0
0x028b38  ldr   r1, [pc, ...]   ; selref = "release"
0x028b3c  ldr   r1, [pc, r1]
0x028b40  mov   r4, r0          ; r4 = result
0x028b44  mov   r0, r5          ; r0 = pool (nil)
0x028b48  bl    #0x592f00       ; _objc_msgSend  -> [nil release] -> 0
0x028b4c  mov   r0, r4
0x028b50  pop   {r4, r5, r6, r7, pc}  ; return to start+0x28
```

### 2.4 Phase D — exit (`start+0x28`)

`start` executes `b 0x592ccc` (the `_exit` symbol stub, lazy slot `0x5932a8`). The stub loads the thunk and
the HLE `_exit` handler stops the emulator with exit code 0. Because this is a tail branch (no `BL`), `LR`
still contains `0x28b4c` from `_main`'s last call; the HLE stop therefore reports PC `0x28b4c`
(`_main+0x5c`) even though the *branch* is at `0x26104` (`start+0x28`).

### 2.5 Call-site table

| # | call site PC | return address (LR) | containing symbol | event | result |
|---|--------------|---------------------|-------------------|-------|--------|
| 1 | `0x26100` | `0x26104` | `start+0x24` | `bl _main` | `_main` returns |
| 2 | `0x28b10` | `0x28b14` | `_main+0x20` | `_objc_msgSend(+[NSAutoreleasePool alloc])` | nil (host class) |
| 3 | `0x28b1c` | `0x28b20` | `_main+0x2c` | `_objc_msgSend(-[nil init])` | 0 (recv == 0 short-circuit) |
| 4 | `0x28b34` | `0x28b38` | `_main+0x44` | `_UIApplicationMain(1, argv, nil, nil)` | 0 (generic UIKit stub) |
| 5 | `0x28b48` | `0x28b4c` | `_main+0x58` | `_objc_msgSend(-[nil release])` | 0 |
| 6 | `0x26104` | (stale `0x28b4c`) | `start+0x28` | `b 0x592ccc` → `_exit(0)` | emulation stopped |

The import-layer events behind rows 2–6, in order (from the JSON `trace`):

| call # | import | decoded | call site |
|--------|--------|---------|-----------|
| 679 | `_objc_msgSend` | `+[NSAutoreleasePool alloc]` | `_main+0x20` |
| 680 | `_objc_msgSend` | `-[nil init]` | `_main+0x2c` |
| 681 | `_UIApplicationMain` | `argc=1 argv=0x1ff00004` | `_main+0x44` |
| 682 | `_objc_msgSend` | `-[nil release]` | `_main+0x58` |
| 683 | `_exit` | `code=0` | `start+0x28` (tail branch) |

### 2.6 Why the trace stops at the UI boundary

* `_OBJC_CLASS_$_NSAutoreleasePool` is a host class: its bind slot (`0x5d6fc4`) holds the thunk
  `0x6000000c`, and the HLE returns 0 for every host method. `+alloc` therefore yields **nil**, so the
  subsequent `-init` and `-release` are messages to nil and never reach the guest-class lookup.
* `_UIApplicationMain` is in UIKit → generic handler → **returns 0 immediately**.
* Consequently there is no `UIApplication`, no `MainWindow-iPad.nib` load, no app-delegate instance, no
  `NSRunLoop`, and no OpenGL ES / OpenAL / CoreGraphics / Foundation traffic. The prototype cannot discover
  that part of the boot sequence until `UIApplicationMain` is implemented natively (or simulated).
* The ObjC runtime itself is not emulated: `+load` methods and class registration are skipped, and the 28
  guest classes are parsed directly from `__objc_classlist` / `__objc_const` rather than registered with a
  live `objc` runtime.

---

## 3. Imports hit before the first unimplemented call

Before the first unimplemented call there are exactly **28 import calls**:

* 27 × `___cxa_atexit` (#1-#7, #9-#28); 1 × `_memset` (#8)
* first unimplemented: **`__ZNSt8ios_base4InitC1Ev`** at call
  **#29**, category `generic`
  (libstdc++.6.dylib), from `__Z41__static_initialization_and_destruction_0ii+0x6c`, return value 0.

There were **no "default" (uncategorised/unknown) imports reached at all** — `first_unknown` is `null` in the
JSON. The only missing code is in known libraries (libstdc++ and UIKit).

Distinct imports actually hit (ordered by first occurrence):

| first call # | symbol | calls | category | library |
|--------------|--------|-------|----------|---------|
| 1 | `___cxa_atexit` | 588 | hle | libSystem.B.dylib |
| 8 | `_memset` | 2 | hle | libSystem.B.dylib |
| 29 | `__ZNSt8ios_base4InitC1Ev` | 7 | generic | libstdc++.6.dylib |
| 395 | `__ZNSsC1EPKcRKSaIcE` | 81 | generic | libstdc++.6.dylib |
| 679 | `_objc_msgSend` | 3 | hle | libobjc.A.dylib |
| 681 | `_UIApplicationMain` | 1 | generic | UIKit |
| 683 | `_exit` | 1 | hle | libSystem.B.dylib |

Needed but **not implemented** (call count > 0; these returned 0):

| symbol | calls | category | library |
|--------|-------|----------|---------|
| `__ZNSsC1EPKcRKSaIcE` | 81 | generic | libstdc++.6.dylib |
| `__ZNSt8ios_base4InitC1Ev` | 7 | generic | libstdc++.6.dylib |
| `_UIApplicationMain` | 1 | generic | UIKit |

Notes:

* `___cxa_atexit` (588) and `_memset` (2) are HLE-implemented; the 588 registrations are simply discarded by
  this prototype (the native layer must keep them and run `__cxa_finalize` at exit).
* `__ZNSsC1EPKcRKSaIcE` (81) and `__ZNSt8ios_base4InitC1Ev` (7) are the only libstdc++ functions that matter
  during boot; returning 0 leaves the `std::string` / iostream globals in whatever state the constructors left
  them.
* `_UIApplicationMain` (1) is the boundary import: it is the only UIKit symbol reached.

---

## 4. Missing selectors and ObjC classes instantiated

**Missing selectors: none.** The full list from the JSON is empty (`missing_selectors: []`).

**ObjC classes instantiated: none.** `instantiated: []`. Every allocation attempt returns nil:

| event | receiver | selector | result |
|-------|----------|----------|--------|
| #679 | `NSAutoreleasePool` class object (`0x6000000c`) | `alloc` | nil (host class method → HLE 0) |
| #680 | `nil` | `init` | 0 (`recv == 0` fast path) |
| #682 | `nil` | `release` | 0 |

HLE ObjC counters: `_objc_msgSend` = 3, `_objc_msgSendSuper2` = 0,
`_objc_msgSend_stret` = 0, guest IMP redirects = 0,
guest IMP returns = 0, max call depth = 0.
Host-class messages seen: `+[NSAutoreleasePool alloc]` x1.

The 28 guest classes **were parsed** from `__objc_classlist` (names, superclass chain via `__objc_data` bind
slots, `class_ro_t`, method lists), but none was ever messaged. Because `NSObject`'s `+alloc` is a host method
returning nil, no instance of `ZombieInfectionAppDelegate`, `EAGLView`, `GLLiveViewController`, … can exist
until the native layer provides a real allocator/NSObject or runs a real UIKit boot.

| guest class | class object | superclass | methods |
|-------------|--------------|------------|---------|
| `ZombieInfectionAppDelegate` | `0x005d63d4` | NSObject | 24 |
| `OrientationViewController` | `0x005d63fc` | UIViewController | 4 |
| `EAGLView` | `0x005d6424` | UIView | 24 |
| `MoviePlayerController` | `0x005d644c` | UIViewController | 4 |
| `MoviePlayer` | `0x005d6474` | NSObject | 14 |
| `substView` | `0x005d649c` | UIView | 13 |
| `TextInputInitParams` | `0x005d64c4` | NSObject | 0 |
| `TextInput` | `0x005d64ec` | UIViewController | 11 |
| `MusicObserver` | `0x005d6514` | NSObject | 2 |
| `CutScenePlayer` | `0x005d653c` | NSObject | 5 |
| `CutSceneViewController` | `0x005d6564` | UIViewController | 5 |
| `PlayVideoViewController` | `0x005d658c` | UIViewController | 5 |
| `GLLiveViewController` | `0x005d65b4` | UINavigationController | 16 |
| `GLLiveUtil` | `0x005d65dc` | NSObject | 0 |
| `CatalogTableViewController` | `0x005d6604` | UIViewController | 30 |
| `CatalogViewController` | `0x005d662c` | UINavigationController | 17 |
| `GameInformationViewController` | `0x005d6654` | UIViewController | 19 |
| `GameTableViewController` | `0x005d667c` | UIViewController | 12 |
| `IGPInfoSender` | `0x005d66a4` | NSObject | 2 |
| `IGPLinkGrabber` | `0x005d66cc` | NSObject | 11 |
| `IGPUpdater` | `0x005d66f4` | NSObject | 14 |
| `ReachabilityQuery` | `0x005d671c` | NSObject | 11 |
| `Reachability` | `0x005d6744` | NSObject | 20 |
| `ReviewWriteViewController` | `0x005d676c` | UINavigationController | 65 |
| `ScreenshotView` | `0x005d6794` | UIImageView | 4 |
| `UIIconButton` | `0x005d67bc` | UIButton | 2 |
| `WhatsNewViewController` | `0x005d67e4` | UINavigationController | 29 |
| `Platform_iPhone` | `0x005d680c` | NSObject | 0 |

---

## 5. Where it stops and why

* **Reason:** `explicit exit (_exit)` — the guest called `_exit(0)` (import #683) from the `start` epilogue
  (`0x26104`), and the HLE `_exit` stops Unicorn rather than terminating a host process.
* **Final PC / LR:** `0x00028b4c` / `0x00028b4c` (`_main+0x5c`). As explained in §2.4, the PC is
  the stale `LR` left by `_main`'s last `BL`; the real control transfer is the tail branch at `0x26104`.
* **Instruction count:** 30260.
* **Exit code:** 0.
* **Fault:** none. `stop.fault` is `null`; the prototype's unmapped read/write/fetch hooks recorded nothing,
  and there were **0 constructor crashes**. (If a fault had occurred, the tool would report the access kind,
  the faulting address, the faulting PC, and the nearest preceding defined symbol — implemented in
  `_report_fault_console` and in `stop.fault` / `mod_init.crashes` of the JSON.)

### Last 30 import calls

| # | import | arguments | call site (sym+off) | LR |
|---|--------|-----------|---------------------|----|
| 654 | `___cxa_atexit` | dtor=0x0042f7ec obj=0x005e6fd0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000253fc` |
| 655 | `___cxa_atexit` | dtor=0x0042f82c obj=0x005e6ff0 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00025478` |
| 656 | `___cxa_atexit` | dtor=0x0042f86c obj=0x005e7010 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000254f4` |
| 657 | `___cxa_atexit` | dtor=0x0042f8ac obj=0x005e7030 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00025570` |
| 658 | `___cxa_atexit` | dtor=0x0042f8ec obj=0x005e7050 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000255ec` |
| 659 | `___cxa_atexit` | dtor=0x0042f92c obj=0x005e7074 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00025668` |
| 660 | `___cxa_atexit` | dtor=0x0042f96c obj=0x005e7098 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000256e4` |
| 661 | `___cxa_atexit` | dtor=0x0042f9ac obj=0x005e70b8 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00025760` |
| 662 | `___cxa_atexit` | dtor=0x0042f9ec obj=0x005e70d8 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000257dc` |
| 663 | `___cxa_atexit` | dtor=0x0042fa2c obj=0x005e70f8 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x00025858` |
| 664 | `___cxa_atexit` | dtor=0x0042fa6c obj=0x005e7118 | `__Z41__static_initialization_and_destruction_0ii+0x58` | `0x000258d4` |
| 665 | `___cxa_atexit` | dtor=0x0042faac obj=0x0000ffff | `__Z41__static_initialization_and_destruction_0ii+0x30` | `0x00025928` |
| 666 | `___cxa_atexit` | dtor=0x0042fab0 obj=0x0000ffff | `__Z41__static_initialization_and_destruction_0ii+0x30` | `0x00025974` |
| 667 | `___cxa_atexit` | dtor=0x0042fab4 obj=0x005b8f84 | `__Z41__static_initialization_and_destruction_0ii+0x44` | `0x00025a4c` |
| 668 | `___cxa_atexit` | dtor=0x0042fad4 obj=0x005e7144 | `__Z41__static_initialization_and_destruction_0ii+0x54` | `0x00025ac4` |
| 669 | `___cxa_atexit` | dtor=0x0042fb10 obj=0x005e7164 | `__Z41__static_initialization_and_destruction_0ii+0x48` | `0x00025b30` |
| 670 | `___cxa_atexit` | dtor=0x0042fb4c obj=0x005e7184 | `__Z41__static_initialization_and_destruction_0ii+0x48` | `0x00025b98` |
| 671 | `___cxa_atexit` | dtor=0x0042fb88 obj=0x005e71a4 | `__Z41__static_initialization_and_destruction_0ii+0x48` | `0x00025c00` |
| 672 | `___cxa_atexit` | dtor=0x0042fbc4 obj=0x005e71c4 | `__Z41__static_initialization_and_destruction_0ii+0x54` | `0x00025c74` |
| 673 | `_memset` | dst=0x005de9fc val=0x00000000 n=0x00000040 | `__Z41__static_initialization_and_destruction_0ii+0x68` | `0x00025c88` |
| 674 | `___cxa_atexit` | dtor=0x0042fc00 obj=0x005e71e4 | `__Z41__static_initialization_and_destruction_0ii+0x48` | `0x00025d0c` |
| 675 | `___cxa_atexit` | dtor=0x0042fc3c obj=0x005e7204 | `__Z41__static_initialization_and_destruction_0ii+0x48` | `0x00025d74` |
| 676 | `___cxa_atexit` | dtor=0x0042fc78 obj=0x005dea54 | `__Z41__static_initialization_and_destruction_0ii+0x40` | `0x00025ecc` |
| 677 | `___cxa_atexit` | dtor=0x0042fc98 obj=0x005e7234 | `__Z41__static_initialization_and_destruction_0ii+0x40` | `0x00026064` |
| 678 | `___cxa_atexit` | dtor=0x0042fdad obj=0x00000000 | `__Z41__static_initialization_and_destruction_0ii+0x33` | `0x000260b7` |
| 679 | `_objc_msgSend` | +[NSAutoreleasePool alloc]  (recv=0x6000000c sel=0x00430714) | `_main+0x20` | `0x00028b14` |
| 680 | `_objc_msgSend` | -[nil init]  (recv=0x00000000 sel=0x00430918) | `_main+0x2c` | `0x00028b20` |
| 681 | `_UIApplicationMain` | argc=0x00000001 argv=0x1ff00004 p3=0x00000000 p4=0x00000000 | `_main+0x44` | `0x00028b38` |
| 682 | `_objc_msgSend` | -[nil release]  (recv=0x00000000 sel=0x00430910) | `_main+0x58` | `0x00028b4c` |
| 683 | `_exit` | code=0x00000000 | `_main+0x58` | `0x00028b4c` |

---

## 6. What the native HLE must implement first (observed priority)

1. **`___cxa_atexit` with real semantics** — 588 calls, every constructor uses it. The prototype throws the
   registrations away; the native layer needs an atexit list keyed by `(func, arg, dso)` and must run
   `__cxa_finalize` during shutdown, or all C++ static destructors (and their `std::string` state) are lost.
2. **libstdc++ static initialization entry points** — `__ZNSsC1EPKcRKSaIcE` (81 calls) and
   `__ZNSt8ios_base4InitC1Ev` (7). These are the first genuinely unimplemented imports (call #29 and #395).
   Returning 0 leaves `std::string`/iostream globals unconstructed; link the real libstdc++ ABI or implement
   the constructors with the exact 32-bit layout.
3. **Objective-C runtime dispatch + host class objects** — `_objc_msgSend` (3 calls, 69 host class/metaclass
   refs, 28 guest classes). The critical gap is `+alloc` on `NSObject`: it must return a real instance for
   guest classes (`ZombieInfectionAppDelegate`, `EAGLView`, …), otherwise no app object can exist.
   `_objc_msgSendSuper2`, `_objc_msgSend_stret`, `_objc_setProperty`, `_objc_enumerationMutation` are wired
   in the prototype but unexercised here.
4. **`_UIApplicationMain`** — 1 call, but it is the wall: it must create `UIApplication`, load the main nib,
   instantiate the delegate, and enter the run loop. Only then do UIKit/GLES/OpenAL/CoreGraphics/Foundation
   imports start flowing and the real boot sequence become visible.
5. **`_exit` / process teardown** — 1 call; needs to stop the guest, flush the atexit list, and report the
   exit code.
6. **Memory primitives** — `_memset` (2 calls, already correct) and `_memcpy`/`_memmove`; the bump allocator
   is in place but **no `_malloc`/`_calloc`/`_free` calls occurred** during this boot, so allocator fidelity
   is still unverified.
7. **Everything else** — 478 of 485 imports were never reached. The generic 0-return handlers are adequate
   for now, but once step 4 is real, expect (in bind-slot volume) OpenGL ES (104), CoreFoundation (29),
   CoreGraphics (26), OpenAL (25), Foundation (24), UIKit (37), MediaPlayer (15) and the remaining
   libSystem functions to become the next implementation frontier.

---

## Appendix A — guest memory map and thunk model

| region | address | notes |
|--------|---------|-------|
| image | `0x00000000`–`0x00600000` | `__TEXT` @ `0x1000`, `__DATA` @ `0x593000`, `__LINKEDIT` @ `0x5e8000` (file-backed part only) |
| heap | `0x01000000`–`0x09000000` | Python bump allocator, 16-byte aligned, `free` = no-op |
| stack | `0x1F000000`–`0x20000000` | `SP = 0x1FF00000`; `argc/argv/envp` at `SP`, argv array at `0x1F000000` |
| thunks | `0x60000000`–`0x60080000` | one 4-byte ARM NOP per unique import (`0x60000000 + idx*4`) |
| sentinel | `0x60100000` | `LR` value for every HLE-injected guest call; hooked and mapped |

Bind model: every dyld bind slot (non-lazy + lazy, 6605 records) is overwritten with the thunk
address of its symbol. `_OBJC_CLASS_$_*` / `_OBJC_METACLASS_$_*` slots therefore contain thunk addresses; those
are exactly the "host class" pointers the ObjC dispatcher recognises (69 including metaclasses).

Call model: a `UC_HOOK_CODE` over the thunk page decodes `r0`–`r3`, calls a Python handler, writes the return
value to `r0` and `PC = LR` (the instruction at the thunk is skipped). Guest Objective-C IMPs are entered by
setting `LR = 0x60100000`, `PC = IMP` and pushing a return frame in Python; the sentinel hook pops the frame and
restores `PC`/`LR`, so no nested `emu_start` is needed.

## Appendix B — prototype limitations

* No dyld and no ObjC runtime: `+load`, class registration, categories, method swizzling and `NSRunLoop` are
  not executed. Metadata is parsed directly from the Mach-O image.
* Exceptions/C++ EH are not implemented (`___objc_personality_v0`, `__cxa_*` are minimal stubs).
* All framework C functions (OpenGL ES, OpenAL, UIKit, Foundation, CG, CF, AudioToolbox, MediaPlayer) return 0;
  file I/O returns `NULL`/`-1`; `pthread_create` does not start threads.
* Instruction counts come from a `UC_HOOK_BLOCK` counter (capstone block decode); a block interrupted by a
  thunk redirect can over-count by at most the block length.
* `--max-insns` (default 20,000,000) and `--timeout` bound the run; `--no-objc`, `--no-guest-imp`,
  `--no-mod-init` and `--trace-depth` are available for experiments.

