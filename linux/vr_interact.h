#pragma once

#include <cstdint>

namespace vrinteract {

using LogFn = void (*)(const char*, ...);

// Callbacks into hpl3vr_linux.cpp for presentation, haptics, and script return vectors.
struct HostCallbacks {
    void (*setFlatMode)(bool flat, const char* reason) = nullptr;
    void (*pulseHaptic)(int hand, float amp, float durSec) = nullptr;
    void (*releasePhysicsHold)() = nullptr;
    void (*setScriptReturnVec3)(void* script, const float v[3]) = nullptr;
    void (*onMapTransition)(bool entering) = nullptr;
    bool (*runGlobalFunc)(const char* obj, const char* cls, const char* fn) = nullptr;
    void (*markHintNear)(int hintId) = nullptr;
    bool (*forceLatchBody)(int hand, const void* rawNewton, const float handPos[3],
                           const float handRotRM[9], const char* itemName) = nullptr;
    void (*releaseBody)(const void* rawNewton) = nullptr;
    const void* (*getHeldBody)(int hand) = nullptr;
    bool (*isGameplayVR)() = nullptr;
    bool (*isPaused)() = nullptr;
    bool (*isCutsceneHidden)() = nullptr;
    int  (*getPlayerState)() = nullptr;
    float (*getWorldScale)() = nullptr;
};

// Install vtable GetMainBody() capture hooks and cLuxMap::OnEnter/OnLeave hooks.
bool InstallHooks(const HostCallbacks& cb, LogFn logFn);

// Per-frame physics/interaction tick with world-space hand palm/index poses.
struct HandSample {
    bool  valid = false;
    float palmPos[3] = {};
    float palmFwd[3] = {};
    float palmRotRM[9] = {1,0,0, 0,1,0, 0,0,1};
    float tipPos[3]  = {}; // index fingertip estimate in world coords
    float tipDir[3]  = {};
    float trigger    = 0.0f;
    float grip       = 0.0f;
    float indexCurl  = 0.0f;
    float fistSum    = 0.0f; // sum of 4 non-thumb curls (0..4)
    bool  holding    = false;
};

void Tick(const HandSample hands[2], const float headWorldPos[3], float dt);

// Reset all map-scoped entity/body registrations on map leave or teardown.
void ResetMapState(const char* reason);

// True while a map transition is in progress.
bool IsMapTransitioning();

// Handle VR* tokens belonging to vr_interact; returns true if obj was handled
// (with *outResult set to the script boolean return value).
bool HandleToken(void* script, const char* obj, const char* cls, const char* fn, bool* outResult);

// Expose captured body helper for other modules if needed.
struct CapturedBody {
    void* owner   = nullptr;
    void* wrapper = nullptr;
    const void* rawNewton = nullptr;
};
bool ConsumeCapturedBody(CapturedBody* out);
void ArmBodyCapture(bool enable);

// Access registered Aux Area forwarding parent for proximity interaction.
void* FindAuxParentForBody(void* areaBodyWrapper);

// Terminal direct-touch cursor & click state (driven by VRTERM + terminal_sweep_hr/terminal_touch_hs).
void OnImGuiSendVirtPos(void* imgui);
bool GetTerminalTouchState(float outVirtPos[2], bool* outClickDown);
bool IsTerminalSurfaceActive();
bool IsWorldControlsAllowedInTerminal();

// Phone guide frame helper (VRGUIDE/PHONE) for helper_vr_phone_q.hps
bool HandleGuidePhoneToken(void* script, const char* fn);

} // namespace vrinteract
