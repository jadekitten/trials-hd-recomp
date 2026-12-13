# Setting up Trials HD for Windows

This project turns your own copy of the Xbox 360 game **Trials HD** (XBLA, title
ID `5841095A`) into a native Windows program. It contains no game code or data:
you supply the game, and the build translates it on your machine. The program
you build is for your own use. It contains code derived from the game, so do
not share `Trials.exe`, the `ppc/` folder or the game files.

## What you need

- Windows 10 or 11, 64-bit, a CPU with AVX2 (Intel Haswell / AMD Zen or newer)
  and a GPU with Direct3D 12.
- Your Trials HD package from an Xbox 360 hard drive or USB stick:
  `5841095A/000D0000/<package file>`. DLC packages (Big Pack, Big Thrills) are
  optional: `5841095A/00000002/<package file>`.
- Visual Studio 2022 with "Desktop development with C++", and the
  **C++ Clang tools for Windows** component (clang-cl).
- CMake 3.20+ and Ninja (both come with Visual Studio), Git for Windows
  (Git and Git Bash) and Python 3.
- FFmpeg 8.x, LGPL shared build for win64 (for the game's XMA audio):
  `ffmpeg-n8.1-latest-win64-lgpl-shared-8.1.zip` from the
  [FFmpeg-Builds releases](https://github.com/BtbN/FFmpeg-Builds/releases/tag/latest)
  (about 80 MB). Unzip it into `thirdparty/ffmpeg/`, so that
  `thirdparty/ffmpeg/ffmpeg-n8.1-latest-win64-lgpl-shared-8.1/bin` holds the
  DLLs, or pass `-DFFMPEG_DIR=<folder>` to CMake. In Git Bash, from this folder:

  ```
  mkdir -p thirdparty/ffmpeg && cd thirdparty/ffmpeg
  curl -LO https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-n8.1-latest-win64-lgpl-shared-8.1.zip
  unzip -q ffmpeg-n8.1-latest-win64-lgpl-shared-8.1.zip && cd ../..
  ```

## The easy way: the installer

Download `TrialsHD-Installer-<version>.zip` from the project's
[Releases](https://github.com/jadekitten/trials-hd-recomp/releases) page,
unzip it to a short path without spaces and double-click **`Install.bat`**.
The zip already has XenonRecomp (patched) and FFmpeg. From a git checkout
`Install.bat` works too; it then downloads those two itself. The installer
window:

1. checks that the tools are there; **Install missing tools** installs
   Visual Studio Build Tools (with clang-cl and CMake), Git for Windows and
   Python through winget, or adds missing components to an existing Visual
   Studio (Windows asks for permission), and each item also links to its
   download;
2. finds your Trials HD package and DLC next to this folder (or lets you
   browse to them) and asks where to install;
3. gets XenonRecomp and FFmpeg, unpacks and translates the game, compiles it
   (15 to 30 minutes), and copies the game, its DLC and shortcuts to the
   install folder;
4. offers to start the game.

Run it again after updating this folder: steps whose results are already
there are skipped. Its log is `work\install.log`. For scripted installs:
`Install.bat -Auto -Package "<package file>" -Dest "<folder>"`.

The steps below do the same by hand.

## 1. Get the recompiler

From this folder, in Git Bash:

```
git clone https://github.com/hedge-dev/XenonRecomp.git
cd XenonRecomp
git checkout ddd128b
git submodule update --init --recursive
git apply ../tools/recomp_patches/xenonrecomp.patch
cd ..
```

The patch adds the instructions Trials needs, fused vector multiply-adds and
the instruction-test mode.

## 2. Unpack the game

```
python -I tools/stfs_extract.py "<path>/5841095A/000D0000/<package file>" game
```

`game/` now holds `default.xex`, `data/*.pak` and `data/XACT/Music.xwb`.

## 3. Build

Open an "x64 Native Tools Command Prompt for VS 2022", add LLVM to `PATH`
(`set PATH=C:\Program Files\LLVM\bin;%PATH%`, or the Visual Studio LLVM
folder), then:

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl
cmake --build build --target XenonRecomp XexInfo SwitchScan
```

Then, in Git Bash, translate the game (a few minutes):

```
bash regen.sh
```

If it reports new leaf functions, run `bash regen.sh` once more. Then build
the game (the translated code is large; this takes a while):

```
cmake --build build --target Trials
```

Optional: `tests\insn\run.bat` checks the recompiler's instructions (181
tests; no game files needed).

## 4. Play

Put the game where `Trials.exe` finds it: a folder named `game` next to
`Trials.exe` or one level up (the build already works from `build/`), or set
`game_path` in `userdata\settings.ini`, or pass the folder on the command line:

```
build\Trials.exe
```

`tools\make_dist.ps1` copies `Trials.exe` and the DLLs it needs into
`dist\TrialsHD\` if you want a tidy folder to play from (still for your own use
only).

DLC: keep each DLC package in its Xbox folder layout,
`<any folder>\5841095A\00000002\<package file>`, and put `<any folder>` in a
folder named `dlc` next to `Trials.exe` or inside the game folder, or next to
the game folder itself (e.g. `..\Trials HD - Big Pack\5841095A\00000002\...`).
`TRIALS_DLC=<folder>;<folder>` adds more places. The packages are unpacked into
`userdata\dlc\` on first use; the originals are only read.

### Settings

`userdata\settings.ini` is created on first run with comments:

| Setting | Default | Meaning |
|---|---|---|
| `game_path` | empty | Folder with `default.xex` |
| `fullscreen` | 0 | Start in borderless fullscreen (Alt+Enter / F11 toggles) |
| `window_width`, `window_height` | 1280, 720 | Window size; the game renders at 1280x720 and is scaled |
| `vsync` | 1 | Wait for the display refresh |
| `audio_device` | empty | Part of an output device's name; `trials.log` lists them |
| `volume` | 100 | Master volume, 0-100 |
| `mute` | 0 | No sound |
| `achievement_sound` | 1 | Sound when an achievement unlocks |

Any setting can also be given as an environment variable `TRIALS_<NAME>`
(e.g. `TRIALS_VSYNC=0`), which wins over the file.

Keys are in `userdata\keys.ini` (also created on first run). A controller
(XInput) works as controller 1 together with the keyboard.

### Saves, achievements and logs

All in `userdata\`: `profile\` (progress and settings), `achievements\`,
`trials.log` (the last run's log) and, after a crash, `crash_<date>_<time>.txt`.
Please include the crash file and `trials.log` with a bug report.

## Updating

After pulling changes: rebuild the tools, run `bash regen.sh` if anything in
`XenonRecomp/`, `tools/` or `config/` changed (re-apply the patch first if it
changed), then build `Trials` again.
