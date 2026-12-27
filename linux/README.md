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

Use the helper launch script:

```bash
./linux/run_soma_vr.sh
```

Or run manually from your SOMA install directory:

```bash
cd /path/to/SOMA
XR_RUNTIME_JSON=/path/to/openxr_runtime.json \
HPL3VR_ASSETS_DIR=/path/to/SOMA-VR/runtime \
LD_PRELOAD=/path/to/SOMA-VR/linux/libhpl3vr.so \
  ./Soma_NoSteam.bin.x86_64
```

### Environment Variables

| Variable | Default | Description |
|---|---|---|
| `SOMA_DIR` | `/mnt/ssd4tb/haagch/SteamLibrary/steamapps/common/SOMA` | SOMA installation directory (`run_soma_vr.sh`) |
| `SOMA_BIN` | `./Soma_NoSteam.bin.x86_64` | Binary to launch (`./Soma.bin.x86_64` for Steam build) |
| `XR_RUNTIME_JSON` | `/home/chris/.local/share/Steam/steamapps/common/SteamVR/steamxr_linux64.json` | Active OpenXR runtime manifest |
| `HPL3VR_ASSETS_DIR` | `<repo>/runtime` | Directory containing `hand_*.skin`, `hands_human_skin.dds`, `defaults/hpl3vr_hand_calibration.ini` |
| `HPL3VR_LOG` | `/tmp/hpl3vr_linux.log` | Mod diagnostic log path |
| `HPL3VR_TURN_MODE` | `1` | `0` = smooth turn, `1` = snap 30° (default), `2` = snap 45°, `3` = off (matches Windows `TurnMode`) |
| `HPL3VR_TURN_SPEED` | `38.0` | Right-thumbstick smooth turn sensitivity (when `HPL3VR_TURN_MODE=0`) |
| `HPL3VR_VIGNETTE` | `0` | Comfort vignette during movement/smooth-turn: `0` = off, `1` = light, `2` = medium, `3` = always |
| `HPL3VR_MOVE_MODE` | `0` | `0` = HMD-relative locomotion, `1` = left-hand controller-relative locomotion |
| `HPL3VR_WORLD_SCALE` | `1.0` | VR world scale (`0.5`..`2.0`) |
| `HPL3VR_PHYSICAL_CROUCH` | `1` | Ducking headset >34 cm below standing height toggles crouch (`0` to disable) |
| `HPL3VR_HEAD_FLASHLIGHT` | `1` | Hand near side of headset + trigger/grip toggles flashlight with haptic tap (`0` to disable) |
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

**Working (Milestone 2):**
- OpenXR GLX session (`XrGraphicsBindingOpenGLXlibKHR`), swapchains, and frame loop
- True stereo double-rendering via `hpl::cScene::RenderViewport` (full 3D scene, post-processing, 3D GUI, and 2D HUD) with direct asymmetric FOV crop into full-density eye swapchains
- 6DOF head tracking (orientation + translation) with horizon lock
- Head-tracked floating 16:9 `XrCompositionLayerQuad` for intro screens, main menu, and pause menu
- Renders even when the desktop window is unfocused (`GetWindowHasInputFocus`, `SDL_GetMouseFocus`, `SDL_GetKeyboardFocus`)
- Skinned `HND5` 3D VR hands (`hand_left.skin`, `hand_right.skin`) with mipmapped `hands_human_skin.dds`, calibrated pose & finger axes (`defaults/hpl3vr_hand_calibration.ini`), `XR_EXT_hand_tracking` skeletal finger curl + analog trigger/grip fallback
- Right-hand-anchored interaction raycast (`cGlobalScriptFuncs::GetClosestEntity` hook) with a depth-tested 3D aim laser and target reticle
- Direct 3D hand-laser point-and-click on world terminals & keypads (`cGuiSetEntity::GetLocalGuiPosition` + `cImGui::End` 2D cursor filter) with smooth VR closeup pullback on terminals and readables
- Physical 6DOF Newton hand grabbing for free objects (`ePlayerState_Grab` + unjointed bodies via `NewtonBodyGetFirstJoint`, `NewtonBodyAddForce`, `NewtonBodyAddTorque`, `NewtonBodySetVelocity`, `NewtonBodySetOmega`) and physical 3D hand drag for constrained joints (drawers, doors, levers, wheels)
- 3D spatial audio via shared `source/audio_s.c` + `hpl::cLowLevelSoundFmod` hooks (HMD-tracked FMOD Ex listener + official upstream Valve Steam Audio 4.8.1 `libphonon.so` binaural HRTF)

**Not yet ported (next milestones):**
- Suit-specific hand mesh swaps (diving / deepsea / mutilated) and authored per-item grip snaps (`authored_grips_el.inc`)
- Physical two-hand touch/poke interactions (direct button pushing, doors/levers via hand contact)
- The `runtime/` AngelScript content overlay and GCC 4.8 COW `std::string` script bridge from `source/s26n.c`
- Headset-native internal render resolution override / SMAA
