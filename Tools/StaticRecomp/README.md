# Recompiled modules

DolphinXR can run a game on a *recompiled module*: the game's own PowerPC code, turned into C and
compiled ahead of time for the machine that plays it. Dolphin then loads the game's code as a
native library instead of recompiling it while the game runs (the JIT). On Vision Pro, where apps
may not generate code, a module is what makes a game run at full speed.

**Where a JIT is allowed, the JIT is faster**, about 3 times. On a Quest 3 in VR, Super Mario
Sunshine runs at 37 FPS on its module and 57 on the JIT. On a PC (Ryzen 7 5800X, speed limit off), in
millions of processor cycles per field and in speed:

| Game | Module | JIT |
| --- | --- | --- |
| Mario Kart: Double Dash!! | 11, 560% | 3.6, 970% |
| Mario Kart Wii (time trial) | 22, 290% | 6.1, 660% |
| Mario Kart Wii (race, 12 karts) | 53, 130% | 16, 400% |
| Super Mario Sunshine | 26, 250% | 10, 600% |
| Kirby Air Ride | 28, 220% | 11, 470% |
| Sonic Adventure DX | 67, 100% | 21, 260% |
| Sonic Heroes (the intro) | 67, 100% | 12, 510% |

So a PC gains nothing from a module except to try or debug it there, and a Quest loses speed. The
difference comes from the size of the code (54 MB for Sunshine's 4 MB executable) and from the checks
a module makes where the JIT relies on page faults.

A module is built per game and per platform, from **your own disc**. It contains the game's code:
do not share it. Savestates, saves, cheats and VR patches work as on the JIT.

## Building a module on Windows

You need, on the PC:

- Visual Studio 2022 or its Build Tools, with *Desktop development with C++*, *C++ Clang Compiler
  for Windows* and *C++ CMake tools for Windows*
- Python 3 and Git
- for the Quest, the Android NDK (r27 or later) and adb

In Dolphin, right-click the game > **Recompiled Module...**, choose this PC or the connected Quest,
and press **Build**. Or run the script:

```powershell
.\Tools\StaticRecomp\build-module.ps1 -Image "D:\Games\My Game.iso" -Install                  # this PC
.\Tools\StaticRecomp\build-module.ps1 -Image "D:\Games\My Game.iso" -Platform quest -Install  # the Quest
Get-Help .\Tools\StaticRecomp\build-module.ps1 -Detailed
```

The first build also downloads and builds [DolRecomp](https://github.com/aharonahdoot/DolRecomp),
the program that turns PowerPC code into C. A game takes several minutes, most of them in the last
step, which optimizes the whole module. The tools and builds are in
`%LOCALAPPDATA%\DolphinXR\StaticRecomp`.

A PC module needs a processor with AVX2 and FMA (Intel since 2013, AMD since 2015).

## Building for macOS and Vision Pro

`build-module.sh`, on a Mac: see its header, and `Source/visionOS/README.md`.

## Playing with a module

A game that has a module uses it by itself, and says so on the screen when it starts. The module is
`g<GameID>_recomp.dll` (`.so`, `.dylib`) in the `StaticRecompModules` folder of Dolphin's user
folder; on Vision Pro, inside the app.

It is not used when:

- **Use Recompiled Modules** is off (Settings > Advanced; `[Core] StaticRecompModule = False` in a
  game's INI turns it off for that game);
- another CPU emulation engine than the default is selected;
- netplay or a movie is active;
- it was built for another version of Dolphin or another revision of the game. Dolphin says so, and
  the game runs on the JIT: build the module again.

Code the module does not hold runs on Dolphin's interpreter, which is slow: a game whose code is
only partly covered can be slower still. So is a function that a cheat or a VR patch changes: Mario
Kart Wii with four Gecko codes takes 40% more processor time. The debugger's breakpoints do not stop
in a module's code.

If a game misbehaves only with its module, first try `[Core] StaticRecompIdleSkip = False` in its
INI: busy-wait loops are then run instead of skipped.

## Games with modules of their own (.rel)

Many games load part of their code from `.rel` files. By default the script compiles every `.rel`
on the disc, linked at made-up addresses; the module follows each of them to wherever the game puts
it. `recipes/<GameID>.json` changes that for one game:

| Key | Meaning |
| --- | --- |
| `name`, `note` | Shown during the build |
| `rels` | `movable` (default), `fixed` (one `.rel`, always loaded at the same address) or `none` |
| `rel`, `relBase`, `relBss` | For `fixed`: the file, its address, and its BSS's when the game allocates it apart. The Agent Server's `list_modules` shows them for a running game |

F-Zero GX assembles its main module in memory. Dump it from the running game with
`STATICRECOMP_REL_DUMP_DIR` and `STATICRECOMP_REL_DUMP_PCS`, then give every module to
`-MovableRel`.

## Diagnostics

Environment variables, read when a game starts. Their output goes to stderr.

| Variable | Effect |
| --- | --- |
| `STATICRECOMP_FALLBACK_STATS=1` | When the game stops: what ran on the interpreter, by address and opcode |
| `STATICRECOMP_LOCKSTEP=1` | Runs each entry into the module on the interpreter too, once, and prints the differences (slow). `_START`, `_LIMIT`, `_MAXREPORT` (0: all), `_STEPCAP`, `_WHITELIST`, `_TRACE`, `_REPEAT` narrow it |
| `STATICRECOMP_NO_IDLE_SKIP=1` | Busy-wait loops are run, not skipped |
| `STATICRECOMP_MODULE=<file>` | The module to load, whatever the game |

Three kinds of lockstep reports are not errors of the module:

- `fpscr` with extra bits in 0x1F000 on the interpreter's side: Dolphin's interpreter does not clear
  the previous compare's result (the JITs do);
- `fpscr` 0x20000 and 0x40000 (inexact flags): only the interpreter keeps them;
- registers a few iterations apart when `end` is the head of a loop: the module leaves long loops on
  a cycle budget, and the interpreter counts some instructions differently.

## What is where

- `build-module.ps1`, `build-module.sh`: the builds. `recipes/`: per-game options.
- `patches/dolrecomp-wii-rel.patch`: the changes to DolRecomp the modules need.
- `rel_link.py`, `sacomp_unpack.c`: the `.rel` files. `psfast.py`: paired-single fast paths (NEON).
- `entries.py`: prunes the entry points of the generated functions, so that the compiler can keep
  guest registers in host registers across instructions (15% fewer cycles on the PC above). The
  Windows script always runs it; `build-module.sh` does with `--prune-entries`.
- `module-template/`: the CMake project that compiles a module.
- `Externals/GXRuntime`: the guest CPU's state and helpers, part of each module.
- `Source/Core/Core/PowerPC/StaticRecomp`: the CPU core that loads and runs them. A change to
  `StaticRecompABI.h`, or to the layout of GXRuntime's `CPUState`, means building every module again:
  bump the ABI version there, so that old modules are refused. Fields added at the end of `CPUState`
  can keep them working, as modules of CPU ABI 4 do on 5 (`DescriptorProblem` in
  `StaticRecompCore.cpp`).
