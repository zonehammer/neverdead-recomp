<p align="center"><img src="docs/banner.jpg" alt="NeverDead Recompiled: Immortal Edition, native PC port" width="100%"></p>

<h1 align="center">NeverDead Recompiled: Immortal Edition</h1>

<p align="center">A native Windows port of <b>NeverDead</b> (Xbox 360, 2011, Rebellion / Konami), built from your own disc.</p>

<p align="center">
  <a href="https://github.com/zonehammer/neverdead-recomp/releases/latest"><img src="https://img.shields.io/github/v/release/zonehammer/neverdead-recomp?label=release&color=ffd00c" alt="Latest release"></a>
  <a href="https://github.com/zonehammer/neverdead-recomp/actions/workflows/windows.yml"><img src="https://img.shields.io/github/actions/workflow/status/zonehammer/neverdead-recomp/windows.yml?branch=main&label=build" alt="Build status"></a>
  <img src="https://img.shields.io/badge/Windows-10%20%7C%2011-3c3c40" alt="Windows 10 and 11">
  <a href="LICENSE"><img src="https://img.shields.io/badge/licence-MIT-8a929c" alt="MIT licence"></a>
</p>

<p align="center">
  <a href="https://github.com/zonehammer/neverdead-recomp/releases/latest"><b>Download</b></a> ·
  <a href="#screenshots">Screenshots</a> ·
  <a href="#features">Features</a> ·
  <a href="#installing-windows-1011-64-bit">Installing</a> ·
  <a href="https://github.com/zonehammer/neverdead-recomp/issues">Report a problem</a>
</p>

<p align="center">
  <a href="https://ko-fi.com/zonehammer"><img src="docs/ko-fi.svg" alt="Brought back a favourite? These ports are free. If you're having fun, buy me a coffee and help fuel the next one: ko-fi.com/zonehammer" width="100%"></a>
</p>

> [!IMPORTANT]
> **This repository contains no game data.** You need your own copy of NeverDead
> for Xbox 360. Setup extracts your disc and builds the game on your PC.

## Screenshots

The launcher:

| | |
|:---:|:---:|
| <img src="docs/screenshots/launcher-general.jpg" alt="Launcher, General page"> | <img src="docs/screenshots/launcher-display.jpg" alt="Launcher, Display page"> |
| <img src="docs/screenshots/launcher-graphics.jpg" alt="Launcher, Graphics page"> | <img src="docs/screenshots/launcher-effects.jpg" alt="Launcher, Effects page"> |
| <img src="docs/screenshots/launcher-controls.jpg" alt="Launcher, Controls page"> | <img src="docs/screenshots/launcher-cheats.jpg" alt="Launcher, Cheats page"> |

The F1 menu over the running game:

| | |
|:---:|:---:|
| <img src="docs/screenshots/f1-menu.jpg" alt="The F1 menu over the game"> | <img src="docs/screenshots/f1-effects.jpg" alt="The F1 menu, Effects page"> |

The game:

| | |
|:---:|:---:|
| <img src="docs/screenshots/prologue.jpg" alt="The Prologue"> | <img src="docs/screenshots/gameplay.jpg" alt="Bryce in the Asylum"> |
| <img src="docs/screenshots/prompts.jpg" alt="Keyboard prompts in the Prologue"> | <img src="docs/screenshots/cutscene.jpg" alt="A story scene in the Prologue"> |

At 21:9:

<img src="docs/screenshots/ultrawide.jpg" alt="The Prologue at 21:9">

## Features

