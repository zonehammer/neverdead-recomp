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

**1.3.0 released.** Playable from the title screen through gameplay with picture, audio,
input and saves. Settings are in the launcher (before play) and the F1 menu (in game).

What's done:

- [x] Disc extraction and recompilation of `default.xex` (160 jump tables, 188 function bounds)
- [x] Boot, picture, audio, input and saves
- [x] FPS unlock: the game's own frame limiter follows the `fps` option (30, 40, 60 up to 360);
      videos always play at 30 FPS
- [x] Field of view slider (50-170 degrees) in the F1 menu and the launcher
- [x] Ultrawide (**Picture shape**: 16:9, Automatic, 21:9 or 32:9): play fills the screen and sees more at the sides,
      the HUD keeps its shape in the middle; menus, loading screens and films stay 16:9
- [x] Sliders from 0 to 200% for the game's own effects: bloom, depth of field, colour tint, ambient shadows, fog,
      light shafts and light glow (100% = as the game made them)
- [x] Splash screen while the game starts (4 seconds, then it fades; `ND_NO_SPLASH=1` turns it off)
- [x] True mouse aim: the mouse turns the camera directly, the same angle for the same movement at any frame rate
      (**Native mouse look** in F1 > Controls and the launcher, on by default)
- [x] Button prompts: Automatic, Xbox, PlayStation or keyboard / mouse (drawn in, no PS3 disc needed)
- [x] Screen filters with a strength slider (0 to 200%), the same in the launcher and the F1 menu:
      Grindhouse, Immortal, Demon Hunter, Archive Reel, Arcade, Night Vision, Blood Rage,
      Noir and Vivid
- [x] Fixed thin dark vertical lines at 2x / 3x resolution scale
- [x] Correct lighting without ROV. NeverDead lights its scene in a -32..32 fixed-point HDR
      render target with destination-alpha blending. Xenia's render target path stored it as
      SNorm divided by 32, which made the scene far too dark. It's now stored as 16-bit
      floats (Direct3D 12 and Vulkan), so the faster render target path is the default
      again. ROV stays available as **Render path** in the launcher and the F1 menu (`rov_path = 1`). About 3.4 ms of GPU time
      per frame instead of about 6.5 ms on ROV at 2x scale.
- [x] Handheld preset (launcher and F1 menu) for handheld PCs such as the ROG Ally or
      Legion Go (Ryzen Z1 Extreme): 720p upscaled with AMD FSR, FXAA, 40 FPS (divides evenly into
      120 Hz screens), render target path, shaders built before play
- [x] Cheats (F1 > Cheats, and Cheats in the launcher), the game's own development cheats for
      Bryce only: no limb loss, infinite health, no damage, infinite ammo, kill all enemies;
      plus a **Toughness** slider (100-400%: Bryce takes half the damage at 200%, so limbs
      come off less often)
- [x] F1 settings overlay with Reset to defaults; launcher with saves, backups and key binding
- [x] The F1 menu and the launcher are drawn after the game's own Options pages, and fit a 720p screen; the game shows
      through the F1 menu while you change its picture
- [x] The F1 menu works with a controller: hold **Back + Start** (View + Menu) to open or close it; D-pad or left stick
      move, A selects, B goes back to the sections, then closes, LB / RB change section, left / right change sliders and lists, the right stick scrolls

Next:

- [x] First release (1.0.0); 1.1.0: Immortal Edition F1 menu, 40 FPS handheld preset; 1.1.1: no FPS drop with the sword (controller reads), ROV setting kept; 1.1.2: FOV above 77 without pop-in at the screen edges; 1.1.3: no exploded or see-through models after pausing, FOV no longer widens on every pause, much lower CPU use (frame limiter and idle threads sleep instead of spinning), fast memory tracking removed; 1.1.4: Setup works with LLVM installed but not Visual Studio's C++ tools; 1.1.5: even frame pacing with V-Sync on fixed-refresh screens (40 FPS on 120 Hz handhelds); 1.1.6: cheats and a toughness slider; 1.1.7: no more automatic screenshots (a picture of the screen every 5 s, several GB); 1.1.8: the F1 menu works with a controller (hold Back + Start); 1.2.0: new look for the F1 menu and the launcher; 1.2.1: controller support is back in the launcher (the updated launcher in 1.2.0 removed it by accident); 1.3.0: true mouse aim, ultrawide, 0 to 200% sliders for the game's own effects and the screen filters, splash screen
- [ ] Ultrawide: check the markers on enemies and objects, and the levels after the start of the Asylum (tested so far:
      the Prologue and the start of the Asylum, at 21:9 and 32:9)
- [ ] Test ultrawide, the effect sliders and the splash screen on Linux (Proton)
- [ ] Test the handheld preset on a Ryzen Z1 Extreme under Bazzite (Proton) and tune it
      (texture cache size on shared memory)
- [ ] Confirm game speed at 40 and 120 FPS through a full level

## Running on Linux / Steam Deck / Bazzite

Add `NeverDeadLauncher.exe` to Steam as a non-Steam game and run it with Proton. Direct3D 12
is used by default (through vkd3d-proton). To try Xenia's Vulkan renderer instead, set the
launch options to `ND_GPU=vulkan %command%`. Then press **Handheld preset** in the launcher.

## Useful commands

Command Prompt, from the repository folder:

```bat
rem Build (llvm-mingw on PATH)
set PATH=C:\llvm-mingw-20261020-ucrt-x86_64\bin;%PATH%
cmake --build build

rem Run the game
cd /d build\runtime && NeverDeadRecomp.exe

rem Run with ROV instead of render targets (testing)
cd /d build\runtime && set "ND_RENDER_PATH=rov" && NeverDeadRecomp.exe

rem Run with the Vulkan renderer (testing)
cd /d build\runtime && set "ND_GPU=vulkan" && NeverDeadRecomp.exe

rem Turn the half-float lighting fix off (testing; the scene goes dark)
cd /d build\runtime && set "ND_FIXED16_FLOAT=0" && NeverDeadRecomp.exe
```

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
