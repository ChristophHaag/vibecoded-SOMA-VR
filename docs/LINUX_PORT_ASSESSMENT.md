# Linux Port Assessment for SOMA VR

This document summarizes what would be required to port the SOMA VR mod itself (excluding the Windows installer) to the native Linux version of SOMA (`Soma.bin.x86_64`), based on inspection of this repository and the Linux Steam installation of SOMA.

## Bottom Line

**Hard, mostly tedious ABI/reverse-engineering refactoring — not impossible, not a weekend project.**

If this were a normal OpenGL + OpenXR C++ mod, porting it to Linux would be straightforward. What makes this repository hard is its Windows build architecture (binary-patching a frozen PE DLL) and heavy reliance on raw MSVC C++ memory layouts — partially offset by a major advantage in the Linux game binary (`Soma.bin.x86_64` is unstripped).

---

## What Works (Almost) Out of the Box

* **The `runtime/` content overlay (~177 game files):**
  * 73 modified/added AngelScript `.hps` scripts, 29 map files (`.hps` / `.hpm_*`), 72 entity/hand-mesh assets (`.ent`, `.dae`, `.msh`, `.dds`, `.mat`), 2 `.hpsl` shaders (`core/shaders/hpsl/deferred_base_vtx.hpsl` and `game_edge_glow.hpsl`), hand `.skin`/`.bin`/`.tex` files, and `graphics/soma_vr/welcome_body.png` all map 1:1 onto the Linux SOMA directory structure.
  * Linux SOMA uses the same OpenGL 3.2 renderer, HPSL shader pipeline, AngelScript VM, and FMOD Ex 4.44 (`lib64/libfmodex64-4.44.62.so`).
* **Injection:** `hpl3vr_inject.exe` is unnecessary on Linux; `LD_PRELOAD=./libhpl3vr.so ./Soma.bin.x86_64` (or `Soma_NoSteam.bin.x86_64`) loads the mod directly.
* **Unstripped Linux game binary (huge advantage):**
  * `Soma.bin.x86_64` is **not stripped** and exports **26,652 C++ text symbols** (`hpl::cCamera::*`, `hpl::cRendererDeferred::*`, `hpl::cLowLevelSoundFmod::*`, `cLuxPlayer::*`, `Newton*`, etc.), plus DWARF `.debug_info` for statically-linked Newton physics.
  * *(Caveat: DWARF debug info in `Soma.bin.x86_64` covers only Newton, not HPL3/Lux classes — though unstripped getters/setters still make finding Linux struct offsets much faster than blind Windows reverse engineering.)*

---

## Required Engineering Work

### 1. Unwinding the "Frozen Binary-Patched PE DLL" Architecture (Hard / Messy)

* The current Windows build does **not** compile a standalone C/C++ project. It compiles `source/s26n.c` plus ~67 `.inc` files (~31,000 lines of freestanding C) and binary-patches the result as a new section into a frozen 516 KB Windows PE DLL (`third_party/hpl3vr_S5-P2_base.dll`) using `scripts/apply_payload.py` (deleted in commit `9fba535`, still available at `9fba535~1`).
* `source/s26n.c` reaches into `hpl3vr_S5-P2_base.dll` at **87 hardcoded DLL-internal RVAs** (`p2_base() + 0x...`), calls ~38 base functions (`ext_OrigInit`, `ext_OrigBegin`, `ext_OrigDrawHandMesh`, etc.), and patches ~25 call sites and 130+ log calls inside it.
* **Lifeline in git history:** Commit `50eac4b~1` still contains `legacy/session5/hpl3vr.cpp` (6,087 lines) and `legacy/session4/xr_session.cpp` (423 lines), which are close to the base DLL's original source. The base DLL itself also retains MinGW symbols/DWARF for inspecting any remaining deltas (`.s5i1`/`.s5p1`/`.s5p2`).
* **Work required:** Reconstruct and unify the base DLL logic and `source/s26n.c` into one standard native Linux `.so`, converting all 87 `p2_base()` offsets, ~25 binary-patched call sites, and the `s26gj_swap_entry` naked-asm patch into normal C/C++ symbols and calls.

