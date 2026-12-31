# SOMA VR — Native Linux Port (WIP / Milestone 1)

Native `LD_PRELOAD` OpenXR VR mod (`libhpl3vr.so`) for the Linux build of SOMA (`Soma.bin.x86_64` / `Soma_NoSteam.bin.x86_64`).

## Prerequisites

- Native Linux installation of SOMA (`Soma.bin.x86_64` or `Soma_NoSteam.bin.x86_64`)
- Working OpenXR runtime with `XR_KHR_opengl_enable` (tested with SteamVR on Linux via GLX)
- Build dependencies:
  - `g++` (C++17) & `make`
  - OpenXR headers + loader (`openxr`, `libopenxr_loader.so.1`)
  - OpenGL / GLX / X11 development headers (`libGL`, `libGLX`, `libX11`)
  - SDL2 development headers (`/usr/include/SDL2/SDL.h` — not linked directly; SOMA's bundled `libSDL2-2.0.so.0` is used at runtime)
  - Capstone disassembler library (`capstone`, `-lcapstone`) for x86_64 inline hooking

On Arch Linux:
```bash
sudo pacman -S openxr capstone sdl2 libglvnd libx11
```

## Build

```bash
make -C linux
make -C linux fetch-phonon   # optional: fetches official Valve Steam Audio 4.8.1 libphonon.so
```

This produces `linux/libhpl3vr.so` (and `linux/libphonon.so` for binaural HRTF audio).

## Run

Use the helper launch script (supply `SOMA_DIR` if SOMA is not in the default `$HOME/.local/share/Steam` or `$HOME/.steam/steam` library):

```bash
SOMA_DIR=/path/to/SOMA ./linux/run_soma_vr.sh
```

Or run manually from your SOMA install directory:

```bash
cd /path/to/SOMA
HPL3VR_ASSETS_DIR=/path/to/SOMA-VR/runtime \
LD_PRELOAD=/path/to/SOMA-VR/linux/libhpl3vr.so \
  ./Soma_NoSteam.bin.x86_64
```

### Environment Variables

| Variable | Default | Description |
|---|---|---|
| `SOMA_DIR` | *(auto-detects default Steam dir, else required)* | SOMA installation directory (`run_soma_vr.sh`) |
| `SOMA_BIN` | `./Soma_NoSteam.bin.x86_64` | Binary to launch (`./Soma.bin.x86_64` for Steam build) |
| `XR_RUNTIME_JSON` | *(system/user active OpenXR runtime)* | Optional override path to an OpenXR runtime manifest |
| `HPL3VR_ASSETS_DIR` | `<repo>/runtime` | Directory containing `hand_*.skin`, `hands_human_skin.dds`, `defaults/hpl3vr_hand_calibration.ini` |
| `HPL3VR_LOG` | `/tmp/hpl3vr_linux.log` | Mod diagnostic log path |
| `HPL3VR_TURN_MODE` | `1` | `0` = smooth turn, `1` = snap 30° (default), `2` = snap 45°, `3` = off (matches Windows `TurnMode`) |
| `HPL3VR_TURN_SPEED` | `38.0` | Right-thumbstick smooth turn sensitivity (when `HPL3VR_TURN_MODE=0`) |
| `HPL3VR_VIGNETTE` | `0` | Comfort vignette during movement/smooth-turn: `0` = off, `1` = light, `2` = medium, `3` = always |
| `HPL3VR_MOVE_MODE` | `0` | `0` = HMD-relative locomotion, `1` = left-hand controller-relative locomotion |
| `HPL3VR_WORLD_SCALE` | `1.0` | VR world scale (`0.5`..`2.0`) |
| `HPL3VR_PHYSICAL_CROUCH` | `1` | Ducking headset >34 cm below standing height toggles crouch (`0` to disable) |
| `HPL3VR_HEAD_FLASHLIGHT` | `1` | Hand near side of headset + trigger/grip toggles flashlight with haptic tap (`0` to disable) |
| `HPL3VR_SHOULDER_HOLSTER` | `1` | Over-shoulder reach with 7% haptic buzz + grip toggles quick inventory (`0` to disable) |
| `HPL3VR_HIDE_SHAKE` | `1` | Suppress translational head-bob and screen shake in VR (`0` to restore) |
| `HPL3VR_HIDE_DISTORTION` | `0` | Suppress chromatic aberration, video distortion, and image trail post-effects (`1` to hide) |
| `HPL3VR_SMAA` | `1` | Per-eye SMAA 1x HIGH anti-aliasing (`0` to disable; shares `source/smaa_shader_iu.inc`) |
| `HPL3VR_DESKTOP_MIRROR` | `1` | Mirror left eye to the desktop window during stereo gameplay (`0` to disable) |
| `HPL3VR_SIM_RATE` | `60` | Set to `120` (or write `120` in `hpl3vr_simulation_rate.txt`) for experimental 120 Hz simulation rate |
| `HPL3VR_MENU_OVERLAY` | `1` | Non-destructively mounts `runtime/`'s in-game **VR SETTINGS** menu via `cFileSearcher::AddFile` (`0` to disable) |
| `HPL3VR_HAND_AIM` | `1` | Set to `0` to fall back to gaze aiming instead of right-hand laser aiming |
| `HPL3VR_TERMINAL_PULLBACK` | `0.32` | VR camera pullback (metres) when focused on 3D terminals & keypads |
| `HPL3VR_READ_PULLBACK` | `0.28` | VR camera pullback (metres) when inspecting readable objects |
| `HPL3VR_AUDIO_MODE` | `2` | `0` = vanilla audio, `1` = HMD-tracked FMOD listener, `2` = HMD listener + Steam Audio binaural HRTF |
| `HPL3VR_PHONON_LIB` | *(auto)* | Explicit path to `libphonon.so` (defaults to `linux/libphonon.so` or `$HPL3VR_ASSETS_DIR/vr_audio_s/libphonon.so`) |
| `HPL3VR_SBS` | `0` | Set to `1` for desktop side-by-side stereo fallback when OpenXR is unavailable |
| `HPL3VR_NO_XR` | `0` | Set to `1` to disable OpenXR initialization (for local hook testing) |

## Controls (OpenXR Controllers)

Suggested bindings cover `/interaction_profiles/oculus/touch_controller` (also mapped by SteamVR for Valve Steam Frame controllers), `/interaction_profiles/valve/index_controller`, and `/interaction_profiles/khr/simple_controller`.

- **Menus (floating head-tracked 16:9 quad)**:
  - Left or Right Thumbstick: move cursor
  - Right Trigger or A: left-click
  - Left Trigger: right-click
  - B or Menu: Escape
  - L3 + R3 (click both thumbsticks): recenter menu quad & standing origin
- **In-game**:
  - Left Thumbstick: move (WASD, HMD gaze-oriented)
  - Right Thumbstick X: snap turn 30° by default (`HPL3VR_TURN_MODE=0/1/2/3`)
  - Right Trigger: interact / grab (LMB); physical 3D hand drag for drawers/doors/levers/wheels; 3D laser click on terminals & keypads
  - Left Trigger: throw / cancel / exit terminal or readable (RMB)
  - Left Grip or L3: sprint (Left Shift)
  - Right Grip: E
  - A: jump (Space) / click in terminals
  - B or R3: crouch (Left Control) / exit terminal or readable (`B`)
  - X: flashlight (F)
  - Y: inventory / journal (Tab)
  - Menu: pause (Escape)
  - L3 + R3: recenter VR origin

## Current Status & Known Limitations

**Working (Feature Parity Core):**
- OpenXR GLX session (`XrGraphicsBindingOpenGLXlibKHR`), swapchains, haptics (`xrApplyHapticFeedback`), and frame loop (tested on both SteamVR and Monado)
- True stereo double-rendering via `hpl::cScene::RenderViewport` with direct asymmetric FOV crop into full-density eye swapchains, 6DOF head tracking in both Euler and `eCameraRotateMode_Matrix` scripted sequences (WAU healing stations, camera animations), and comfort head-bob/shake suppression
- Head-tracked floating 16:9 `XrCompositionLayerQuad` for intro screens, main menu, and pause menu
- Skinned `HND5` 3D VR hands with automatic story suit swaps (`human`, `diving`, `deepsea`, `deepsea_mutilated`), mipmapped `.dds` textures, calibrated pose/finger axes (`defaults/hpl3vr_hand_calibration.ini`), `XR_EXT_hand_tracking` skeletal finger curl + analog fallback, scene-aware hand lighting (`GetLightLevelAtPos`), and auto-hide during scripted `PlayerHands_*` animations (rescaled from `0.25x` to `1:1`)
- Direct physical hand proximity touch (`<= 0.16m`) + right-hand 3D laser aiming on world interactions, terminals, and keypads (`GetClosestEntity`, `GetLocalGuiPosition`, `SendMouseVirtualPosition` relative-delta synthesis for comm-center radar, `cImGui::End` 2D cursor filter) with smooth VR closeup pullback & `1:1` readable scale
- Physical 6DOF Newton grabbing for free objects with two-handed carry/stabilization, shared `source/authored_grips_el.inc` item grips/curls, and physical 3D hand drag for constrained joints (drawers, doors, levers, wheels)
- Comfort & gestures: snap turning (30° default, `HPL3VR_TURN_MODE`), per-eye radial vignette (`source/vignette.c.inc`), physical crouch, head-touch flashlight, shoulder holster reach (`source/shoulder_geometry_fy.inc` + 7% buzz), HMD/left-hand locomotion modes, world scale, and `hpl3vr_vr_settings.ini`
- 3D spatial audio via shared `source/audio_s.c` + `hpl::cLowLevelSoundFmod` hooks (HMD-tracked FMOD Ex listener + official upstream Valve Steam Audio 4.8.1 `libphonon.so` binaural HRTF)
- SMAA 1x HIGH per-eye anti-aliasing (`linux/vr_smaa.{h,cpp}`, sharing `source/smaa_shader_iu.inc` + `third_party/smaa/Textures/{AreaTex.h,SearchTex.h}` untouched, OpenGL 3.3 Core Profile) and desktop left-eye mirror (`HPL3VR_DESKTOP_MIRROR`)
- Experimental 120 Hz simulation rate (`HPL3VR_SIM_RATE=120` or `hpl3vr_simulation_rate.txt`) with Newton damping compensation (`d / (1 + sqrt(1 - d))`)
- Non-destructive in-memory `runtime/` overlay (`cFileSearcher::AddFile`, zero disk modifications to SOMA) mounting Windows's native-styled in-game **VR SETTINGS** menu (`MenuHandler.hps`, `helper_native_gamepad.hps`, `helper_imgui.hps`, `welcome_body.png`) bridged via GCC 4.8 COW `std::string` `cGlobalScriptFuncs::RunGlobalFunc`

**Not ported / intentionally skipped:**
- NVIDIA-only `GL_NV_shading_rate_image` dynamic foveated rendering (DFR)
- Per-map Windows story script rewrites (`runtime/maps/*.hps` & prop/socket scripts that rely on the 63 Windows-only `s26n.c` state machines); vanilla SOMA interactions + our native Linux hand-touch/laser/6DOF-grab hooks handle the full campaign without patching SOMA's maps
