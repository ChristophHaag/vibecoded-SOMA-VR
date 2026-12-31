#include "vr_interact.h"
#include "vr_inventory.h"
#include "inline_hook.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>

// Directly share Windows terminal fingertip sweep and touch edge retention
// (source/terminal_sweep_hr.inc and source/terminal_touch_hs.inc) untouched.
namespace term_core {
using i32 = int32_t;
using u32 = uint32_t;
constexpr float H576BO_FRONT_RELEASE_SKIN_M = 0.018f;
constexpr float H576BP_SURFACE_CAPTURE_M    = 0.014f;
static bool  h9_good(float x, float lim) { return std::isfinite(x) && x > -lim && x < lim; }
static float h10_dot(const float a[3], const float b[3]) { return a[0]*b[0] + a[1]*b[1] + a[2]*b[2]; }
struct H576BOTerminalSurface {
    float p0[3], uSpan[3], vSpan[3], normal[3];
    float virtualSize[2], virtualOffset[2];
    bool  hasMeshUV;
    float uv0[2], uvU[2], uvV[2];
};
static H576BOTerminalSurface g_h576boTerminalSurface{};
struct S26HRTerminalSample {
    float u, v, p, r, sweepSide;
    u32   frame, generation;
    const void* gui;
    i32   valid;
};
#include "../source/terminal_sweep_hr.inc"
#include "../source/terminal_touch_hs.inc"
} // namespace term_core