### 2. MSVC x64 → GCC 4.8 (Pre-C++11 ABI) Struct Offsets, `std::string`, and Calling Conventions (Biggest Grind & Bug Source)

Windows `Soma.exe` was compiled with MSVC x64; Linux `Soma.bin.x86_64` was compiled with **GCC 4.8.x (pre-C++11 `libstdc++` ABI)**.

* **~153 engine function/global targets** (catalogued in `reference/store-profile.json` at `48533d5~1`) must be mapped to Linux ELF symbols. Individually straightforward thanks to unstripped symbols, just high volume.
* **`std::string` (`tString`) ABI mismatch (~491 references):**
  * MSVC `std::string` is a 32-byte SSO struct (`storage[16]`, `size` at `+0x10`, `capacity` at `+0x18`).
  * GCC 4.8 `std::string` is an 8-byte copy-on-write pointer (`_M_p`, with length/capacity/refcount metadata stored immediately before `_M_p`).
  * Every `H5730TString` / `h5748t_sso_eq` / string read and construction — including the `cScript_RunGlobalFunc` AngelScript↔native bridge — must be rewritten for GCC 4.8 COW strings (and `std::vector`/`std::list`/`std::map` accesses checked as well).
* **~388 raw pointer+offset dereferences and 63 vtable calls:**
  * Because every `std::string` member shrinks by 24 bytes and Itanium C++ ABI vtables/multiple inheritance differ from MSVC, virtually every hardcoded field offset into `cCamera`, `cFrustum`, `cGuiSet`, `cInput`, `cLowLevelSoundFmod`, `cPhysicsBodyNewton`, `cPhysicsJoint`, `cWorld`, `cMeshEntity`, `iEntity3D`, `cLuxClosestEntityCallback`, etc. shifts on Linux.
  * Each offset can be read relatively quickly by disassembling the corresponding unstripped Linux getter/setter methods in `objdump`/Ghidra, but auditing hundreds of accesses without missing one is the primary source of silent corruption and subtle gameplay/physics bugs.
* **Calling conventions (~595 `__attribute__((ms_abi))` annotations):**
  * Remove `ms_abi` and audit every hooked/called C++ member signature for Win64 vs SysV AMD64 ABI differences — especially small struct returns by value (`cVector3f` returned in `xmm0`/`xmm1` on SysV vs hidden `rdx` out-pointer on MSVC) and Itanium dual destructors (`D0`/`D1`/`D2`).

### 3. OpenXR + OpenGL + X11/GLX Plumbing (Moderate)

* Linux SOMA's bundled `lib64/libSDL2-2.0.so.0` is **X11/GLX only** (built without EGL support), and `Soma.bin.x86_64` links `libGLX.so.0`/`libX11.so.6` and calls `glxewContextInit`.
* Port `xr_session.cpp` from `XrGraphicsBindingOpenGLWin32KHR` (`wglGetCurrentDC`/`wglGetCurrentContext`) to `XrGraphicsBindingOpenGLXlibKHR` (`glXGetCurrentDisplay`, `glXGetCurrentDrawable`, `glXGetCurrentContext`, FBConfig/VisualID).
* Switch OpenXR loader loading to `dlopen("libopenxr_loader.so")`, `wglGetProcAddress` → `glXGetProcAddressARB`, `wglSwapIntervalEXT` → `glXSwapIntervalEXT`/`MESA`, and hook `SDL_GL_SwapWindow` / `glXSwapBuffers` instead of `wglSwapBuffers`.
* Port `source/desktop_window_ea.inc` (currently Win32 `HWND`/`GetClientRect`/`GetWindowLongPtrA`) to SDL2/X11.
* OpenXR 1.x action/controller/hand-tracking/eye-tracking C structs in `source/` use fixed-width types (`i32`/`u32`/`u64`/`i64`), so their layouts carry over cleanly, though real-headset debugging against SteamVR, Monado, and/or WiVRn (including GLX-over-XWayland swapchain/vsync behavior) should be expected.

