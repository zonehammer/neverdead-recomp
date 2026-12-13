# NeverDead Recompiled: Immortal Edition

![NeverDead Recompiled: Immortal Edition](docs/banner.jpg)

A native Windows port of **NeverDead** (Xbox 360, 2011, Rebellion / Konami), made by
statically recompiling the game's PowerPC code into C++ with XenonRecomp and running it on
a small runtime with Xenia's GPU and audio emulation.

It builds on the runtime from zonehammer's earlier recomps (WET, Conan, Fight Night
Champion, Dark Sector, Fracture and Splatterhouse).

**This repository contains no game data.** You need your own copy of NeverDead. The build
extracts your disc and generates the C++ on your machine; neither is ever committed.

## Status

Early setup. The repository, runtime and CI are in place; the game has not been
recompiled or booted yet.

- [x] Repository and CI (Windows clang-cl and llvm-mingw, Linux cross-build)
- [ ] Extract the disc and recompile `default.xex`
- [ ] First boot and a picture on screen
- [ ] Audio, input, saves
- [ ] Launcher options, Setup installer, first release

## Building by hand

1. Install [Python 3](https://www.python.org/downloads/) (tick "Add python.exe to PATH"),
   [Git for Windows](https://git-scm.com), CMake and Ninja (`pip install cmake ninja`) and
   the latest **llvm-mingw** release (`llvm-mingw-<date>-ucrt-x86_64.zip` from
   [github.com/mstorsjo/llvm-mingw/releases](https://github.com/mstorsjo/llvm-mingw/releases)),
   unzipped with its `bin` folder on your `PATH`.
2. Build:

   ```bat
   git clone --recursive https://github.com/zonehammer/neverdead-recomp.git
   cd neverdead-recomp
   python tools\build.py --iso "D:\path\to\NeverDead.iso"
   ```

   This extracts the disc into `game\extracted`, recompiles `default.xex` into
   `generated\ppc` and builds everything.
3. Run `build\runtime\NeverDeadLauncher.exe` (settings, then Play) or
   `build\runtime\NeverDeadRecomp.exe`. Problems: include `neverdead.log` (next to the exe).

## How it works

1. `tools/prepare_game.py` extracts the disc into `game/extracted/`.
2. A patched XenonRecomp translates `default.xex` into C++ files in `generated/ppc/`,
   guided by `config/NeverDead_config.toml` and `config/NeverDead_switch_tables.toml`.
3. `runtime/` provides what the console did: guest memory, threads and synchronisation,
   files, input, achievements and the kernel/XAM functions.
4. The GPU commands the game submits run through Xenia's command processor and shader
   translator; XMA audio is decoded by Xenia's decoder and played with XAudio2.

## Credits

- Art (icon, launcher banner, this page's banner): zonehammer.
- [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) (hedge-dev): the recompiler.
- [splatterhouse-PC](https://github.com/mattfj10/splatterhouse-PC) by mattfj10 (MIT):
  XenonRecomp fixes carried over from the Splatterhouse recomp.
- [Xenia](https://github.com/xenia-project/xenia) and
  [Xenia Canary](https://github.com/xenia-canary/xenia-canary): GPU and audio emulation, and
  the reference for the console's behaviour.
- [FNC Reborn](https://github.com/whompay/FNCReborn): fixes carried over from Fight Night.
- [SDL2](https://www.libsdl.org/), [Dear ImGui](https://github.com/ocornut/imgui),
  [FFmpeg](https://ffmpeg.org/), [NVIDIA Image Scaling](https://github.com/NVIDIAGameWorks/NVIDIAImageScaling).

## Legal

NeverDead Recompiled's own code is released under the [MIT licence](LICENSE); the
third-party projects keep their own licences. This project contains no game code or assets
and is intended for people who own a legitimate copy of NeverDead. It is not affiliated
with or endorsed by Konami or Rebellion. NeverDead is a trademark of its owners.