namespace vrinteract {

// Verified Linux Soma_NoSteam.bin.x86_64 offsets:
//   iEntity3D + 0x1c       : uint32_t mlUniqueID
//   iPhysicsBody + 0x270   : void* mpUserData (iLuxEntity*)
//   iPhysicsBody + 0x288   : bool mbCollide
//   cPhysicsBodyNewton+0x290: NewtonBody* mpNewtonBody
//   iLuxEntity + 0xb0      : const char* msName (GCC 4.8 COW std::string)
//   iLuxEntity + 0x299     : bool mbActive
//   cLuxProp + 0x648       : iPhysicsBody* mpMainBody
namespace boff {
    constexpr ptrdiff_t kUniqueID    = 0x01c;
    constexpr ptrdiff_t kUserData    = 0x270;
    constexpr ptrdiff_t kCollide     = 0x288;
    constexpr ptrdiff_t kNewtonBody  = 0x290;
    constexpr ptrdiff_t kEntName     = 0x0b0;
    constexpr ptrdiff_t kEntActive   = 0x299;
} // namespace boff

// GCC 4.8 COW std::string stack buffer (refcount = -1 forces deep copy)
template <size_t N>
struct CowStr {
    struct alignas(8) Rep {
        size_t  len, cap;
        int32_t refcount, pad;
        char    data[N];
    } rep;
    char* ptr;
    explicit CowStr(const char* s) {
        size_t len = 0;
        if (s) while (s[len] && len + 1 < N) { rep.data[len] = s[len]; ++len; }
        rep.data[len] = '\0';
        rep.len = len; rep.cap = len; rep.refcount = -1; rep.pad = 0;
        ptr = rep.data;
    }
    const void* stdStrPtr() const { return &ptr; }
};

using PFN_GetMainBody     = void* (*)(void* entity);
using PFN_MapOnEnter      = void (*)(void* map, bool a, bool b);
using PFN_MapDestroy      = void (*)(void* mapHandler, void* map, bool a, bool b);
using PFN_EntOnInteract   = bool (*)(void* ent, int type, void* body, const float* focusPos, const void* dataStr);
using PFN_EntCanInteract  = bool (*)(void* ent, int type, void* body);
using PFN_EntInteractDis  = bool (*)(void* ent);
using PFN_NewtonGetMatrix  = void (*)(const void* body, float* mtx);
using PFN_NewtonGetAABB    = void (*)(const void* body, float* p0, float* p1);
using PFN_NewtonGetUserData = void* (*)(const void* body);

static PFN_GetMainBody      o_PropGetMainBody   = nullptr;
static PFN_GetMainBody      o_AreaGetMainBody   = nullptr;
static PFN_MapOnEnter       o_MapOnEnter        = nullptr;
static PFN_MapDestroy       o_MapDestroy        = nullptr;
static PFN_EntOnInteract    p_EntOnInteract     = nullptr;
static PFN_EntCanInteract   p_EntCanInteract    = nullptr;
static PFN_EntInteractDis   p_EntInteractDis    = nullptr;
static PFN_NewtonGetMatrix  p_NewtonGetMatrix   = nullptr;
static PFN_NewtonGetAABB    p_NewtonGetAABB     = nullptr;
static PFN_NewtonGetUserData p_NewtonGetUserData = nullptr;

static HostCallbacks g_cb{};
static LogFn         g_log = nullptr;

static std::atomic<bool> g_mapTransitioning{false};
static bool g_introActive   = false;
static bool g_finaleActive  = false;
static bool g_handoffAfterMap = false;

// Unified GetMainBody() capture slot (shared across VRROCKERY, VRAUX, VRPHONEX, VROMNI*, etc.)
static std::atomic<bool> g_captureArmed{false};
static CapturedBody      g_captured{};
static bool              g_capturedValid = false;

// VRAUX forwarding pairs (Area_InteractAux.hps: area -> parent)
struct AuxPair {
    bool  used = false;
    void* areaBody    = nullptr;
    void* parentBody  = nullptr;
    void* parentOwner = nullptr;
};
static AuxPair g_auxPairs[32]{};
static int     g_auxPhase = 0; // 0=idle, 1=expect area, 2=expect parent
static void*   g_auxPendingArea = nullptr;

// VRROCKERY / VRHANDCONTACT registered physical button/switch/lever bodies (source/rocker_y.inc)
struct RockerEntry {
    bool        used      = false;
    bool        active    = false;
    bool        blocked   = false;
    uint32_t    uniqueId  = 0;
    int         frontAxis = 2; // 1=Y (power pump/button), 2=Z (wall switch)
    uint32_t    handMask  = 0;
    void*       owner     = nullptr;
    void*       mainWrap  = nullptr;
    const void* mainRaw   = nullptr;
};
static RockerEntry g_rockers[64]{};
static int         g_rockerCount = 0;
static bool        g_rockerCapture = false;
static CapturedBody g_rockerMain{};
static bool        g_rockerMainValid = false;
static uint32_t    g_rockerHitLogs = 0;

// Solid hand-contact bodies (substation flipbutton, elevator fuse rod — hand_contact_jb.inc)
struct SolidContactEntry {
    bool     used     = false;
    uint32_t uniqueId = 0;
    void*    owner    = nullptr;
    void*    mainWrap = nullptr;
    const void* mainRaw = nullptr;
    bool     blocked  = false;
};
static SolidContactEntry g_solidContacts[32]{};

// Milestone 8: 3D terminal surface + fingertip touch + laser ImGui injection (matching source/s26n.c)
struct TermGuiQueue {
    int   held       = 0;
    int   inputDown  = 0;
    int   read       = 0;
    int   count      = 0;
    int   heldDirect = 0;
    float pos[2]     = {0.0f, 0.0f};
    struct Edge {
        int   kind   = 0; // 1=DOWN, 2=UP
        int   direct = 0; // 1=physical fingertip, 0=laser pointer
        float pos[2] = {0.0f, 0.0f};
    } edges[8]{};
};

static bool TermQueueEnqueue(TermGuiQueue& q, bool down, bool direct, float x, float y) {
    if (down) {
        if (q.inputDown || q.count >= 7) return false;
    } else if (!q.inputDown) {
        return true;
    }
    if (q.count >= 8) return false;
    int at = (q.read + q.count) & 7;
    q.edges[at].kind   = down ? 1 : 2;
    q.edges[at].direct = direct ? 1 : 0;
    q.edges[at].pos[0] = x;
    q.edges[at].pos[1] = y;
    ++q.count;
    q.inputDown = down ? 1 : 0;
    return true;
}

static int TermQueueConsume(TermGuiQueue& q, float outPos[2]) {
    int kind = 0;
    const float* p = q.pos;
    if (q.count > 0) {
        const auto& e = q.edges[q.read];
        kind         = e.kind;
        p            = e.pos;
        q.held       = (kind == 1) ? 1 : 0;
        q.heldDirect = q.held ? e.direct : 0;
        q.read       = (q.read + 1) & 7;
        --q.count;
    } else if (q.held) {
        kind = 3;
    }
    outPos[0] = p[0];
    outPos[1] = p[1];
    return kind;
}

static void TermQueueCancel(TermGuiQueue& q) {
    q.read = 0;
    q.count = 0;
    q.inputDown = q.held;
    if (q.held) TermQueueEnqueue(q, false, false, q.pos[0], q.pos[1]);
}

static std::atomic<bool> g_termSurfaceValid{false};
static uint32_t g_termGeneration = 0;
static uint32_t g_termFrame = 0;
static int      g_guiCaptureMode = 0; // 0=none, 1=terminal (VRGUI/C), 2=prop (VRGUI/R)
static void*    g_termImGui = nullptr;
static bool     g_guiOwnFrame = false;
static bool     g_guiHavePos  = false;
static float    g_guiLastPos[2] = {0.0f, 0.0f};
static TermGuiQueue g_guiQueue{};
static thread_local bool g_injectingImGui = false;
static void*    g_regTermGuis[128]{};
static uint32_t g_regTermGuiCount = 0;

static term_core::S26HRTerminalSample g_termSamples[2]{};
static bool     g_termPointerDown   = false;
static int      g_termPointerHand   = -1;
static float    g_termPointerSide   = 1.0f;
static bool     g_termHaveLast      = false;
static bool     g_termHoverValid    = false;
static int      g_termLaserHand     = -1;
static bool     g_termLaserTrigPrev[2] = {false, false};
static bool     g_termEntryWaitRel[2] = {false, false};
static bool     g_termLaserVisActive  = false;
static int      g_termLaserVisHand    = -1;
static float    g_termLaserVisOrig[3] = {};
static float    g_termLaserVisDir[3]  = {};
static float    g_termLaserVisDist    = 0.0f;
static uint32_t g_termTapLogs         = 0;

static bool     g_termTouchActive = false;
static bool     g_termTouchClick  = false;
static bool     g_termTouchPrevDown = false;
static float    g_termTouchVirt[2] = {0.0f, 0.0f};
static std::atomic<bool> g_worldCtrlAllowed{false};
static std::atomic<bool> g_keyTermAllowed{false};
static char     g_padName[128] = {};
static bool     g_padActive = false;
static bool     g_readCapture = false;

// Milestone 9: WAU Healing (VRHEAL) + Physical Story Phone (VRPHONEX / VRPHONEQ)
static HandSample g_lastHands[2]{};
static float      g_lastHeadW[3] = {};
static bool       g_manualHeal = false;
static bool       g_healCaptureScope = false;
static char       g_healCaptureName[128] = {};
static const void* g_healCapturedBody = nullptr;

static bool        g_phoneActive = false;
static bool        g_phonePending = false;
static bool        g_phoneRequest = false;
static bool        g_phoneCapture = false;
static bool        g_phoneAnswered = false;
static bool        g_phoneGripArmed = false;
static int         g_phoneTap = 0; // 0=none, 1=Accept, 2=Reject
static bool        g_phoneTapArmed[2] = { false, false };
static float       g_phonePulseTimer = 0.0f;
static uint32_t    g_phoneLeaseFrames = 0;
static const void* g_phoneRaw = nullptr;
static void*       g_phoneWrapper = nullptr;
static float       g_phoneGuideRows[3][3] = {};
static uint32_t    g_phoneGuideMask = 0;

static std::mutex g_stateMutex;

static const void* RawFromWrapper(void* wrapper) {
    if (!wrapper) return nullptr;
    return *(const void* const*)((const uint8_t*)wrapper + boff::kNewtonBody);
}

static void RecordMainBodyCapture(void* entity, void* bodyWrapper) {
    if (!entity || !bodyWrapper) return;
    const void* raw = RawFromWrapper(bodyWrapper);

    if (g_auxPhase == 1) {
        g_auxPendingArea = bodyWrapper;
        return;
    }
    if (g_auxPhase == 2 && g_auxPendingArea) {
        for (int i = 0; i < 32; ++i) {
            if (!g_auxPairs[i].used || g_auxPairs[i].areaBody == g_auxPendingArea) {
                g_auxPairs[i] = { true, g_auxPendingArea, bodyWrapper, entity };
                break;
            }
        }
        g_auxPendingArea = nullptr;
        return;
    }
    if (g_rockerCapture) {
        g_rockerMain = { entity, bodyWrapper, raw };
        g_rockerMainValid = (raw != nullptr);
    }
    if (g_healCaptureScope && raw) {
        g_healCapturedBody = raw;
    }
    if (g_phoneCapture && raw) {
        g_phoneRaw = raw;
        g_phoneWrapper = bodyWrapper;
    }
    vrinv::OnMainBodyCaptured(entity, bodyWrapper, raw);
    if (g_captureArmed.load(std::memory_order_acquire)) {
        g_captured = { entity, bodyWrapper, raw };
        g_capturedValid = (raw != nullptr);
    }
}

static void* d_PropGetMainBody(void* self) {
    void* body = o_PropGetMainBody ? o_PropGetMainBody(self) : nullptr;
    if (body) RecordMainBodyCapture(self, body);
    return body;
}

static void* d_AreaGetMainBody(void* self) {
    void* body = o_AreaGetMainBody ? o_AreaGetMainBody(self) : nullptr;
    if (body) RecordMainBodyCapture(self, body);
    return body;
}

static bool PatchVtableSlot(const char* vtableSym, const char* fnSym, void* detour, void** outOrig) {
    void** vt = (void**)dlsym(RTLD_DEFAULT, vtableSym);
    void* target = dlsym(RTLD_DEFAULT, fnSym);
    if (!vt || !target) return false;
    // Scan first 120 slots of the vtable for the exact target address.
    for (int i = 0; i < 120; ++i) {
        if (vt[i] == target) {
            uintptr_t page = ((uintptr_t)&vt[i]) & ~(uintptr_t)(sysconf(_SC_PAGESIZE) - 1);
            if (mprotect((void*)page, (size_t)sysconf(_SC_PAGESIZE), PROT_READ | PROT_WRITE) != 0) {
                return false;
            }
            *outOrig = target;
            vt[i] = detour;
            mprotect((void*)page, (size_t)sysconf(_SC_PAGESIZE), PROT_READ);
            return true;
        }
    }
    return false;
}

static void d_MapDestroy(void* mapHandler, void* map, bool a, bool b) {
    g_mapTransitioning.store(true, std::memory_order_release);
    ResetMapState("cLuxMapHandler::DestroyMap");
    if (g_cb.onMapTransition) g_cb.onMapTransition(false);
    if (o_MapDestroy) o_MapDestroy(mapHandler, map, a, b);
}

static void d_MapOnEnter(void* map, bool a, bool b) {
    if (o_MapOnEnter) o_MapOnEnter(map, a, b);
    g_mapTransitioning.store(false, std::memory_order_release);
    if (g_cb.onMapTransition) g_cb.onMapTransition(true);
    if (g_handoffAfterMap && !g_introActive && !g_finaleActive) {
        g_handoffAfterMap = false;
        if (g_cb.setFlatMode) g_cb.setFlatMode(false, "MapEnter after Intro/Finale");
    }
}

void ResetMapState(const char* reason) {
    std::lock_guard<std::mutex> lk(g_stateMutex);
    g_captureArmed.store(false, std::memory_order_release);
    g_captured = {};
    g_capturedValid = false;
    for (auto& p : g_auxPairs) p = {};
    g_auxPhase = 0;
    g_auxPendingArea = nullptr;
    for (auto& r : g_rockers) r = {};
    g_rockerCount = 0;
    g_rockerCapture = false;
    g_rockerMain = {};
    g_rockerMainValid = false;
    for (auto& s : g_solidContacts) s = {};
    g_termSurfaceValid.store(false, std::memory_order_release);
    ++g_termGeneration;
    g_guiCaptureMode = 0;
    g_termImGui = nullptr;
    g_guiOwnFrame = false;
    g_guiHavePos = false;
    g_guiQueue = {};
    g_regTermGuiCount = 0;
    for (auto& s : g_termSamples) s = {};
    term_core::g_s26hsTouch = {};
    g_termPointerDown = false;
    g_termPointerHand = -1;
    g_termPointerSide = 1.0f;
    g_termHaveLast    = false;
    g_termHoverValid  = false;
    g_termLaserHand   = -1;
    g_termEntryWaitRel[0] = g_termEntryWaitRel[1] = false;
    g_termLaserVisActive = false;
    g_termLaserVisHand   = -1;
    g_termTouchActive = false;
    g_termTouchClick  = false;
    g_termTouchPrevDown = false;
    g_worldCtrlAllowed.store(false, std::memory_order_release);
    g_keyTermAllowed.store(false, std::memory_order_release);
    g_padName[0] = '\0';
    g_padActive = false;
    g_readCapture = false;
    g_manualHeal = false;
    g_healCaptureScope = false;
    g_healCaptureName[0] = '\0';
    g_healCapturedBody = nullptr;
    g_phoneActive = g_phonePending = g_phoneRequest = g_phoneCapture = false;
    g_phoneAnswered = g_phoneGripArmed = false;
    g_phoneTap = 0; g_phoneTapArmed[0] = g_phoneTapArmed[1] = false;
    g_phoneRaw = nullptr; g_phoneWrapper = nullptr; g_phoneGuideMask = 0;
    if (g_log && reason) g_log("VR interact: map state reset (%s)", reason);
}

bool IsMapTransitioning() {
    return g_mapTransitioning.load(std::memory_order_acquire);
}

void ArmBodyCapture(bool enable) {
    g_capturedValid = false;
    g_captured = {};
    g_captureArmed.store(enable, std::memory_order_release);
}

bool ConsumeCapturedBody(CapturedBody* out) {
    g_captureArmed.store(false, std::memory_order_release);
    if (!g_capturedValid) return false;
    if (out) *out = g_captured;
    g_capturedValid = false;
    return true;
}

void* FindAuxParentForBody(void* areaBodyWrapper) {
    if (!areaBodyWrapper) return nullptr;
    std::lock_guard<std::mutex> lk(g_stateMutex);
    for (int i = 0; i < 32; ++i) {
        if (g_auxPairs[i].used && g_auxPairs[i].areaBody == areaBodyWrapper) {
            return g_auxPairs[i].parentOwner;
        }
    }
    return nullptr;
}

static bool IsTerminalEventGateUnlocked() {
    if (!g_termSurfaceValid.load(std::memory_order_acquire)) return false;
    if (g_mapTransitioning.load(std::memory_order_acquire)) return false;
    if (!g_cb.isGameplayVR || !g_cb.isGameplayVR()) return false;
    const int pState = g_cb.getPlayerState ? g_cb.getPlayerState() : 0;
    return (pState == 8 || pState == 9);
}

static void RegisterTerminalGuiLocked(void* imgui) {
    if (!imgui) return;
    for (uint32_t i = 0; i < g_regTermGuiCount; ++i) {
        if (g_regTermGuis[i] == imgui) return;
    }
    if (g_regTermGuiCount < 128u) g_regTermGuis[g_regTermGuiCount++] = imgui;
}

static void ForgetTerminalGuiLocked(void* imgui) {
    for (uint32_t i = 0; i < g_regTermGuiCount; ) {
        if (g_regTermGuis[i] != imgui) { ++i; continue; }
        g_regTermGuis[i] = g_regTermGuis[--g_regTermGuiCount];
        g_regTermGuis[g_regTermGuiCount] = nullptr;
    }
}

static void SurfaceUVToVirt(const term_core::H576BOTerminalSurface& S, float u, float v, float outVirt[2]) {
    const float cu = std::max(0.0f, std::min(1.0f, u));
    const float cv = std::max(0.0f, std::min(1.0f, v));
    const float x  = S.uv0[0] + cu * S.uvU[0] + cv * S.uvV[0];
    const float y  = S.uv0[1] + cu * S.uvU[1] + cv * S.uvV[1];
    outVirt[0] = x * S.virtualSize[0] + S.virtualOffset[0];
    outVirt[1] = y * S.virtualSize[1] + S.virtualOffset[1];
}

static void ReleaseTerminalPointerLocked(bool keepSurface) {
    if (!keepSurface) {
        for (auto& s : g_termSamples) s = {};
    } else {
        for (auto& s : g_termSamples) s.valid = 0;
    }
    if (g_termPointerDown) {
        TermQueueEnqueue(g_guiQueue, false, false, g_guiQueue.pos[0], g_guiQueue.pos[1]);
        g_termPointerDown = false;
    }
    g_termPointerHand = -1;
    g_termPointerSide = 1.0f;
    g_termHaveLast    = false;
    if (!keepSurface) {
        g_termHoverValid = false;
        g_termLaserHand  = -1;
        g_termLaserVisActive = false;
        g_termLaserVisHand   = -1;
        g_termSurfaceValid.store(false, std::memory_order_release);
    }
}

bool HandleImGuiSendVirtPos(void* imgui) {
    if (g_injectingImGui) return false;
    std::lock_guard<std::mutex> lk(g_stateMutex);
    if (g_guiCaptureMode == 2) {
        RegisterTerminalGuiLocked(imgui);
        return true; // Swallow VRGUI/R (0,0) registration handshake.
    }
    if (g_guiCaptureMode == 1) {
        RegisterTerminalGuiLocked(imgui);
        if (imgui && imgui != g_termImGui) {
            term_core::g_s26hsTouch.remaining = 0.0f;
            g_guiHavePos = false;
            g_guiQueue = {};
            g_termImGui = imgui;
        }
        return true; // Swallow VRGUI/C (0,0) capture handshake.
    }
    if (imgui && imgui == g_termImGui && g_guiOwnFrame && IsTerminalEventGateUnlocked()) {
        return true;
    }
    return false;
}

static bool IsRegisteredTerminalGuiLocked(void* imgui) {
    if (!imgui) return false;
    for (uint32_t i = 0; i < g_regTermGuiCount; ++i) {
        if (g_regTermGuis[i] == imgui) return true;
    }
    return false;
}

bool ShouldSwallowImGuiAction(void* imgui, int action, bool down) {
    if (g_injectingImGui) return false;
    if (action != 1 /* eImGuiAction_MouseLeft */) return false;
    if (g_cb.isPaused && g_cb.isPaused()) return false;
    if (!g_cb.isGameplayVR || !g_cb.isGameplayVR()) return false;
    std::lock_guard<std::mutex> lk(g_stateMutex);
    if (!imgui || !g_termSurfaceValid.load(std::memory_order_acquire)) return false;
    const bool isTarget = (imgui == g_termImGui) || (g_termImGui == nullptr) || IsRegisteredTerminalGuiLocked(imgui);
    if (!isTarget) return false;
    // Swallow external MouseLeft presses (including the 1-frame window right after VRTERM/B
    // before the first VRGUI/C handshake, so the Trigger pull that entered terminal mode
    // can never leak a click onto the screen), plus any MouseLeft call during an owned frame.
    if (down) return true;
    return g_guiOwnFrame && IsTerminalEventGateUnlocked();
}

void OnImGuiBegin(void* imgui, float dt, PFN_ImGuiSendVirtPos origMotion, PFN_ImGuiSendAction origAction) {
    if (!imgui || !origMotion || !origAction) return;
    bool pausedOrBlocked = (g_cb.isPaused && g_cb.isPaused()) ||
                           (g_cb.isCutsceneHidden && g_cb.isCutsceneHidden()) ||
                           g_mapTransitioning.load(std::memory_order_acquire);

    bool  needRelease = false;
    bool  doInject    = false;
    float pos[2]      = {0.0f, 0.0f};
    float rel[2]      = {0.0f, 0.0f};
    bool  injDown     = false;
    bool  injEdge     = false;
    int   logKind     = 0;

    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        if (pausedOrBlocked) {
            TermQueueCancel(g_guiQueue);
            term_core::g_s26hsTouch.remaining = 0.0f;
        }
        if (imgui != g_termImGui) return;
        g_guiOwnFrame = false;
        if (!IsTerminalEventGateUnlocked() || pausedOrBlocked) {
            if (g_guiQueue.held) needRelease = true;
            term_core::g_s26hsTouch.remaining = 0.0f;
            g_guiQueue = {};
        } else {
            int kind = TermQueueConsume(g_guiQueue, pos);
            if (!kind && g_termPointerDown && g_termHaveLast) kind = 4;
            if (!kind && g_termHoverValid)                    kind = 5;
            if (!kind) {
                term_core::g_s26hsTouch.remaining = 0.0f;
            } else {
                g_guiOwnFrame = true;
                // Linux cImGui::mvMousePos verified at +0x4074 (cImGui::SendMouseVirtualPosition).
                const float* prev = g_guiHavePos ? g_guiLastPos
                                                 : (const float*)((const uint8_t*)imgui + 0x4074);
                rel[0] = pos[0] - prev[0];
                rel[1] = pos[1] - prev[1];
                g_guiLastPos[0] = pos[0];
                g_guiLastPos[1] = pos[1];
                g_guiHavePos = true;
                doInject = true;
                if (kind == 5) {
                    // Hover-only cursor update (no click) so widgets highlight under laser/finger.
                    term_core::g_s26hsTouch.remaining = 0.0f;
                    injDown = false;
                    injEdge = false;
                } else {
                    int edge = term_core::s26hs_touch_edge(&term_core::g_s26hsTouch, kind,
                                                           g_guiQueue.heldDirect, dt);
                    injDown = (kind == 1 || kind == 3);
                    injEdge = (edge != 0);
                    if ((kind == 1 || kind == 2) && g_termTapLogs < 24u) {
                        ++g_termTapLogs;
                        logKind = kind;
                    }
                }
            }
        }
    }

