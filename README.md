# Trials HD for Windows (static recompilation)

An unofficial native Windows port of the Xbox Live Arcade game **Trials HD**
(title ID `5841095A`). The game's Xbox 360 PowerPC code is translated into C++
with [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) and runs against
a Windows runtime written for it (`runtime/`): Direct3D 12 rendering with
shaders translated from Xenos microcode, WASAPI audio, XInput and keyboard
input.

**To build and play it from your own copy of the game, download
`TrialsHD-Installer-<version>.zip` from
[Releases](https://github.com/jadekitten/trials-hd-recomp/releases), unzip it
and run `Install.bat`** (a guided installer that can also install the build
tools), or follow [SETUP.md](SETUP.md).

> **Legal notice.** This is a fan project. It is not affiliated with or
> endorsed by RedLynx, Ubisoft or Microsoft. Trials HD and its trademarks
> belong to their owners. This repository contains no game code, data or
> assets: you need your own legally obtained copy of the game, and the build
> translates it on your machine. Do not share the generated code (`ppc/`), the
> `Trials.exe` you build or the game files. The project's own source is under
> the [MIT license](LICENSE).
>
> The MIT license covers the files in this repository only. It does not cover
> Trials HD, its code or data, or anything generated from them (such as the
> `ppc/` folder and the `Trials.exe` built from your copy of the game), which
> remain the property of their owners. XenonRecomp and FFmpeg are under their
> own licenses.

## Status

Playable at 60 fps. Not every track has been ridden yet: see the gaps below.

**Works**
- Menus, the beginner and medium tracks and skill games tried so far
- The Big Pack and Big Thrills DLC: every DLC track loads and rides
- Graphics: deferred lighting, shadows, auto exposure, fog, depth of field,
  glow, particles
- Sound effects, XMA audio (via FFmpeg) and music
- Achievements (pop-up, list, kept on disk), saved progress and settings
- Keyboard (rebindable) and XInput controllers
- Window and borderless fullscreen, settings file, crash reports

**Known gaps**
- Not yet checked track by track: the remaining base tracks and the
  tournaments.
- The track editor and saving custom tracks are untested.
- Leaderboards and other online features are offline.
- Distant haze on some tracks is a little weaker than on the console; no
  gamma ramp; non-16:9 screens get a stretched picture.
- Tested with scripted controller input only: a physical controller and
  rumble have not been tried.
- Needs a CPU with AVX2 and a Direct3D 12 GPU.

`PLAN.md` is the full development log, with what was fixed and how it was
checked.

## Reporting problems

Open an issue with your Windows version, CPU and GPU, what you did, and the
files `userdata\trials.log` and (after a crash) `userdata\crash_<date>_<time>.txt`.
Please don't attach game files or anything from `ppc/`.

## Developer notes

The rest of this file describes the project's layout, debugging options and
what was specific to this game.

### Layout

```
game/                 unpacked package (default.xex, data/*.pak, data/XACT/Music.xwb) - not redistributable
config/Trials.toml.in recompiler config template (regen.sh fills in 'functions')
config/Trials.toml    generated config
config/Trials_switch_tables.toml   generated jump tables
config/switch_hints.txt            manual case counts for unguarded switches
ppc/                  generated C++ (regen.sh)
tools/stfs_extract.py STFS (LIVE/CON/PIRS) package unpacker
tools/xexinfo/        dumps XEX sections/imports, finds save/restore helpers,
                      XEXINFO_BCTR=1 dumps code around every bctr
tools/switchscan/     jump table detector used instead of XenonAnalyse
tools/leafscan.py     finds vtable-only leaf functions missing from .pdata
tools/callgraph.py    call graph of the recompiled code (callers, callees, reachable imports)
tools/xdis.py         Xenos shader microcode disassembler (for dumped shaders)
tools/capture.py      converts F12 frame captures to PNG
tools/snap.ps1        runs Trials.exe, sends keys and saves window snapshots
config/leaf_functions.txt          its accumulated output (added to 'functions')
tools/recomp_patches/ changes made to XenonRecomp (new instructions)
runtime/              the Windows runtime (kernel, XAM, memory, files, GPU, window, audio)
XenonRecomp/          upstream clone, with tools/recomp_patches applied
work/                 logs and intermediate dumps
```

### Running

```
build\Trials.exe [game folder]
```

The game folder defaults to `game` next to the exe, in the working directory
or one level up. Saves and other written files go to `userdata/` next to the
exe.

Downloadable content (Big Pack, Big Thrills) is picked up automatically:
Trials.exe looks for the console layout `5841095A\00000002\<package file>`
up to two folders deep under `dlc\` next to the exe or in the game folder,
and under the game folder's parent and grandparent; `TRIALS_DLC=<folder;...>`
adds more places, `TRIALS_NO_DLC=1` turns it off. Each package is extracted
once to `userdata\dlc\` (your package files are only read). The DLC tracks
appear at the end of each difficulty's track list, marked with a "+".

Achievements work as on the console: the game awards them, a pop-up shows
"Achievement unlocked" with the picture and gamerscore, and they are kept in
`userdata\achievements\5841095A.txt`. The game's Achievements menu, or F9 at
any time, opens the list (Up/Down or the d-pad scroll, B/Backspace/Escape
closes it). With the DLC installed the list has its extra achievements (300G
in all). `TRIALS_ACHIEVEMENT_SOUND=0` mutes the pop-up chime. For testing,
`TRIALS_UNLOCK_ALL=1` lets every track and bike be started (without changing
the save) and `TRIALS_ACHIEVEMENT_TEST=<id>` has the game award one.

The log goes to stderr and `userdata/trials.log`; set `TRIALS_LOG=2` for
trace output (every kernel call that allocates, opens files, creates threads,
and GPU packet details). A crash prints the faulting guest function
(`sub_XXXXXXXX`), the guest address, and a host backtrace in which each frame
is one recompiled guest function.

Every 10 seconds the log gets a GPU line (swaps per second on the CPU and GPU
side, vblanks, packets, time the GPU spent waiting, misparsed packets, wait
timeouts), and now and then a table of the PM4 opcodes and wait sites seen.

The window (`runtime/window.cpp`) runs on its own thread. Alt+Enter or F11
toggles borderless fullscreen, F9 opens the achievement list; closing the
window ends the process. The keyboard is controller 1, merged with a pad if
one is connected. Default keys: Up/Down = throttle/brake, Left/Right = lean,
Space = A, Backspace = B, X = X, Y = Y, Enter = Start, Escape = Back,
Q/E = LB/RB, WASD = d-pad. Every binding, the hotkeys (F11, F9, F12) and the
achievement list's keys included, is in `userdata\keys.ini`, written with the
defaults on first run and re-read whenever it changes (`name = key, key`; an
empty value unbinds; delete the file to get the defaults back).
`TRIALS_HEADLESS=1` runs without a window, `TRIALS_VSYNC=0` presents without
waiting for the display, `TRIALS_D3D_DEBUG=1` enables the D3D12 debug layer,
and `TRIALS_FRONTBUFFER=1` shows the guest front buffer (detiled on the CPU)
when no resolve target matches it. F12 captures every resolve of the next
frame to `userdata/capture/` (convert with `python tools/capture.py`) and logs
that frame's draws.

`tools/snap.ps1` runs the exe with a window and drives it from a list of
steps (`wait:<s>`, `key:<vk>[:<ms>]`, `snap:<png>`), for scripted checks.

`runtime/gpu_state.cpp` tracks the shaders the game loads and every distinct
draw configuration, and writes `userdata/gpu_inventory.txt` every 30 seconds
(shaders, primitive types, vertex, texture and render target formats,
resolves). Shaders are translated to HLSL (`runtime/shader_translator.cpp`)
and compiled once; the bytecode is cached in `userdata/shader_cache/`.
`TRIALS_DUMP_SHADERS=1` also writes each shader's microcode and HLSL to
`userdata/shaders/`.

`TRIALS_WATCH` turns on slow diagnostic write watches (`runtime/gpu_watch.cpp`):
`TRIALS_WATCH=1` records the last writer (guest function and thread) of every
dword of the command buffer pool and prints them when a packet is misparsed;
`TRIALS_WATCH=ptr` reports, with a backtrace, any thread that moves the D3D
device's command write pointer backwards.

### Rebuilding

See SETUP.md for the full steps. Requires Visual Studio 2022 (C++ workload), LLVM/Clang (`clang-cl`), Python,
Git Bash. Build the tools with clang-cl via CMake + Ninja (a Visual Studio
x64 developer prompt with `C:\Program Files\LLVM\bin` on `PATH`):

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl
cmake --build build --target XenonAnalyse XenonRecomp XexInfo SwitchScan
```

Then regenerate everything and compile the generated code:

```
bash regen.sh
cmake --build build --target TrialsRecompLib Trials
```

`regen.sh` also runs `tools/leafscan.py`; if it reports new leaf functions,
run `regen.sh` again so they get entry points.

To start from the original package:

```
python -I tools/stfs_extract.py ../5841095A/000D0000/<package file> game
```

### Notes on what was game-specific

- **Jump tables.** XenonAnalyse found none: this compiler interleaves `nop`s
  and reorders `rlwinm`/`addi` inside switch sequences. `tools/switchscan`
  instead traces the `mtctr` register backwards through the data flow. All
  guarded tables are validated against `.pdata` function bounds.
- **Functions missing from `.pdata`.** Functions with inline jump tables
  have no `.pdata` entry. switchscan derives their bounds from the gap
  between neighbouring entries (skipping padding, split at `bl` targets) and
  emits them for the config's `functions` list.
- **CTR-chain switches.** Small switches are also compiled as chains of
  `mtctr; bdzf; bdzf; ...`. When one of these sits in a function missing
  from `.pdata`, the recompiler's analysis cuts the function short. switchscan
  emits explicit bounds for those functions too (43 explicit functions in total).
- **`0x8242CB54`** has no bounds check in straight-line code. It shares index
  `r29` and its 16-case bound with the switch at `0x8242C848`
  (`config/switch_hints.txt`).
- **Instructions.** 56 PowerPC/VMX instructions that XenonRecomp did not
  implement were added (update-form loads/stores, `addc`/`addme`/`subfze`/`eqv`,
  `bdzf`/`bdnzt`/`cror`/`crorc`, 16-bit VMX arithmetic/shift/compare, packs,
  `vslo`, `vsel128`, `vcfpuxws128`). Most of the VMX ones are in the
  `.embsec_*` sections (media/codec code). They follow upstream conventions
  and are covered, with physics-relevant float/vector math, by the
  instruction tests in `tests/insn/` (`tests/insn/run.bat`; no game files
  needed). Vector multiply-adds use FMA to match the hardware's single
  rounding.
- **`setjmp`/`longjmp`** are at `0x822FA320`/`0x822FA000` (configured in
  `Trials.toml.in`); libjpeg's error handling depends on them.
- **Leaf functions without `.pdata`.** Tiny getters reached only through
  vtables or function pointers (e.g. `lbz r3,32(r3); blr`, qsort comparators)
  were folded into the preceding function. `tools/leafscan.py` finds code
  pointers in data and in `lis`/`addi` pairs that land on a function boundary.
- **More instructions.** `vcmpbfp(128)`, `blrl`, and the FLOAT16_2 forms of
  `vpkd3d128`/`vupkd3d128` were missing (they compiled to traps).

### Notes on the runtime

- **Physical memory.** The 0xA0000000 (64 KiB pages), 0xC0000000 (16 MiB) and
  0xE0000000 (4 KiB) views are one pagefile section mapped three times, so they
  alias like on the console. The 0xE0000000 view is offset by one page
  (VA `0xE0000000 + x` is physical `x + 0x1000`); the game bakes this into GPU
  addresses, so that view is mapped at section offset 0x1000. The whole section
  is committed because the game reads past the ends of its buffers.
- **GPU interrupts** are delivered once per hardware thread in the packet's CPU
  mask, with the PCR's processor number set to that thread. The game's handler
  acknowledges by clearing its CPU's bit in a pending mask the GPU waits on.
  Its vblank work only runs while bit 0 of register 0x1951 is set.
- **Audio callbacks** get a pointer to a cell holding the registered context,
  not the context itself.
- **Indirect calls** to addresses without a recompiled function stop with the
  target and caller (`indirect call to X ... from lr=Y`).
- **Thread ids.** The guest's `GetCurrentThreadId` reads `KTHREAD+0x14C`.
  D3D compares it with the device's owner thread: other threads (the job
  pool's texture loaders) must queue their cache flushes instead of writing the
  device's command buffer. With the field left at 0 every thread looked like
  the owner, two threads appended to one command buffer at once, and the
  command stream was corrupted. Each KTHREAD now carries its thread id.
- **`VdSwap`** must write all 64 dwords that D3D reserves for it in the command
  buffer; D3D skips past them without clearing them, so once the 2 MiB command
  buffer pool wrapped they held stale commands. `VdSwap` writes one type-3
  packet with a private opcode (`0x64`) spanning the block, carrying the front
  buffer address and size; the command processor counts a presented frame when
  it reaches that packet, in stream order.
- **Command processor.** Ring packets may straddle the end of the ring; reads
  wrap. The read pointer is written back after each ring packet. Host cache
  flushes (`COHER_STATUS_HOST`) complete immediately. `WAIT_REG_MEM` blocks
  until its condition holds (up to 2 s, then it logs a timeout); the per-frame
  wait for the vblank interrupt sleeps on a condition variable. VBlank runs at
  59.94 Hz from a high-resolution waitable timer.
- **D3D command buffer layout** (useful for the renderer): D3D records into a
  2 MiB pool (`device+48` is the write pointer, `device+56` the soft limit),
  kicks segments into the ring as `INDIRECT_BUFFER` packets, and learns how far
  the GPU got from `EVENT_WRITE_SHD` markers (pool address | 2-bit lap count)
  written to `device[10896]+4`. Small allocations (cache flush stubs) come from
  the same pool after the current segment's end.
