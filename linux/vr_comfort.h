#pragma once

namespace vrcomfort {

struct Settings {
    int   turnMode         = 1;     // 0=smooth, 1=snap 30deg (default), 2=snap 45deg, 3=off
    float turnSpeed        = 38.0f; // smooth turn sensitivity
    int   vignetteMode     = 0;     // 0=off, 1=light, 2=medium, 3=always (matches source/vignette.c.inc)
    int   moveMode         = 0;     // 0=HMD-relative, 1=left-hand controller-relative
    float worldScale       = 1.0f;  // 0.5 .. 2.0
    bool  physicalCrouch   = true;  // ducking HMD below standing height toggles crouch
    bool  headFlashlight   = true;  // hand near temple + trigger/grip toggles flashlight
    int   audioMode        = 2;     // 0=off, 1=HMD listener, 2=binaural HRTF
    bool  handAim          = true;  // right-hand 3D laser aiming
    float terminalPullback = 0.32f; // m
    float readPullback     = 0.28f; // m
};

// Load defaults from hpl3vr_vr_settings.ini (if present), then apply HPL3VR_* env overrides.
void LoadSettings(Settings& out, void (*logFn)(const char*, ...));

// Update vignette fade once per rendered frame (matching source/vignette.c.inc).
void TickVignette(int mode, bool moving, bool smoothTurning, double nowSec);

// Draw per-eye radial comfort vignette into currently bound 3D scene FBO.
void DrawVignette(int mode, void (*logFn)(const char*, ...));

} // namespace vrcomfort