    if (needRelease) {
        g_injectingImGui = true;
        origAction(imgui, 1, false, false);
        g_injectingImGui = false;
        return;
    }
    if (doInject) {
        g_injectingImGui = true;
        // Prime both mvPrevMousePos (+0x407c) and mvMousePos (+0x4074) while preserving mvMouseRel.
        origMotion(imgui, pos, rel);
        origMotion(imgui, pos, rel);
        origAction(imgui, 1 /* eImGuiAction_MouseLeft */, injDown, injEdge);
        g_injectingImGui = false;
        if (logKind && g_log) {
            g_log("VR terminal ImGui %s at virtual (%.1f, %.1f)",
                  logKind == 1 ? "DOWN" : "UP", pos[0], pos[1]);
        }
    }
}

void OnImGuiEnd(void* imgui) {
    if (!imgui) return;
    std::lock_guard<std::mutex> lk(g_stateMutex);
    if (imgui == g_termImGui && g_guiOwnFrame && term_core::g_s26hsTouch.remaining > 0.0f) {
        // Linux cImGui::CheckBecamePressedAction marks +0x40a1 when a widget consumes MouseLeft.
        bool used = (*((const uint8_t*)imgui + 0x40a1) != 0);
        term_core::s26hs_touch_consumed(&term_core::g_s26hsTouch, used ? 1 : 0);
    }
}

void OnImGuiDestroy(void* imgui) {
    if (!imgui) return;
    std::lock_guard<std::mutex> lk(g_stateMutex);
    ForgetTerminalGuiLocked(imgui);
    if (imgui == g_termImGui) {
        g_termImGui = nullptr;
        g_guiOwnFrame = false;
        g_guiHavePos = false;
        g_guiQueue = {};
        term_core::g_s26hsTouch.remaining = 0.0f;
    }
}

bool IsRegisteredTerminalGui(void* imgui) {
    if (!imgui) return false;
    std::lock_guard<std::mutex> lk(g_stateMutex);
    for (uint32_t i = 0; i < g_regTermGuiCount; ++i) {
        if (g_regTermGuis[i] == imgui) return true;
    }
    return false;
}

