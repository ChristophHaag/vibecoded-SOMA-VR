#pragma once

#include <openxr/openxr.h>

namespace vrhands {

// Draw both tracked VR hands into the currently bound 3D scene FBO (with depth test).
// `viewRowMajor` and `projRowMajor` are HPL3's 4x4 row-major frustum matrices.
// `camBasePos` is the camera's un-offset world position, `playerYaw` is the player's base yaw,
// `xrOrigin` is the latched XR LOCAL origin, and `worldScale` scales XR metres -> SOMA units.
void Draw(const float* viewRowMajor, const float* projRowMajor,
          const float camBasePos[3], float playerYaw,
          const float xrOrigin[3], float worldScale,
          const bool handValid[2], const XrPosef handPose[2],
          void (*logFn)(const char*, ...));

} // namespace vrhands
