#pragma once

#include <cstdint>

namespace vrhud {

using LogFn = void (*)(const char*, ...);

// Resolve HPL3 GUI/subtitle symbols and install depth-bypass + spatial subtitle hooks.
bool InstallHooks(LogFn logFn);

// Update per-frame gameplay VR state used by spatial 3D subtitles & hints.
// hmdCamToWorld is row-major 4x4 camera->world matrix (live 6DOF HMD).
void UpdateFrame(bool gameplayVR, const float hmdCamToWorld[16],
                 float worldScale, uint32_t frameNum, uint32_t recenterEpoch);

// Reset cached cGuiSet/cViewport pointers on map reload / mode reset.
void ResetWorldRefs();

// Configure spatial subtitle/hint distance in metres (VRCOMFORT/S, default 1.65m).
void SetSubtitleDistance(float meters);
float GetSubtitleDistance();

// Ensure "VR_Hints" 3D cGuiSet exists, is attached to the active viewport, and posed
// using the shared 30/20 deg comfort anchor (source/hint_anchor_hs.inc).
void PrepareHintSurface();

// VRHINT token tracking (0..26) for HintHandler.hps.
void MarkHintNear(int id, uint32_t curFrame);
void MarkHintDone(int id);
bool ConsumeHintDone(int id);
bool IsHintNear(int id, uint32_t curFrame, int playerState, bool holdingPhys);

} // namespace vrhud