### 4. Hooking Library & Win32 Shims (Moderate, Mechanical)

* **Inline hooking (~58 `MH_CreateHook` sites in `source/` + ~15 in base):** Replace MinHook with a Linux x86_64 hooking library (`funchook`, `SafetyHook`, or `Dobby`), plus `LD_PRELOAD` interposition where convenient for GL/SDL calls.
* **Memory readability/executability checks (469 calls to `h20_mem_readable` / `h20_mem_executable`):** Replace `VirtualQuery` with a cached `/proc/self/maps` range table (caching matters because these guards run on hot paths).
* **OS shims & filesystem paths:**
  * `LoadLibrary`/`GetProcAddress` → `dlopen`/`dlsym`
  * `CreateThread`/`SRWLOCK`/`Interlocked*` → `pthreads`/`__atomic_*`
  * `QueryPerformanceCounter`/`GetTickCount64` → `clock_gettime(CLOCK_MONOTONIC)`
  * `GetModuleFileNameA` → `dladdr`/`/proc/self/exe`, `VirtualProtect` → `mprotect`
  * Replace hardcoded Windows backslash paths (e.g. `script\\player\\PlayerState_Interact.hps`) with `/` and verify exact filename casing for case-sensitive Linux filesystems.

### 5. Subsystems Safe to Skip or Defer Initially

* **Skip:** `source/cpu_*.inc` (~1,019 lines of Windows/Newton.dll CPU micro-optimization experiments).
* **Defer:**
  * `source/simulation_rate_gd.inc` (204 lines — 120Hz physics; get 60Hz working first).
  * `source/foveation_ef.inc` (284 lines — NVIDIA-only `GL_NV_shading_rate_image`).
  * `source/logging_ji.c` (105 lines — easily replaced with a small POSIX/pthreads file logger).
* **Straightforward to add once core VR works:**
  * `source/smaa_iu.inc` + `source/smaa_shader_iu.inc` (1,504 lines — pure OpenGL).
  * `source/audio_s.c` + `source/audio_bridge_s.inc` (~250 lines — Linux SOMA ships `libfmodex64-4.44.62.so` and Steam Audio ships official Linux `libphonon.so`; only `dlopen`/pthreads and 3 `cLowLevelSoundFmod` offsets need updating).

---

## Realistic Effort Estimate

Assuming a single developer comfortable with C/C++, Linux ELF/SysV ABI, Ghidra/`objdump`, OpenGL, and OpenXR, with a working Linux VR test setup:

* **Milestone 1 — Boots in headset with stereo rendering, head tracking, menus, and basic controller input:** **~40–70 focused engineering hours**
  * ~15–25h reconstructing and unifying `legacy/session5` + `s26n.c` into a compiling Linux `.so` with a Linux hook library and Win32/GLX/OpenXR shims.
  * ~15–25h mapping core rendering/camera/GUI/input symbols, Linux GCC 4.8 struct offsets, and the COW `std::string` script bridge.
  * ~10–20h debugging GLX/OpenXR swapchains, FBO capture, asymmetric stereo projection, and menu/flat-panel presentation on an actual Linux OpenXR runtime.
* **Milestone 2 — Full physical-hand interactions, grabbing, doors/terminals/Omni-Tool, and campaign stability:** **+60–120+ hours** (**~100–200 hours total**)
  * Auditing all remaining ~388 struct-offset sites across physics, joints, hands, holsters, readables, terminals, and story callbacks, then shaking out subtle SysV ABI mismatches or shifted field offsets that only trigger on specific props or map transitions.

*(Note: If the goal is simply playing SOMA VR on Linux rather than maintaining a native Linux port, getting the Windows `Soma.exe` + `hpl3vr.dll` running under Proton/Wine + OpenXR is likely an order of magnitude less work than porting ~37k lines of MSVC-offset-coupled C/C++.)*
