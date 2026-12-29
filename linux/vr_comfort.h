#pragma once

namespace vrcomfort {

struct Settings {
    int   turnMode         = 1;     // 0=smooth, 1=snap 30deg (default), 2=snap 45deg, 3=off
    float turnSpeed        = 38.0f; // smooth turn sensitivity
    int   vignetteMode     = 0;     // 0=off, 1=light, 2=medium, 3=always (matches source/vignette.c.inc)
    int   moveMode         = 0;     // 0=HMD-relative, 1=left-hand, 2=right-hand, 3=body-relative
    float worldScale       = 1.0f;  // 0.5 .. 2.0
    bool  physicalCrouch   = true;  // ducking HMD below standing height toggles crouch
    bool  headFlashlight   = true;  // hand near temple + trigger/grip toggles flashlight
    bool  shoulderHolster  = true;  // over-shoulder reach with 7% haptic ready buzz -> Tab
    bool  hideShake        = true;  // suppress camera bob (1) & shake (2) in VR
    bool  hideDistortion   = false; // suppress chromatic aberration / video distortion / image trail
    bool  smaa             = true;  // SMAA 1x HIGH per-eye anti-aliasing (shared source/smaa_shader_iu.inc)
    bool  desktopMirror    = true;  // combined binocular desktop mirror during stereo gameplay
    bool  textureBudget    = false; // Texture Budget Boost: 1024 -> 1536 MiB (VRCOMFORT/TB)
    int   simRate          = 60;    // 60 (native) or 120 (experimental 120 Hz logic/physics)
    int   audioMode        = 2;     // 0=off, 1=HMD listener, 2=binaural HRTF
    bool  handAim          = true;  // right-hand 3D laser aiming
    float terminalPullback = 0.32f; // m
    float readPullback     = 0.28f; // m
};

// Load defaults from hpl3vr_vr_settings.ini (if present), then apply HPL3VR_* env overrides.
void LoadSettings(Settings& out, void (*logFn)(const char*, ...));

// Evaluate whether hand is inside shoulder holster slot (0=left key items, 1=right Omni-Tool)
// using shared Windows asymmetric ellipsoid (source/shoulder_geometry_fy.inc).
// deposit=true uses the wider stow volume (s26fz_deposit_score); false uses draw volume (s26fy_slot_score).
bool InShoulderSlot(int slot,
                    const float headPos[3], float torsoYawRad,
                    const float handPos[3], float worldScale,
                    bool deposit = false);

// Update continuous torso/shoulder heading (shared source/shoulders_core_r.inc) in LOCAL space.
void UpdateTorsoHeading(double nowSec, unsigned int recenterEpoch, bool valid,
                        const float headPos[3], float headYawRad, float headHorizLen,
                        const bool handValid[2], const float handPos[2][3],
                        bool waistTracked, float waistYawRad);

// Current continuous torso heading in LOCAL space (radians; false if not yet valid).
bool GetTorsoYaw(float* outYawRad);

// Update vignette fade once per rendered frame (matching source/vignette.c.inc).
void TickVignette(int mode, bool moving, bool smoothTurning, double nowSec);

// Draw per-eye radial comfort vignette into currently bound 3D scene FBO.
void DrawVignette(int mode, void (*logFn)(const char*, ...));

} // namespace vrcomfort
