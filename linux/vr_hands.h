#pragma once

#include <openxr/openxr.h>

namespace vrhands {

enum class HandFamily {
    Human = 0,
    Diving = 1,
    DeepSea = 2,
    DeepSeaMutilated = 3,
};

// Request a story-specific hand family (reloads skinned mesh + DDS on the GL thread).
void SetHandFamily(HandFamily family);

struct HandFrameInput {
    bool    handValid[2] = {false, false};
    XrPosef handPose[2]{};
    float   trigger[2] = {0.0f, 0.0f};
    float   grip[2]    = {0.0f, 0.0f};
    bool    fingerValid[2] = {false, false};
    float   fingerCurl[2][5] = {};
    // Optional contact-grip override (e.g. while holding a physics object)
    bool    curlOverrideValid[2] = {false, false};
    float   curlOverride[2][5] = {};
    // Scene light level multiplier sampled at each hand (1.0 = neutral)
    float   handLight[2] = {1.0f, 1.0f};
};

struct AimRayVisual {
    bool  active    = false;
    bool  hasTarget = false;
    float origin[3] = {0.0f, 0.0f, 0.0f};
    float dir[3]    = {0.0f, 0.0f, -1.0f};
    float length    = 2.2f;
};

// Transform an OpenXR LOCAL pose into SOMA world position + row-major 3x3 rotation matrix
// (columns: right, up, back=-forward) and world forward vector.
void XrPoseToWorld(const XrPosef& pose,
                   const float camBasePos[3], float playerYaw,
                   const float xrOrigin[3], float worldScale,
                   float outPos[3], float outFwd[3], float outRotRM[9]);

// Compute right/left hand palm grip centre in world space (slightly forward of wrist).
bool GetHandGripWorld(int hand,
                      const XrPosef& pose,
                      const float camBasePos[3], float playerYaw,
                      const float xrOrigin[3], float worldScale,
                      float outPos[3], float outRotRM[9]);

// Compute the rendered world-space index fingertip position (from the active skinned HND5 mesh).
// Returns false if the hand skin is not yet loaded.
bool GetIndexTipWorld(int hand,
                      const XrPosef& pose,
                      const float camBasePos[3], float playerYaw,
                      const float xrOrigin[3], float worldScale,
                      float outPos[3]);

// Draw both tracked VR hands (skinned HND5 with DDS texture + finger curl)
// and optional 3D aim ray/reticle into the currently bound 3D scene FBO.
void Draw(const float* viewRowMajor, const float* projRowMajor,
          const float camBasePos[3], float playerYaw,
          const float xrOrigin[3], float worldScale,
          const HandFrameInput& input,
          const AimRayVisual* aimRay,
          void (*logFn)(const char*, ...));

} // namespace vrhands
