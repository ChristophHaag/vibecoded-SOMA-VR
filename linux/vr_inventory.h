#pragma once

#include <cstdint>

namespace vrinv {

using LogFn = void (*)(const char*, ...);

struct HostCallbacks {
    bool (*runGlobalFunc)(const char* obj, const char* cls, const char* fn) = nullptr;
    void (*pulseHaptic)(int hand, float amp, float durSec) = nullptr;
    void (*markHintNear)(int hintId) = nullptr;
    bool (*forceLatchBody)(int hand, const void* rawNewton, const float handPos[3],
                           const float handRotRM[9], const char* itemName) = nullptr;
    void (*releaseBody)(const void* rawNewton) = nullptr;
    const void* (*getHeldBody)(int hand) = nullptr;
    void (*registerGripProfile)(const void* rawNewton, void* owner, const char* profile) = nullptr;
    void (*clearGripProfiles)() = nullptr;
    bool (*inShoulderSlot)(int slot, const float headPos[3], float torsoYaw,
                           const float handPos[3], float worldScale, bool deposit) = nullptr;
    bool (*isGameplayVR)() = nullptr;
    bool (*isPaused)() = nullptr;
    bool (*isCutsceneHidden)() = nullptr;
    int  (*getPlayerState)() = nullptr;
    float (*getWorldScale)() = nullptr;
};

void Init(const HostCallbacks& cb, LogFn logFn);
void ResetMapState(const char* reason);

// Called from vr_interact's GetMainBody vtable hook whenever a prop's main body is read.
void OnMainBodyCaptured(void* entity, void* bodyWrapper, const void* rawNewton);

// Per-frame tick on game thread: executes queued VROMNIRECALL, right-shoulder Omni-Tool
// stow/retrieve, left-shoulder key-item stow/retrieve, and held-item contact checks.
// Returns true if shoulder holster consumed a grip press this frame (so Tab fallback is skipped).
struct HandFrame {
    bool  valid = false;
    float localPos[3]  = {}; // OpenXR LOCAL pos for shoulder slot evaluation
    float worldPos[3]  = {}; // World-space palm pos
    float worldRotRM[9] = {1,0,0, 0,1,0, 0,0,1};
    float grip         = 0.0f;
    float trigger      = 0.0f;
};
bool Tick(const HandFrame hands[2], const float headLocalPos[3], float torsoYaw,
          const float headWorldPos[3], bool recallButtonDown, double nowSec);

// Handle VROMNI*, VRKEYHELD, VRCOMFORT/GRIPMODEL, and VRGUIDE/HELD tokens.
// Returns true if handled (*outResult = AngelScript bool return).
bool HandleToken(const char* obj, const char* cls, const char* fn, bool* outResult);

// True if Omni-Tool or any key item is currently held or stowed (used by HintHandler & shoulder).
bool HasAnyHolsterItem();
bool IsOmniHeld();
bool IsKeyItemHeld(const char* logical);

} // namespace vrinv