bool GetTerminalTouchState(float outVirtPos[2], bool* outClickDown) {
    std::lock_guard<std::mutex> lk(g_stateMutex);
    if (!g_termTouchActive) {
        if (outClickDown) *outClickDown = false;
        return false;
    }
    if (outVirtPos) {
        outVirtPos[0] = g_termTouchVirt[0];
        outVirtPos[1] = g_termTouchVirt[1];
    }
    if (outClickDown) *outClickDown = g_termTouchClick;
    return true;
}

bool GetTerminalLaserVisual(int* outHand, float outOrigin[3], float outDir[3], float* outDist) {
    std::lock_guard<std::mutex> lk(g_stateMutex);
    if (!g_termLaserVisActive) return false;
    if (outHand) *outHand = g_termLaserVisHand;
    if (outOrigin) std::memcpy(outOrigin, g_termLaserVisOrig, 3 * sizeof(float));
    if (outDir)    std::memcpy(outDir,    g_termLaserVisDir,  3 * sizeof(float));
    if (outDist)   *outDist = g_termLaserVisDist;
    return true;
}

bool IsTerminalSurfaceActive() {
    return g_termSurfaceValid.load(std::memory_order_acquire);
}

bool IsWorldControlsAllowedInTerminal() {
    return g_worldCtrlAllowed.load(std::memory_order_acquire);
}

static bool ParseTerminalSurfaceCSV(const char* csv, term_core::H576BOTerminalSurface* out) {
    if (!csv || !csv[0] || !out) return false;
    float v[22] = {};
    int n = 0;
    const char* p = csv;
    while (*p && n < 22) {
        char* end = nullptr;
        v[n] = std::strtof(p, &end);
        if (end == p || !std::isfinite(v[n])) return false;
        ++n;
        p = end;
        if (*p == ',') ++p;
        else if (*p != '\0') return false;
    }
    if (n != 16 && n != 22) return false;
    *out = {};
    out->uv0[0] = 0.0f; out->uv0[1] = 0.0f;
    out->uvU[0] = 1.0f; out->uvU[1] = 0.0f;
    out->uvV[0] = 0.0f; out->uvV[1] = 1.0f;
    for (int i = 0; i < 3; ++i) {
        out->p0[i]     = v[i];
        out->uSpan[i]  = v[3 + i];
        out->vSpan[i]  = v[6 + i];
        out->normal[i] = v[9 + i];
    }
    out->virtualSize[0]   = v[12];
    out->virtualSize[1]   = v[13];
    out->virtualOffset[0] = v[14];
    out->virtualOffset[1] = v[15];
    if (n == 22) {
        out->hasMeshUV = true;
        out->uv0[0] = v[16]; out->uv0[1] = v[17];
        out->uvU[0] = v[18]; out->uvU[1] = v[19];
        out->uvV[0] = v[20]; out->uvV[1] = v[21];
        float uvDet = out->uvU[0] * out->uvV[1] - out->uvU[1] * out->uvV[0];
        if (std::fabs(uvDet) <= 1e-6f) return false;
    }
    float uu = term_core::h10_dot(out->uSpan, out->uSpan);
    float vv = term_core::h10_dot(out->vSpan, out->vSpan);
    float nn = term_core::h10_dot(out->normal, out->normal);
    if (uu < 0.000025f || vv < 0.000025f || uu > 100.0f || vv > 100.0f || nn < 0.25f || nn > 2.25f) return false;
    if (out->virtualSize[0] < 16.0f || out->virtualSize[1] < 16.0f) return false;
    return true;
}

static bool ParseU32(const char* s, uint32_t* out) {
    if (!s || !s[0]) return false;
    uint32_t v = 0;
    for (int i = 0; s[i]; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10u + (uint32_t)(s[i] - '0');
    }
    *out = v;
    return true;
}

static int FindRockerById(uint32_t id) {
    for (int i = 0; i < g_rockerCount; ++i) {
        if (g_rockers[i].used && g_rockers[i].uniqueId == id) return i;
    }
    return -1;
}

// Point-to-AABB distance for fast, safe proximity contact on registered rocker/button bodies.
static float DistPointToBodyAABB(const void* rawNewton, const float p[3], float outCenter[3]) {
    if (!rawNewton || !p_NewtonGetAABB) return 999.0f;
    alignas(16) float p0[4] = {}, p1[4] = {};
    p_NewtonGetAABB(rawNewton, p0, p1);
    float dx = std::max({ p0[0] - p[0], 0.0f, p[0] - p1[0] });
    float dy = std::max({ p0[1] - p[1], 0.0f, p[1] - p1[1] });
    float dz = std::max({ p0[2] - p[2], 0.0f, p[2] - p1[2] });
    if (outCenter) {
        outCenter[0] = 0.5f * (p0[0] + p1[0]);
        outCenter[1] = 0.5f * (p0[1] + p1[1]);
        outCenter[2] = 0.5f * (p0[2] + p1[2]);
    }
    return std::sqrt(dx*dx + dy*dy + dz*dz);
}

