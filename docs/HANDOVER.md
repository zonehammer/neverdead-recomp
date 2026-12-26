# Hand-over notes

NeverDead, title ID 4B4E081F. Template: Splatterhouse. 160 jump tables (find_jump_tables.py) and 188 function bounds
(fix_switch_bounds.py) in `config/`.

| Functions hooked | File | Why |
|---|---|---|
| sub_826C86E0 | nd_fps.cpp | frame rate: the game's limiter follows the `fps` option (float at 0x82B31FBC) and sleeps |
| sub_821E6938, sub_821E6840, sub_826E6D70 | fov.cpp | field of view and wider cameras |
| sub_8262DDF8 (with sub_82630798, sub_82631608, sub_82633C30) | nd_mouselook.cpp | 1:1 mouse aim |
| sub_82518D48, sub_8251B140 | nd_cheats.cpp | cheats and toughness (the notes are at the top of the file) |

Causes worth knowing
- Lighting without ROV: NeverDead lights its scene in a -32..32 fixed-point HDR render target with destination-alpha
  blending. Xenia's render target path stored it as SNorm divided by 32, which made the scene far too dark. It's now
  stored as 16-bit floats (Direct3D 12 and Vulkan), so the faster render target path is the default again. ROV stays
  available as **Render path** in the launcher and the F1 menu (`rov_path = 1`). About 3.4 ms of GPU time per frame
  instead of about 6.5 ms on ROV at 2x scale.
- Thin dark vertical lines at 2x / 3x resolution scale: fixed in the Xenia patch.
- Exploded or see-through models after a pause: `OnPhysicalWrite` (xenia_bridge.cpp) unwatched neighbouring pages after
  releasing its lock, racing new watches.
- Field of view growing with every pause: the pause screen (caller 0x82386F38) sets the widened value again.
- Things popping in above 77 degrees: the vertical field of view given to sub_821E6938 has to be widened, so that
  culling follows.
- High CPU use: the frame limiter and idle threads spun instead of sleeping; controller reads are cached for 1 ms.
- Films always play at 30 FPS.
- A CMake reconfigure puts the Xenia patch back: regenerate `patches/xenia-nd.patch` (CRLF) after any edit there.
- After a new hook, add its stand-in to `ci/stub_ppc`.

Mouse aim (`mouse_native`)
- The view's pitch is at +12 and its yaw at +16; the mouse adds to both, 0.066 degrees per count at sensitivity 50,
  scaled by the zoom. The world's time step (0x828DF87C) is 0 while paused.
- While the sword is swung, and in pause, the mouse is the right stick. Aim assist is left to the controller.

Ultrawide (`ultrawide` in neverdead.ini: 0 = 16:9, 1 = as the screen or window, 2 = 21:9, 3 = 32:9)
- The game still draws its 16:9 picture. It is shown wider with more pixels across (`draw_resolution_scale_x`), and
  every camera is widened by the same factor. The HUD and text are two shaders; `NdPrepareDraw` in Xenia's
  command_processor.cc narrows them into the middle and leaves layers that cover the whole picture alone.
- Shown 16:9: anything without a 3D scene (`nd_scene_shown`: menus, loading, films) and the pause menu.
- The story scenes seen so far are films.
- Known: the edges of the pause menu look cut off for a moment as it fades out.

Game effects (`effect_*`, effects.h)
- Each is a pixel shader constant, scaled for its own draws: the table `kNdEffectConstants` in command_processor.cc.
  At 100% the draws are left alone. Colour tint stops at a full tint; depth of field can't blur more than fully.
- Motion blur (FSFX_SM30_MotionBlur) is drawn for a few frames only, and 40 times its constant showed no difference.
- Seen in the shader cache, without a slider: FishEye, FSFX_SM30_Bloom, FSFX_Gamma, GlowOutlines.
- Best place to see them: the Prologue of a new game. The red tint needs the damage cheats off.

Useful commands (Command Prompt, from the repository folder):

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

Test switches: `ND_AUTOPRESS` (steps are listed in input.cpp), `ND_SCRIPT_ONLY=1` (ignores real controllers, mouse and
keyboard), `ND_LOOK_LOG=1`, `ND_DUMP_FRAMES`, `ND_EFFECT_TEST`, `ND_NO_NATIVE_LOOK=1`, `ND_NO_SPLASH=1`, `ND_LIMITER_AB=1`.

Not checked: later levels at ultrawide, markers on enemies and objects at ultrawide, the 1.3.0 features on Linux and
handhelds, game speed at 40 and 120 FPS through a full level. Not tuned: the texture cache size on shared memory
(Ryzen Z1 Extreme, Bazzite).