| | |
|---|---|
| **Frame rate** | 30 (the game's own and the default), 40, 60, 120 and up to 360 or your monitor's rate; films always play at 30 |
| **Resolution** | 720p, 1440p or 4K settings; the game draws its scene at 1120x640, so they render it at 1120x640, 2240x1280 and 3360x1920 |
| **Ultrawide** | 21:9 and 32:9 with a wider view and nothing stretched, fitted to your screen or window, or chosen by hand. The HUD keeps its shape in the middle; menus, loading screens and films stay 16:9 |
| **Field of view** | 50 to 170 degrees (the game's own is 77), changes straight away |
| **V-Sync and pacing** | Even frame pacing with V-Sync on fixed-refresh screens, such as 40 FPS at 120 Hz |
| **Handheld preset** | One button for the ROG Ally, Legion Go and similar: 720p upscaled with AMD FSR, 40 FPS, shaders built before play |
| **Mouse aim** | The mouse turns the camera directly, always by the same angle, not through a pretend stick; play with WASD or your own key bindings |
| **Button prompts** | Xbox, PlayStation or keyboard / mouse; they follow the controller you have connected at the start, or you pick |
| **Game effects** | Sliders from 0 to 200% for bloom, depth of field, colour tint, ambient shadows, fog, light shafts and light glow; 100% is the game's own look |
| **Screen filters** | Grindhouse, Immortal, Demon Hunter, Archive Reel, Arcade, Night Vision, Blood Rage, Noir and Vivid, each from 0 to 200% |
| **Picture** | FXAA and SMAA, AMD FSR and CAS, NVIDIA NIS, 16x texture filtering, brightness, contrast, gamma and colour |
| **Controls** | Controllers with vibration, a controller test, and key bindings for keyboard and mouse, with two keys per action |
| **Cheats** | No limb loss, infinite health, no damage, infinite ammo and kill all enemies, for Bryce only, all off unless you turn them on. **Toughness** (100 to 400%) makes Bryce take less damage, so limbs come off less often |
| **Fixes** | Correct lighting on the fast render path, and no thin dark lines at 1440p and 4K |
| **Launcher and F1 menu** | In the style of the game's own Options pages; both work with a controller (hold Back + Start to open the F1 menu) and fit a 720p screen |
| **Saves** | Backed up when you start the game, with import from a backup, Xenia or another PC |
| **Languages** | English, German, French, Spanish and Italian |

## Status

**Playable from the title screen through gameplay**, with picture, audio, input and saves.

- **Tested for 1.3.0:** the new features were checked in the Prologue and the start of the Asylum, at 16:9, 21:9 and 32:9.
- **On a handheld:** a few levels have been completed on a ROG Ally with the Handheld preset, and it plays well so far.
- **Tested for 1.3.1:** the sharper picture was checked in the Prologue.
- **Not confirmed yet:** the 1.3.1 picture fix in later levels, at ultrawide and with Vulkan; later levels at ultrawide, the markers on enemies and objects at ultrawide, the new 1.3.0
  features on Linux, and the game speed at 40 and 120 FPS through a whole level.

Please [report](https://github.com/zonehammer/neverdead-recomp/issues) what you find.

## What's new

**1.3.1**
- **Sharper picture at 1440p and 4K:** the scene came out at close to 720p at those settings. It now has the full detail.
- **Skip intro movies works:** the Rebellion logo is skipped, without its sound.
- **Two keys per action:** changing one key no longer removes the other, in the launcher and the F1 menu.

**1.3.0**
- **Ultrawide:** 21:9 and 32:9, in the launcher and the F1 menu (Display, Picture shape).
- **Effects page:** seven of the game's own effects from 0 to 200%, in the launcher and the F1 menu.
- **Screen filters** now go up to 200% strength.
- **True mouse aim:** the same mouse movement always turns the camera by the same angle, at any frame rate. Aim assist
  stays with the controller. **Native mouse look** under Controls switches back to the old way.
- **Splash screen** while the game starts.
- New artwork for the launcher and this page.

**1.2.1** Controller support is back in the launcher (1.2.0 removed it by accident).\
**1.2.0** New look for the F1 menu and the launcher.\
**1.1.8** The F1 menu works with a controller (hold Back + Start).\
**1.1.7** No more automatic screenshots (a picture of the screen every 5 seconds, several GB).\
**1.1.6** Cheats and a toughness slider.\
**1.1.5** Even frame pacing with V-Sync on fixed-refresh screens (40 FPS on 120 Hz handhelds).\
**1.1.4** Setup works with LLVM installed but not Visual Studio's C++ tools.\
**1.1.3** No exploded or see-through models after pausing, field of view no longer widens on every pause, much lower CPU use.\
**1.1.2** Field of view above 77 without things popping in at the screen edges.\
**1.1.1** No frame rate drop with the sword; the ROV setting is kept.\
**1.1.0** Immortal Edition F1 menu, 40 FPS handheld preset.\
**1.0.0** First release.

## Installing (Windows 10/11, 64-bit)

You need your own NeverDead disc image, or the folder of an already extracted disc, and about 15 GB of free space
(the extracted disc takes 6.4 GB of it), besides the disc image itself.

1. Download **NeverDeadSetup.exe** from the
   [latest release](https://github.com/zonehammer/neverdead-recomp/releases/latest).
2. Run it, choose your disc image (or extracted folder) and a folder to install to, and press
   **Install**. It downloads the build tools it needs (Git, CMake, Ninja, Clang, Python),
   gets this source code, extracts your disc and builds the game on your PC. The first build
   takes a while.
3. Start **NeverDead Recompiled** from the desktop shortcut: the launcher has the settings,
   then press **Play**. In game, F1 (or Back + Start on a controller) opens the settings overlay.

The launcher's **Check for updates** / **Update now** gets and builds new releases; your
saves and settings stay.

## Linux / Steam Deck / Bazzite

Add `NeverDeadLauncher.exe` to Steam as a non-Steam game and run it with Proton. Direct3D 12
is used by default (through vkd3d-proton). To try Xenia's Vulkan renderer instead, set the
launch options to `ND_GPU=vulkan %command%`. On a handheld, press **Handheld preset** in the launcher.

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

The game is made native by **static recompilation**: its PowerPC code is translated to C++ and compiled
for x64, then run on a small runtime that plays the part of the console.

1. `tools/prepare_game.py` extracts the disc into `game/extracted/`.
2. A patched XenonRecomp translates `default.xex` into C++ files in `generated/ppc/`,
   guided by `config/NeverDead_config.toml` and `config/NeverDead_switch_tables.toml`.
3. `runtime/` provides what the console did: guest memory, threads and synchronisation,
   files, input, achievements and the kernel/XAM functions.
4. The GPU commands the game submits run through Xenia's command processor and shader
   translator; XMA audio is decoded by Xenia's decoder and played with XAudio2.

Hooks, causes and test switches are in [docs/HANDOVER.md](docs/HANDOVER.md).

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
- Sowa_95's "Unlock FPS" patch in [Xenia Canary's game patches](https://github.com/xenia-canary/game-patches): the
  frame rate option is based on it.

It is built on the runtime, launcher and tools of the earlier recomps:
[Splatterhouse](https://github.com/zonehammer/Splatterhouse-recomp),
[Fracture](https://github.com/zonehammer/Fracture-recomp),
[Dark Sector](https://github.com/zonehammer/darksector-recomp),
[Fight Night Champion](https://github.com/zonehammer/fightnight-recomp),
[Conan](https://github.com/zonehammer/conan-recomp) and
[WET](https://github.com/zonehammer/wet-recomp). The ultrawide method and the splash screen come from
[Afro Samurai](https://github.com/zonehammer/AfroSamurai-Recomp).

## Legal

NeverDead Recompiled's own code is released under the [MIT licence](LICENSE); the
third-party projects keep their own licences. This project contains no game code or assets
and is intended for people who own a legitimate copy of NeverDead. It is not affiliated
with or endorsed by Konami or Rebellion. NeverDead is a trademark of its owners.