void Tick(const HandSample hands[2], const float headWorldPos[3], float dt) {
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        g_lastHands[0] = hands[0];
        g_lastHands[1] = hands[1];
        if (headWorldPos) {
            g_lastHeadW[0] = headWorldPos[0];
            g_lastHeadW[1] = headWorldPos[1];
            g_lastHeadW[2] = headWorldPos[2];
        }
    }
    if (g_mapTransitioning.load(std::memory_order_acquire)) return;
    if (!g_cb.isGameplayVR || !g_cb.isGameplayVR()) return;
    if (g_cb.isPaused && g_cb.isPaused()) return;
    if (g_cb.isCutsceneHidden && g_cb.isCutsceneHidden()) return;
    const int pState = g_cb.getPlayerState ? g_cb.getPlayerState() : 0;
    const float scale = g_cb.getWorldScale ? g_cb.getWorldScale() : 1.0f;

    // -1) Story phone ringing / retrieval / Accept-Reject fingertip tap (exact UV math from source/phone_x.inc)
    if (g_phoneActive) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        if (++g_phoneLeaseFrames > 180) {
            g_phoneActive = g_phonePending = g_phoneRequest = false;
        } else if (g_phonePending) {
            const bool rValid = hands[1].valid;
            const bool rOcc   = g_cb.getHeldBody && (g_cb.getHeldBody(1) != nullptr);
            if (!rValid || rOcc) {
                g_phoneGripArmed = false;
                g_phoneRequest   = false;
            } else {
                const float sq = std::max(hands[1].grip, hands[1].trigger);
                if (sq < 0.28f) { g_phoneGripArmed = true; g_phoneRequest = false; }
                if (sq > 0.55f && g_phoneGripArmed) { g_phoneGripArmed = false; g_phoneRequest = true; }
                if (dt > 0.0f && dt < 0.1f) g_phonePulseTimer -= dt;
                if (g_phonePulseTimer <= 0.0f && !g_phoneRequest) {
                    if (g_cb.pulseHaptic) g_cb.pulseHaptic(1, 0.16f, 0.035f);
                    g_phonePulseTimer = 0.85f;
                }
            }
        } else if (!g_phoneAnswered && g_phoneTap == 0 && g_phoneRaw && p_NewtonGetMatrix) {
            float bm[16];
            p_NewtonGetMatrix(g_phoneRaw, bm);
            const float tipR = 0.012f * scale;
            for (int h = 0; h < 2; ++h) {
                if (!hands[h].valid || (g_cb.getHeldBody && g_cb.getHeldBody(h) == g_phoneRaw)) {
                    g_phoneTapArmed[h] = false;
                    continue;
                }
                float d[3] = {
                    hands[h].tipPos[0] - bm[12],
                    hands[h].tipPos[1] - bm[13],
                    hands[h].tipPos[2] - bm[14]
                };
                float lx = d[0]*bm[0] + d[1]*bm[1] + d[2]*bm[2];
                float ly = d[0]*bm[4] + d[1]*bm[5] + d[2]*bm[6];
                float lz = d[0]*bm[8] + d[1]*bm[9] + d[2]*bm[10];
                // Exact UV mapping from source/phone_x.inc s26x_phone_hit
                float u = (0.04055895f - lz) / 0.08111791f;
                float v = (lx + 0.07223097f) / 0.1433988f;
                float dist = ly - 0.00689458f;
                if (dist > tipR + 0.025f) { g_phoneTapArmed[h] = true; continue; }
                if (dist < -0.004f)       { g_phoneTapArmed[h] = false; continue; }
                if (dist > tipR + 0.012f) continue;
                int hit = (v >= 0.60f && v <= 0.775f)
                              ? ((u >= 0.05f && u <= 0.50f) ? 1 : ((u >= 0.525f && u <= 0.975f) ? 2 : 0))
                              : 0;
                if (hit != 0 && g_phoneTapArmed[h]) {
                    g_phoneTapArmed[h] = false;
                    g_phoneTap = hit;
                    if (g_cb.pulseHaptic) g_cb.pulseHaptic(h, 0.35f, 0.030f);
                    break;
                }
            }
        }
    }

    // 0) Direct fingertip touch + 3D laser pointer on VRTERM screens (sharing terminal_sweep_hr & terminal_touch_hs)
    if (g_termSurfaceValid.load(std::memory_order_acquire) && (pState == 8 || pState == 9)) {
        int hapticHand = -1;
        {
            std::lock_guard<std::mutex> lk(g_stateMutex);
            ++g_termFrame;
            const auto& S = term_core::g_h576boTerminalSurface;
            const float uu  = term_core::h10_dot(S.uSpan, S.uSpan);
            const float vv  = term_core::h10_dot(S.vSpan, S.vSpan);
            const float uv  = term_core::h10_dot(S.uSpan, S.vSpan);
            const float det = uu * vv - uv * uv;
            const float nLen = std::sqrt(term_core::h10_dot(S.normal, S.normal));
            const void* guiTag = g_termImGui ? g_termImGui : (const void*)&g_termGeneration;

            // Require each hand's trigger to release below 0.30 at least once after VRTERM/B
            // before its laser trigger can click, preventing the entry trigger pull from
            // double-firing on the newly focused screen.
            for (int h = 0; h < 2; ++h) {
                if (g_termEntryWaitRel[h] && hands[h].trigger < 0.30f) {
                    g_termEntryWaitRel[h] = false;
                }
            }

            g_termHoverValid     = false;
            g_termLaserVisActive = false;
            g_termLaserVisHand   = -1;

            if (det > 1e-10f && nLen > 1e-4f) {
                const float invN  = 1.0f / nLen;
                const float nUnit[3] = { S.normal[0] * invN, S.normal[1] * invN, S.normal[2] * invN };
                const float skinR = 0.012f * scale;

                // Helper: project hand fingertip onto affine terminal plane (matching h576bo_terminal_tip).
                auto projectTip = [&](int h, float* outU, float* outV, float* outP) -> bool {
                    if (!hands[h].valid) return false;
                    float rel[3] = {
                        hands[h].tipPos[0] - S.p0[0],
                        hands[h].tipPos[1] - S.p0[1],
                        hands[h].tipPos[2] - S.p0[2]
                    };
                    float du = term_core::h10_dot(rel, S.uSpan);
                    float dv = term_core::h10_dot(rel, S.vSpan);
                    *outU = (du * vv - dv * uv) / det;
                    *outV = (dv * uu - du * uv) / det;
                    *outP = term_core::h10_dot(rel, nUnit);
                    return true;
                };

                // Helper: intersect controller aim ray with terminal plane (matching s26hd_screen_ray).
                auto rayScreen = [&](int h, float maxDist, float* outU, float* outV, float* outT) -> bool {
                    if (!hands[h].valid || !hands[h].aimValid || hands[h].holding) return false;
                    float denom = term_core::h10_dot(nUnit, hands[h].aimDir);
                    if (std::fabs(denom) < 1e-4f) return false;
                    float q[3] = {
                        S.p0[0] - hands[h].aimPos[0],
                        S.p0[1] - hands[h].aimPos[1],
                        S.p0[2] - hands[h].aimPos[2]
                    };
                    float t = term_core::h10_dot(q, nUnit) / denom;
                    if (!(t > 0.0f && t <= maxDist)) return false;
                    float hitRel[3] = {
                        hands[h].aimPos[0] + hands[h].aimDir[0] * t - S.p0[0],
                        hands[h].aimPos[1] + hands[h].aimDir[1] * t - S.p0[1],
                        hands[h].aimPos[2] + hands[h].aimDir[2] * t - S.p0[2]
                    };
                    float du = term_core::h10_dot(hitRel, S.uSpan);
                    float dv = term_core::h10_dot(hitRel, S.vSpan);
                    float u = (du * vv - dv * uv) / det;
                    float v = (dv * uu - du * uv) / det;
                    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return false;
                    *outU = u; *outV = v; *outT = t;
                    return true;
                };

                bool physHandled = false;

                // 0a) Active physical fingertip drag/hold continuation (priority over laser)
                if (g_termPointerDown && g_termLaserHand < 0) {
                    const int h = g_termPointerHand;
                    float u = 0.0f, v = 0.0f, p = 0.0f;
                    const bool curled = (h >= 0 && h < 2 && hands[h].indexCurl > 0.78f);
                    if (h < 0 || h > 1 || curled || !projectTip(h, &u, &v, &p)) {
                        ReleaseTerminalPointerLocked(true);
                    } else {
                        const float signedFront = p * g_termPointerSide;
                        if (signedFront > skinR + 0.018f * scale ||
                            signedFront < -0.10f * scale ||
                            u < -0.06f || u > 1.06f || v < -0.06f || v > 1.06f) {
                            ReleaseTerminalPointerLocked(true);
                        } else {
                            float virt[2];
                            SurfaceUVToVirt(S, u, v, virt);
                            g_guiQueue.pos[0] = virt[0];
                            g_guiQueue.pos[1] = virt[1];
                            g_termHaveLast    = true;
                            g_termHoverValid  = true;
                            g_termTouchActive = true;
                            g_termTouchClick  = true;
                            g_termTouchVirt[0] = virt[0];
                            g_termTouchVirt[1] = virt[1];
                            physHandled = true;
                        }
                    }
                }

                // 0b) Check for fresh physical fingertip contact (takes priority over laser)
                bool physHoverFound = false;
                float physHoverVirt[2] = {0.0f, 0.0f};
                if (!physHandled) {
                    for (int idx = 0; idx < 2; ++idx) {
                        const int h = (idx == 0) ? 1 : 0;
                        float u = 0.0f, v = 0.0f, p = 0.0f;
                        if (!projectTip(h, &u, &v, &p) || hands[h].indexCurl > 0.78f) {
                            g_termSamples[h].valid = 0;
                            continue;
                        }
                        int hit = term_core::s26hr_terminal_sample(&g_termSamples[h], &u, &v, &p, skinR,
                                                                   g_termFrame, g_termGeneration, guiTag, scale);
                        if (hit < 0) continue;
                        const float gap = std::max(0.0f, std::fabs(p) - skinR);
                        if (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f &&
                            (hit > 0 || gap <= term_core::H576BP_SURFACE_CAPTURE_M * scale)) {
                            // Physical fingertip contact takes priority over active laser.
                            if (g_termLaserHand >= 0) {
                                ReleaseTerminalPointerLocked(true);
                                g_termLaserHand = -1;
                            }
                            float virt[2];
                            SurfaceUVToVirt(S, u, v, virt);
                            g_guiQueue.pos[0] = virt[0];
                            g_guiQueue.pos[1] = virt[1];
                            g_termPointerHand = h;
                            g_termPointerSide = (p >= 0.0f) ? 1.0f : -1.0f;
                            g_termHaveLast    = true;
                            g_termHoverValid  = true;
                            g_termPointerDown = true;
                            if (!TermQueueEnqueue(g_guiQueue, true, true /*direct*/, virt[0], virt[1])) {
                                g_termPointerDown = false;
                                g_termPointerHand = -1;
                            } else {
                                hapticHand = h;
                            }
                            g_termTouchActive  = true;
                            g_termTouchClick   = g_termPointerDown;
                            g_termTouchVirt[0] = virt[0];
                            g_termTouchVirt[1] = virt[1];
                            physHandled = true;
                            break;
                        }
                        if (!physHoverFound && u >= -0.05f && u <= 1.05f && v >= -0.05f && v <= 1.05f &&
                            std::fabs(p) <= 0.12f * scale) {
                            SurfaceUVToVirt(S, u, v, physHoverVirt);
                            physHoverFound = true;
                        }
                    }
                }

                // 0c) 3D Laser pointer + Trigger on VRTERM surface (when physical touch isn't active)
                if (!physHandled) {
                    g_termTouchActive = false;
                    g_termTouchClick  = false;
                    const bool laserEnabled = !g_cb.isTerminalLaserEnabled || g_cb.isTerminalLaserEnabled();
                    const int oldLaser = g_termLaserHand;
                    bool laserHit = false;
                    if (laserEnabled) {
                        const int first = (oldLaser >= 0 && oldLaser < 2) ? oldLaser : 1;
                        for (int j = 0; j < 2; ++j) {
                            const int h = (j == 0) ? first : (1 - first);
                            if (oldLaser >= 0 && g_termPointerDown && h != oldLaser) continue;
                            float u = 0.0f, v = 0.0f, t = 0.0f;
                            if (!rayScreen(h, 3.0f * scale, &u, &v, &t)) continue;

                            float virt[2];
                            SurfaceUVToVirt(S, u, v, virt);
                            g_termLaserHand   = h;
                            g_termPointerHand = h;
                            g_guiQueue.pos[0] = virt[0];
                            g_guiQueue.pos[1] = virt[1];
                            g_termHaveLast    = true;
                            g_termHoverValid  = true;

                            g_termLaserVisActive = true;
                            g_termLaserVisHand   = h;
                            std::memcpy(g_termLaserVisOrig, hands[h].aimPos, 3 * sizeof(float));
                            std::memcpy(g_termLaserVisDir,  hands[h].aimDir, 3 * sizeof(float));
                            g_termLaserVisDist   = t;

                            const bool trigDown = (hands[h].trigger > 0.55f);
                            const bool trigHeld = (hands[h].trigger > 0.45f);
                            const bool trigEdge = trigDown && !g_termLaserTrigPrev[h];
                            if (g_termPointerDown && !trigHeld) {
                                ReleaseTerminalPointerLocked(true);
                            } else if (!g_termPointerDown && trigEdge && !g_termEntryWaitRel[h]) {
                                g_termPointerDown = true;
                                if (!TermQueueEnqueue(g_guiQueue, true, false /*laser*/, virt[0], virt[1])) {
                                    g_termPointerDown = false;
                                } else {
                                    hapticHand = h;
                                }
                            }
                            laserHit = true;
                            break;
                        }
                    }
                    for (int h = 0; h < 2; ++h) {
                        g_termLaserTrigPrev[h] = (hands[h].trigger > 0.55f);
                    }
                    if (!laserHit) {
                        if (oldLaser >= 0) {
                            ReleaseTerminalPointerLocked(true);
                            g_termLaserHand = -1;
                        }
                        if (physHoverFound) {
                            g_guiQueue.pos[0]  = physHoverVirt[0];
                            g_guiQueue.pos[1]  = physHoverVirt[1];
                            g_termHoverValid   = true;
                            g_termTouchActive  = true;
                            g_termTouchVirt[0] = physHoverVirt[0];
                            g_termTouchVirt[1] = physHoverVirt[1];
                        }
                    }
                }
            }
        }
        if (hapticHand >= 0 && g_cb.pulseHaptic) {
            g_cb.pulseHaptic(hapticHand, 0.28f, 0.022f);
        }
    } else if (g_termTouchActive || g_termTouchPrevDown || g_termPointerDown || g_termLaserVisActive || g_termHoverValid) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        ReleaseTerminalPointerLocked(true);
        g_termLaserHand      = -1;
        g_termHoverValid     = false;
        g_termLaserVisActive = false;
        g_termLaserVisHand   = -1;
        g_termTouchActive    = false;
        g_termTouchClick     = false;
        g_termTouchPrevDown  = false;
        term_core::g_s26hsTouch = {};
    }

    if (pState != 0 && !(pState == 8 && g_worldCtrlAllowed.load(std::memory_order_acquire))) return;

    const float touchDist = 0.028f * scale;
    const float rearmDist = 0.065f * scale;

    // 1) Registered physical rocker/push buttons (Prop_Button / Prop_MovingButton -> VRROCKERY)
    // Snapshot touching candidates under g_stateMutex, then invoke SOMA's CanInteract/OnInteract
    // completely OUTSIDE the lock: AngelScript callbacks routinely emit VRROCKERY/VRTERM tokens
    // on the same thread, which would self-deadlock if g_stateMutex were still held.
    struct RockerCandidate {
        int   idx;
        int   hand;
        void* owner;
        void* mainWrap;
        float center[3];
    };
    RockerCandidate cands[16]{};
    int candCount = 0;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        for (int i = 0; i < g_rockerCount; ++i) {
            RockerEntry& r = g_rockers[i];
            if (!r.used || !r.active || !r.owner || !r.mainWrap || !r.mainRaw) continue;
            // Validate live entity active flag and wrapper->raw back-pointer.
            if (*(const uint8_t*)((const uint8_t*)r.owner + boff::kEntActive) == 0) continue;
            if (RawFromWrapper(r.mainWrap) != r.mainRaw) { r.used = false; continue; }

            if (r.blocked) {
                bool allClear = true;
                for (int h = 0; h < 2; ++h) {
                    if (!hands[h].valid) continue;
                    float dTip  = DistPointToBodyAABB(r.mainRaw, hands[h].tipPos, nullptr);
                    float dPalm = DistPointToBodyAABB(r.mainRaw, hands[h].palmPos, nullptr);
                    if (std::min(dTip, dPalm) < rearmDist) { allClear = false; break; }
                }
                if (allClear) { r.blocked = false; r.handMask = 0; }
                continue;
            }

            for (int h = 0; h < 2; ++h) {
                if (!hands[h].valid || hands[h].holding) continue;
                float center[3] = {};
                float dTip  = DistPointToBodyAABB(r.mainRaw, hands[h].tipPos, center);
                float dPalm = DistPointToBodyAABB(r.mainRaw, hands[h].palmPos, nullptr);
                if (std::min(dTip, dPalm) <= touchDist) {
                    if (candCount < 16) {
                        cands[candCount++] = { i, h, r.owner, r.mainWrap, { center[0], center[1], center[2] } };
                    }
                    break;
                }
            }
        }
    }

    for (int ci = 0; ci < candCount; ++ci) {
        const auto& c = cands[ci];
        if (p_EntInteractDis && p_EntInteractDis(c.owner)) continue;
        if (p_EntCanInteract && !p_EntCanInteract(c.owner, 0, c.mainWrap)) continue;
        {
            std::lock_guard<std::mutex> lk(g_stateMutex);
            if (c.idx < g_rockerCount && g_rockers[c.idx].used && g_rockers[c.idx].owner == c.owner) {
                if (g_rockers[c.idx].blocked) continue;
                g_rockers[c.idx].blocked  = true;
                g_rockers[c.idx].handMask = (1u << c.hand);
            } else {
                continue;
            }
        }
        if (p_EntOnInteract) {
            CowStr<4> empty("");
            bool ok = p_EntOnInteract(c.owner, 0, c.mainWrap, c.center, empty.stdStrPtr());
            if (ok && g_cb.pulseHaptic) g_cb.pulseHaptic(c.hand, 0.35f, 0.030f);
            if (g_log && g_rockerHitLogs < 16) {
                ++g_rockerHitLogs;
                const char* ename = *(const char* const*)((const uint8_t*)c.owner + boff::kEntName);
                g_log("VR rocker touch #%u: hand=%d prop='%s' ok=%d",
                      g_rockerHitLogs, c.hand, ename ? ename : "?", ok ? 1 : 0);
            }
        }
    }
}

bool HandleToken(void* script, const char* obj, const char* cls, const char* fn, bool* outResult) {
    (void)script;
    if (!obj || !outResult) return false;

    if (std::strcmp(obj, "VRHEIGHT") == 0) {
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VRINTRO") == 0) {
        if (fn && fn[0] == 'B') {
            if (!g_introActive) {
                g_introActive = true;
                if (g_cb.setFlatMode) g_cb.setFlatMode(true, "VRINTRO:Begin");
                if (g_log) g_log("VRINTRO: flat quad presentation active for intro slideshow");
            }
            *outResult = true;
            return true;
        }
        if (fn && fn[0] == 'E') {
            if (g_introActive) {
                g_introActive = false;
                g_handoffAfterMap = true;
                if (g_log) g_log("VRINTRO: ended; awaiting map enter for stereo VR handoff");
            }
            *outResult = true;
            return true;
        }
        *outResult = false;
        return true;
    }

    if (std::strcmp(obj, "VRFINALE") == 0) {
        if (fn && fn[0] == 'B') {
            if (!g_finaleActive) {
                g_finaleActive = true;
                if (g_cb.setFlatMode) g_cb.setFlatMode(true, "VRFINALE:Credits");
                if (g_log) g_log("VRFINALE: flat quad presentation active for end credits");
            }
            *outResult = true;
            return true;
        }
        if (fn && fn[0] == 'E') {
            if (g_finaleActive) {
                g_finaleActive = false;
                g_handoffAfterMap = true;
                if (g_log) g_log("VRFINALE: credits ended; awaiting ARK map enter");
            }
            *outResult = true;
            return true;
        }
        *outResult = false;
        return true;
    }

    if (std::strcmp(obj, "VRESCAPE") == 0) {
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VRAUX") == 0) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        if (fn && fn[0] == 'A')      { g_auxPhase = 1; g_auxPendingArea = nullptr; }
        else if (fn && fn[0] == 'P') { g_auxPhase = 2; }
        else if (fn && fn[0] == 'E') { g_auxPhase = 0; g_auxPendingArea = nullptr; }
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VRMECHPREP") == 0) {
        if (g_cb.releasePhysicsHold) g_cb.releasePhysicsHold();
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VRMECH") == 0) {
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VRROCKERY") == 0) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        if (fn && fn[0] == 'U') {
            uint32_t id = 0;
            if (ParseU32(cls, &id)) {
                int idx = FindRockerById(id);
                if (idx >= 0) g_rockers[idx] = {};
                *outResult = true;
            } else {
                *outResult = false;
            }
            return true;
        }
        if (g_mapTransitioning.load(std::memory_order_acquire)) { *outResult = false; return true; }
        if (fn && fn[0] == 'C') {
            g_rockerCapture = true;
            g_rockerMain = {};
            g_rockerMainValid = false;
            *outResult = true;
            return true;
        }
        if (fn && fn[0] == 'D') {
            g_rockerCapture = false;
            *outResult = g_rockerMainValid;
            return true;
        }
        const bool isPower = (fn && fn[0] == 'B');
        const bool isAct   = isPower || (fn && fn[0] == 'A');
        const bool isReg   = (fn && fn[0] == 'R');
        if (!isAct && !isReg) { *outResult = false; return true; }
        uint32_t id = 0;
        if (!ParseU32(cls, &id) || !g_rockerMainValid || !g_rockerMain.owner || !g_rockerMain.wrapper) {
            *outResult = false;
            return true;
        }
        int idx = FindRockerById(id);
        if (idx < 0) {
            for (int j = 0; j < 64; ++j) {
                if (!g_rockers[j].used) {
                    idx = j;
                    if (j >= g_rockerCount) g_rockerCount = j + 1;
                    break;
                }
            }
        }
        if (idx < 0) { *outResult = false; return true; }
        RockerEntry& r = g_rockers[idx];
        if (r.owner != g_rockerMain.owner) r = {};
        r.used      = true;
        r.uniqueId  = id;
        r.active    = isAct;
        r.frontAxis = isPower ? 1 : 2;
        r.owner     = g_rockerMain.owner;
        r.mainWrap  = g_rockerMain.wrapper;
        r.mainRaw   = g_rockerMain.rawNewton;
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VRHANDCONTACT") == 0) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        uint32_t id = 0;
        if (!ParseU32(cls, &id)) { *outResult = false; return true; }
        if (fn && fn[0] == 'U') {
            for (int i = 0; i < 32; ++i) {
                if (g_solidContacts[i].used && g_solidContacts[i].uniqueId == id) g_solidContacts[i] = {};
            }
            *outResult = true;
            return true;
        }
        if (fn && fn[0] == 'S' && g_rockerMainValid && g_rockerMain.owner && g_rockerMain.wrapper) {
            for (int i = 0; i < 32; ++i) {
                if (!g_solidContacts[i].used || g_solidContacts[i].uniqueId == id) {
                    g_solidContacts[i] = { true, id, g_rockerMain.owner, g_rockerMain.wrapper, g_rockerMain.rawNewton, false };
                    *outResult = true;
                    return true;
                }
            }
        }
        *outResult = false;
        return true;
    }

    if (std::strcmp(obj, "VRTERM") == 0) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        if (!fn || !fn[0]) { *outResult = false; return true; }
        if (fn[0] == 'L' || fn[0] == 'X') {
            ReleaseTerminalPointerLocked(false);
            ++g_termGeneration;
            g_termImGui = nullptr;
            g_guiOwnFrame = false;
            g_guiHavePos = false;
            g_guiQueue = {};
            term_core::g_s26hsTouch = {};
            g_termTouchActive = false;
            g_termTouchClick  = false;
            g_termTouchPrevDown = false;
            g_termEntryWaitRel[0] = g_termEntryWaitRel[1] = false;
            *outResult = true;
            return true;
        }
        if (fn[0] == 'B' || fn[0] == 'U') {
            term_core::H576BOTerminalSurface tmp{};
            if (!ParseTerminalSurfaceCSV(cls, &tmp)) {
                ReleaseTerminalPointerLocked(false);
                *outResult = false;
                return true;
            }
            if (fn[0] == 'U') {
                if (!g_termSurfaceValid.load(std::memory_order_acquire)) {
                    *outResult = true;
                    return true;
                }
                term_core::g_h576boTerminalSurface = tmp;
                *outResult = true;
                return true;
            }
            // 'B': bind new terminal screen; release any prior held pointer and require
            // a trigger release before the laser can fire its first click on this screen.
            if (g_termPointerDown) ReleaseTerminalPointerLocked(false);
            term_core::g_h576boTerminalSurface = tmp;
            ++g_termGeneration;
            for (auto& s : g_termSamples) s = {};
            g_termHaveLast        = false;
            g_termPointerHand     = -1;
            g_termPointerDown     = false;
            g_termLaserHand       = -1;
            g_termTouchPrevDown   = false;
            g_termEntryWaitRel[0] = true;
            g_termEntryWaitRel[1] = true;
            g_termSurfaceValid.store(true, std::memory_order_release);
            *outResult = true;
            return true;
        }
        *outResult = false;
        return true;
    }

    if (std::strcmp(obj, "VRGUI") == 0) {
        if (fn && fn[0] == 'E')      { g_guiCaptureMode = 0; *outResult = true; return true; }
        if (fn && fn[0] == 'C')      { g_guiCaptureMode = 1; *outResult = true; return true; }
        if (fn && fn[0] == 'R')      { g_guiCaptureMode = 2; *outResult = true; return true; }
        *outResult = false;
        return true;
    }

    if (std::strcmp(obj, "VRTPRES") == 0) {
        *outResult = g_termSurfaceValid.load(std::memory_order_acquire);
        return true;
    }

    if (std::strcmp(obj, "VRWCTRL") == 0) {
        g_worldCtrlAllowed.store(fn && fn[0] == 'Y', std::memory_order_release);
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VRKEYTERM") == 0) {
        g_keyTermAllowed.store(fn && fn[0] == 'Y', std::memory_order_release);
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VRPAD") == 0) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        if (!cls || !cls[0] || !fn || !fn[0]) { *outResult = false; return true; }
        if (fn[0] == 'B') {
            if (g_padActive && std::strcmp(g_padName, cls) != 0) { *outResult = false; return true; }
            std::strncpy(g_padName, cls, sizeof(g_padName) - 1);
            g_padName[sizeof(g_padName) - 1] = '\0';
            g_padActive = true;
            *outResult = true;
            return true;
        }
        if (!g_padActive || std::strcmp(g_padName, cls) != 0) { *outResult = false; return true; }
        if (fn[0] == 'L') { g_padActive = false; g_padName[0] = '\0'; *outResult = true; return true; }
        if (fn[0] == 'Q') { *outResult = g_padActive; return true; }
        *outResult = false;
        return true;
    }

    if (std::strcmp(obj, "VRREAD") == 0) {
        if (!fn || !fn[0]) { *outResult = false; return true; }
        if (fn[0] == 'B') { g_readCapture = true;  *outResult = true;  return true; }
        if (fn[0] == 'C') { g_readCapture = false; *outResult = true;  return true; }
        if (fn[0] == 'P') { g_readCapture = false; *outResult = true;  return true; }
        if (fn[0] == 'S' || std::strcmp(fn, "REMOTE") == 0) { *outResult = false; return true; }
        *outResult = false;
        return true;
    }

    if (std::strcmp(obj, "VRSOCKETHELD") == 0) {
        uint32_t id = 0;
        if (!ParseU32(cls, &id) || !g_cb.getHeldBody || !p_NewtonGetUserData) {
            *outResult = false;
            return true;
        }
        const bool isRel = (fn && fn[0] == 'R');
        for (int h = 0; h < 2; ++h) {
            const void* raw = g_cb.getHeldBody(h);
            if (!raw) continue;
            void* w = p_NewtonGetUserData(raw);
            if (!w) continue;
            if (*(const uint32_t*)((const uint8_t*)w + boff::kUniqueID) != id) continue;
            if (isRel) {
                if (g_cb.releaseBody) g_cb.releaseBody(raw);
                *outResult = true;
                return true;
            }
            *outResult = true;
            return true;
        }
        *outResult = false;
        return true;
    }

    if (std::strcmp(obj, "VRHEAL") == 0) {
        if (!fn || !fn[0]) { *outResult = false; return true; }
        if (fn[0] == 'E') { g_manualHeal = false; g_healCaptureScope = false; *outResult = true; return true; }
        if (fn[0] == 'D') { g_healCaptureScope = false; *outResult = true; return true; }
        if (fn[0] == 'C') {
            g_healCapturedBody = nullptr;
            g_healCaptureName[0] = '\0';
            if (!g_manualHeal && cls && cls[0]) {
                std::strncpy(g_healCaptureName, cls, sizeof(g_healCaptureName) - 1);
                g_healCaptureName[sizeof(g_healCaptureName) - 1] = '\0';
                g_healCaptureScope = true;
            }
            *outResult = true;
            return true;
        }
        if (fn[0] == 'B') { g_manualHeal = true; *outResult = true; return true; }
        if (g_manualHeal || g_mapTransitioning.load(std::memory_order_acquire) ||
            (g_cb.getPlayerState && g_cb.getPlayerState() != 0)) {
            *outResult = true;
            return true;
        }
        // Parse "x,y,z,stage[,ax,ay,az]" (matching source/s26n.c s26_heal_token)
        float v[7] = {};
        int n = 0;
        const char* p = fn;
        while (*p && n < 7) {
            char* end = nullptr;
            v[n] = std::strtof(p, &end);
            if (end == p || !std::isfinite(v[n])) break;
            ++n;
            p = end;
            if (*p == ',') ++p;
        }
        if (n != 4 && n != 7) { *outResult = true; return true; }
        const int stage = (int)v[3];
        if (stage < 0 || stage > 4) { *outResult = true; return true; }
        if (stage == 4 && (!cls || std::strcmp(cls, "Alpha") != 0)) { *outResult = true; return true; }
        const float scale = g_cb.getWorldScale ? g_cb.getWorldScale() : 1.0f;

        HandSample hs[2];
        { std::lock_guard<std::mutex> lk(g_stateMutex); hs[0] = g_lastHands[0]; hs[1] = g_lastHands[1]; }
        for (int h = 0; h < 2; ++h) {
            if (!hs[h].valid || hs[h].holding) continue;
            float hx = hs[h].palmPos[0] - v[0], hy = hs[h].palmPos[1] - v[1], hz = hs[h].palmPos[2] - v[2];
            if (hx*hx + hy*hy + hz*hz < (0.65f * scale) * (0.65f * scale) && g_cb.markHintNear) {
                const int hintId = (stage == 4) ? 11 : ((stage >= 2) ? 10 : 9);
                g_cb.markHintNear(hintId);
            }
            if (stage == 4 && h != 0) continue; // Site Alpha requires left hand
            const bool isFist = (hs[h].fistSum >= 2.6f) || (hs[h].grip > 0.55f);
            if (stage >= 2 && !isFist) continue;
            const float* contact = (stage >= 2 || hs[h].indexCurl > 0.45f) ? hs[h].palmPos : hs[h].tipPos;
            float dx = contact[0] - v[0], dy = contact[1] - v[1], dz = contact[2] - v[2];
            float d2 = dx*dx + dy*dy + dz*dz;
            bool reached = false;
            if (n == 7 && stage >= 2) {
                float axial = dx*v[4] + dy*v[5] + dz*v[6];
                float radial2 = std::max(0.0f, d2 - axial*axial);
                float width = (stage == 4 ? 0.12f : 0.065f) * scale;
                reached = (axial >= -0.14f * scale && axial <= 0.045f * scale && radial2 <= width*width);
            } else {
                float rad = (stage == 4 ? 0.085f : 0.075f) * scale;
                reached = (d2 <= rad * rad);
            }
            if (!reached) continue;
            if (g_cb.pulseHaptic) g_cb.pulseHaptic(h, 0.55f, 0.06f);
            if (stage == 4) {
                if (g_cb.runGlobalFunc) g_cb.runGlobalFunc("PlayerHandsHandler", "cScrPlayerHandsHandler", "HPL3VR_AlphaTouch");
            } else if (cls && cls[0] && g_cb.runGlobalFunc) {
                g_cb.runGlobalFunc(cls, "cScrPropEnergySource", "_Global_VRBeginHeal");
            }
            break;
        }
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VRPHONEX") == 0) {
        if (!fn || !fn[0]) { *outResult = false; return true; }
        if (fn[0] == 'R') {
            const void* phoneRaw = nullptr;
            HandSample rhs{};
            {
                std::lock_guard<std::mutex> lk(g_stateMutex);
                if (!g_phoneActive || !g_phoneRaw || !g_lastHands[1].valid) { *outResult = false; return true; }
                g_phoneLeaseFrames = 0;
                phoneRaw = g_phoneRaw;
                rhs = g_lastHands[1];
            }
            if (!g_cb.forceLatchBody) { *outResult = false; return true; }
            bool ok = g_cb.forceLatchBody(1, phoneRaw, rhs.palmPos, rhs.palmRotRM, "Phone");
            if (ok) {
                {
                    std::lock_guard<std::mutex> lk(g_stateMutex);
                    g_phoneRequest = false; g_phonePending = false;
                    g_phoneTapArmed[0] = g_phoneTapArmed[1] = false;
                }
                if (g_cb.pulseHaptic) g_cb.pulseHaptic(1, 0.45f, 0.04f);
            }
            *outResult = ok;
            return true;
        }
        std::lock_guard<std::mutex> lk(g_stateMutex);
        if (fn[0] == 'E') {
            g_phoneActive = g_phonePending = g_phoneRequest = g_phoneCapture = false;
            g_phoneAnswered = g_phoneGripArmed = false;
            g_phoneTap = 0; g_phoneRaw = nullptr; g_phoneWrapper = nullptr;
            *outResult = true; return true;
        }
        if (fn[0] == 'B') {
            g_phoneActive = true; g_phonePending = g_phoneRequest = g_phoneCapture = false;
            g_phoneAnswered = false; g_phoneTap = 0; g_phoneLeaseFrames = 0;
            *outResult = true; return true;
        }
        if (fn[0] == 'F') { g_phoneActive = true; g_phoneLeaseFrames = 0; *outResult = true; return true; }
        if (!g_phoneActive) { *outResult = false; return true; }
        g_phoneLeaseFrames = 0;
        if (fn[0] == 'P') {
            if (!g_phonePending) { g_phoneGripArmed = false; g_phonePulseTimer = 0.0f; }
            g_phonePending = true; g_phoneRaw = nullptr; g_phoneWrapper = nullptr;
            *outResult = true; return true;
        }
        if (fn[0] == 'V') { g_phonePending = false; g_phoneRequest = false; *outResult = true; return true; }
        if (fn[0] == 'C') { g_phoneCapture = true; g_phoneRaw = nullptr; g_phoneWrapper = nullptr; *outResult = true; return true; }
        if (fn[0] == 'D') { g_phoneCapture = false; *outResult = (g_phoneRaw != nullptr); return true; }
        if (fn[0] == 'G') { *outResult = g_phoneRequest; return true; }
        if (fn[0] == 'K') { g_phoneRequest = false; g_phoneGripArmed = false; *outResult = true; return true; }
        if (fn[0] == 'S') { g_phoneAnswered = true; g_phoneTap = 0; *outResult = true; return true; }
        if (fn[0] == 'A' || fn[0] == 'J') {
            int want = (fn[0] == 'A') ? 1 : 2;
            if (g_phoneTap == want) { g_phoneTap = 0; *outResult = true; }
            else *outResult = false;
            return true;
        }
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VRPHONEQ") == 0) {
        uint32_t id = 0;
        if (!ParseU32(cls, &id) || !g_cb.getHeldBody || !p_NewtonGetUserData) {
            *outResult = false; return true;
        }
        const bool checkNear = (fn && fn[0] == 'N');
        const float scale = g_cb.getWorldScale ? g_cb.getWorldScale() : 1.0f;
        for (int h = 0; h < 2; ++h) {
            const void* raw = g_cb.getHeldBody(h);
            if (!raw) continue;
            void* w = p_NewtonGetUserData(raw);
            if (!w || *(const uint32_t*)((const uint8_t*)w + boff::kUniqueID) != id) continue;
            if (!checkNear) { *outResult = true; return true; }
            std::lock_guard<std::mutex> lk(g_stateMutex);
            if (!g_lastHands[h].valid) continue;
            float dx = g_lastHands[h].palmPos[0] - g_lastHeadW[0];
            float dy = g_lastHands[h].palmPos[1] - g_lastHeadW[1];
            float dz = g_lastHands[h].palmPos[2] - g_lastHeadW[2];
            if (dx*dx + dy*dy + dz*dz <= (0.28f * scale)*(0.28f * scale) && std::fabs(dy) <= 0.22f * scale) {
                *outResult = true; return true;
            }
        }
        *outResult = false;
        return true;
    }

    return false;
}

bool HandleGuidePhoneToken(void* script, const char* fn) {
    if (!fn || !g_cb.setScriptReturnVec3) return false;
    std::lock_guard<std::mutex> lk(g_stateMutex);
    if (!g_phoneActive || !g_phonePending || !g_lastHands[1].valid) {
        g_phoneGuideMask = 0;
        return false;
    }
    if (std::strcmp(fn, "PHONE") == 0) {
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                g_phoneGuideRows[r][c] = g_lastHands[1].palmRotRM[r*3 + c];
        g_phoneGuideMask = 7u;
        g_cb.setScriptReturnVec3(script, g_lastHands[1].palmPos);
        return true;
    }
    int row = (std::strcmp(fn, "PHONE_ROW0") == 0) ? 0
            : (std::strcmp(fn, "PHONE_ROW1") == 0) ? 1
            : (std::strcmp(fn, "PHONE_ROW2") == 0) ? 2 : -1;
    if (row >= 0 && (g_phoneGuideMask & (1u << row))) {
        g_phoneGuideMask &= ~(1u << row);
        g_cb.setScriptReturnVec3(script, g_phoneGuideRows[row]);
        return true;
    }
    return false;
}

bool InstallHooks(const HostCallbacks& cb, LogFn logFn) {
    g_cb  = cb;
    g_log = logFn;

    p_EntOnInteract   = (PFN_EntOnInteract)dlsym(RTLD_DEFAULT, "_ZN10iLuxEntity10OnInteractEiPN3hpl12iPhysicsBodyERKNS0_8cVector3IfEERKSs");
    p_EntCanInteract  = (PFN_EntCanInteract)dlsym(RTLD_DEFAULT, "_ZN10iLuxEntity11CanInteractEiPN3hpl12iPhysicsBodyE");
    p_EntInteractDis  = (PFN_EntInteractDis)dlsym(RTLD_DEFAULT, "_ZN10iLuxEntity22GetInteractionDisabledEv");
    p_NewtonGetMatrix   = (PFN_NewtonGetMatrix)dlsym(RTLD_DEFAULT, "NewtonBodyGetMatrix");
    p_NewtonGetAABB     = (PFN_NewtonGetAABB)dlsym(RTLD_DEFAULT, "NewtonBodyGetAABB");
    p_NewtonGetUserData = (PFN_NewtonGetUserData)dlsym(RTLD_DEFAULT, "NewtonBodyGetUserData");

    bool okProp = PatchVtableSlot("_ZTV8cLuxProp", "_ZN8cLuxProp11GetMainBodyEv",
                                  (void*)d_PropGetMainBody, (void**)&o_PropGetMainBody);
    bool okArea = PatchVtableSlot("_ZTV8cLuxArea", "_ZN8cLuxArea11GetMainBodyEv",
                                  (void*)d_AreaGetMainBody, (void**)&o_AreaGetMainBody);

    void* symEnter   = dlsym(RTLD_DEFAULT, "_ZN7cLuxMap7OnEnterEbb");
    void* symDestroy = dlsym(RTLD_DEFAULT, "_ZN14cLuxMapHandler10DestroyMapEP7cLuxMapbb");
    bool okEnter   = symEnter   && hook::Install(symEnter,   (void*)d_MapOnEnter, (void**)&o_MapOnEnter);
    bool okDestroy = symDestroy && hook::Install(symDestroy, (void*)d_MapDestroy, (void**)&o_MapDestroy);

    if (g_log) {
        g_log("VR interact hooks: PropGetMainBody=%d AreaGetMainBody=%d MapOnEnter=%d MapDestroy=%d",
              okProp ? 1 : 0, okArea ? 1 : 0, okEnter ? 1 : 0, okDestroy ? 1 : 0);
    }
    return okProp && okArea && okEnter && okDestroy;
}

} // namespace vrinteract
