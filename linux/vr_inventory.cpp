#include "vr_inventory.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mutex>

namespace vrinv {

// Verified Linux Soma_NoSteam.bin.x86_64 offsets
namespace boff {
    constexpr ptrdiff_t kUserData   = 0x270;
    constexpr ptrdiff_t kNewtonBody = 0x290;
    constexpr ptrdiff_t kEntName    = 0x0b0;
} // namespace boff

using PFN_NewtonGetMatrix       = void (*)(const void* body, float* mtx);
using PFN_NewtonGetAABB         = void (*)(const void* body, float* p0, float* p1);
using PFN_NewtonSetVelocity     = void (*)(const void* body, const float* vel);
using PFN_NewtonSetOmega        = void (*)(const void* body, const float* omega);
using PFN_NewtonGetUserData     = void* (*)(const void* body);
using PFN_NewtonGetFirstContact = void* (*)(const void* body);
using PFN_NewtonGetNextContact  = void* (*)(const void* body, const void* contact);
using PFN_NewtonJointGetBody    = const void* (*)(const void* joint);

static PFN_NewtonGetMatrix       p_GetMatrix       = nullptr;
static PFN_NewtonGetAABB         p_GetAABB         = nullptr;
static PFN_NewtonSetVelocity     p_SetVelocity     = nullptr;
static PFN_NewtonSetOmega        p_SetOmega        = nullptr;
static PFN_NewtonGetUserData     p_GetUserData     = nullptr;
static PFN_NewtonGetFirstContact p_GetFirstContact = nullptr;
static PFN_NewtonGetNextContact  p_GetNextContact  = nullptr;
static PFN_NewtonJointGetBody    p_JointGetBody0   = nullptr;
static PFN_NewtonJointGetBody    p_JointGetBody1   = nullptr;

static HostCallbacks g_cb{};
static LogFn         g_log = nullptr;
static std::mutex    g_mu;

static bool CiEq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (std::tolower((unsigned char)*a) != std::tolower((unsigned char)*b)) return false;
        ++a; ++b;
    }
    return (*a == '\0' && *b == '\0');
}

static void CopyStr(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    std::snprintf(dst, cap, "%s", src);
}

// Omni-Tool state machine (matching source/s26n.c H576B_OMNI_*)
enum OmniState {
    kOmniFree     = 0,
    kOmniHolster  = 1,
    kOmniDrawing  = 2,
    kOmniHeld     = 3,
    kOmniLoose    = 4,
    kOmniInserted = 5,
};

static int         g_omniState = kOmniFree;
static char        g_omniName[192] = {};
static const void* g_omniRaw = nullptr;
static void*       g_omniWrap = nullptr;
static void*       g_omniOwner = nullptr;
static bool        g_omniBindScope = false;
static char        g_omniBindName[192] = {};
static bool        g_omniUpScope = false;
static const void* g_omniUpRaw = nullptr;
static void*       g_omniUpOwner = nullptr;
static uint32_t    g_omniStoreAcks = 0;

// Omni-Panel capture (VROMNIPANEL)
static bool        g_panelScope = false;
static char        g_panelName[192] = {};
static const void* g_panelRaw = nullptr;
static void*       g_panelOwner = nullptr;
static bool        g_panelCommitScope = false;
static bool        g_panelCommitAck = false;
static double      g_panelCooldownUntil = 0.0;

// Upgrade Chip capture (VROMNICHIP)
static bool        g_chipScope = false;
static char        g_chipName[192] = {};
static const void* g_chipRaw = nullptr;
static void*       g_chipOwner = nullptr;
static uint32_t    g_chipCommitSerial = 0;
static double      g_chipCooldownUntil = 0.0;

// Authored grip model capture (VRCOMFORT/GRIPMODEL)
static char        g_gripModelScope[96] = {};

// Key-item logical inventory table (matching source/s26n.c H576AAInvItem)
struct InvItem {
    bool        used   = false;
    bool        stowed = false;
    char        logical[96] = {};
    char        carrier[96] = {};
    const void* raw    = nullptr;
    void*       owner  = nullptr;
};
static InvItem     g_inv[32]{};
static char        g_selectedLogical[96] = {};
static const void* g_stowSelectBody = nullptr;
static bool        g_tracerNearReady = false;
static int         g_retrieveHandPending = -1;
static double      g_retrieveExpireSec = 0.0;

// Omni-Tool recall (matching source/omni_recall_gb.inc)
static std::atomic<uint32_t> g_recallEpoch{1};
static std::atomic<uint32_t> g_recallPending{0};
static std::atomic<uint32_t> g_recallResult{0}; // 0=idle, 1=pending, 2=done, 3=fail
static bool                  g_recallCommitting = false;
static bool                  g_recallBtnArmed = false;

// Shoulder gesture tracking (with Windows s26fw 120ms stow-release grace window)
static bool        g_prevInSlot[2] = {false, false};
static bool        g_prevGrip[2]   = {false, false};
static bool        g_prevGrab[2]   = {false, false};
static const void* g_stowReadyBody[2] = {nullptr, nullptr};
static int         g_stowReadySlot[2] = {-1, -1};
static double      g_stowReadyAt[2]   = {0.0, 0.0};
static double      g_lastBuzz[2]   = {0.0, 0.0};
static double g_lastActionSec = 0.0;
static float  g_lastHeadW[3]  = {};
static HandFrame g_lastHands[2]{};

static InvItem* FindInvLogical(const char* logical) {
    if (!logical || !logical[0]) return nullptr;
    for (auto& it : g_inv) {
        if (it.used && CiEq(it.logical, logical)) return &it;
    }
    return nullptr;
}

static InvItem* FindInvBody(const void* raw) {
    if (!raw) return nullptr;
    for (auto& it : g_inv) {
        if (it.used && it.raw == raw) return &it;
    }
    return nullptr;
}

static InvItem* RegisterInvItem(const char* logical, const char* carrier,
                                const void* raw, void* owner, bool stowed) {
    if (!logical || !logical[0]) return nullptr;
    InvItem* it = FindInvLogical(logical);
    if (!it) {
        for (auto& slot : g_inv) {
            if (!slot.used) { it = &slot; break; }
        }
    }
    if (!it) return nullptr;
    it->used   = true;
    it->stowed = stowed;
    CopyStr(it->logical, sizeof(it->logical), logical);
    if (carrier && carrier[0]) CopyStr(it->carrier, sizeof(it->carrier), carrier);
    else if (!it->carrier[0])  CopyStr(it->carrier, sizeof(it->carrier), logical);
    if (raw)   it->raw   = raw;
    if (owner) it->owner = owner;
    return it;
}

static void ForgetInvBody(const void* raw) {
    if (!raw) return;
    for (auto& it : g_inv) {
        if (it.used && it.raw == raw) it = {};
    }
}

static bool BodiesInContactOrNear(const void* a, const void* b, float nearMeters) {
    if (!a || !b || a == b) return false;
    if (p_GetFirstContact && p_GetNextContact && p_JointGetBody0 && p_JointGetBody1) {
        for (void* j = p_GetFirstContact(a); j; j = p_GetNextContact(a, j)) {
            const void* b0 = p_JointGetBody0(j);
            const void* b1 = p_JointGetBody1(j);
            const void* other = (b0 == a) ? b1 : ((b1 == a) ? b0 : nullptr);
            if (other == b) return true;
        }
    }
    if (nearMeters > 0.0f && p_GetAABB) {
        alignas(16) float a0[4] = {}, a1[4] = {}, b0[4] = {}, b1[4] = {};
        p_GetAABB(a, a0, a1);
        p_GetAABB(b, b0, b1);
        float dx = std::max({ 0.0f, b0[0] - a1[0], a0[0] - b1[0] });
        float dy = std::max({ 0.0f, b0[1] - a1[1], a0[1] - b1[1] });
        float dz = std::max({ 0.0f, b0[2] - a1[2], a0[2] - b1[2] });
        return (dx*dx + dy*dy + dz*dz) <= nearMeters * nearMeters;
    }
    return false;
}

static bool IsBodyHeldByAnyHand(const void* raw) {
    if (!raw || !g_cb.getHeldBody) return false;
    return g_cb.getHeldBody(0) == raw || g_cb.getHeldBody(1) == raw;
}

void Init(const HostCallbacks& cb, LogFn logFn) {
    g_cb  = cb;
    g_log = logFn;
    p_GetMatrix       = (PFN_NewtonGetMatrix)dlsym(RTLD_DEFAULT, "NewtonBodyGetMatrix");
    p_GetAABB         = (PFN_NewtonGetAABB)dlsym(RTLD_DEFAULT, "NewtonBodyGetAABB");
    p_SetVelocity     = (PFN_NewtonSetVelocity)dlsym(RTLD_DEFAULT, "NewtonBodySetVelocity");
    p_SetOmega        = (PFN_NewtonSetOmega)dlsym(RTLD_DEFAULT, "NewtonBodySetOmega");
    p_GetUserData     = (PFN_NewtonGetUserData)dlsym(RTLD_DEFAULT, "NewtonBodyGetUserData");
    p_GetFirstContact = (PFN_NewtonGetFirstContact)dlsym(RTLD_DEFAULT, "NewtonBodyGetFirstContactJoint");
    p_GetNextContact  = (PFN_NewtonGetNextContact)dlsym(RTLD_DEFAULT, "NewtonBodyGetNextContactJoint");
    p_JointGetBody0   = (PFN_NewtonJointGetBody)dlsym(RTLD_DEFAULT, "NewtonJointGetBody0");
    p_JointGetBody1   = (PFN_NewtonJointGetBody)dlsym(RTLD_DEFAULT, "NewtonJointGetBody1");
}

void ResetMapState(const char* reason) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_omniState = kOmniFree;
    g_omniName[0] = '\0';
    g_omniRaw = nullptr; g_omniWrap = nullptr; g_omniOwner = nullptr;
    g_omniBindScope = false; g_omniBindName[0] = '\0';
    g_omniUpScope = false; g_omniUpRaw = nullptr; g_omniUpOwner = nullptr;
    g_panelScope = false; g_panelName[0] = '\0'; g_panelRaw = nullptr; g_panelOwner = nullptr;
    g_chipScope = false; g_chipName[0] = '\0'; g_chipRaw = nullptr; g_chipOwner = nullptr;
    g_gripModelScope[0] = '\0';
    for (auto& it : g_inv) it = {};
    g_selectedLogical[0] = '\0';
    g_stowSelectBody = nullptr;
    g_tracerNearReady = false;
    g_retrieveHandPending = -1;
    g_recallEpoch.fetch_add(1, std::memory_order_acq_rel);
    g_recallPending.store(0, std::memory_order_release);
    g_recallResult.store(0, std::memory_order_release);
    if (g_cb.clearGripProfiles) g_cb.clearGripProfiles();
    if (g_log && reason) g_log("VR inventory: reset (%s)", reason);
}

void OnMainBodyCaptured(void* entity, void* bodyWrapper, const void* rawNewton) {
    if (!entity || !bodyWrapper || !rawNewton) return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_gripModelScope[0] && g_cb.registerGripProfile) {
        g_cb.registerGripProfile(rawNewton, entity, g_gripModelScope);
    }
    if (g_omniBindScope) {
        g_omniRaw   = rawNewton;
        g_omniWrap  = bodyWrapper;
        g_omniOwner = entity;
        if (g_omniBindName[0]) CopyStr(g_omniName, sizeof(g_omniName), g_omniBindName);
    }
    if (g_omniUpScope) {
        g_omniUpRaw   = rawNewton;
        g_omniUpOwner = entity;
    }
    if (g_panelScope) {
        g_panelRaw   = rawNewton;
        g_panelOwner = entity;
    }
    if (g_chipScope) {
        g_chipRaw   = rawNewton;
        g_chipOwner = entity;
    }
}

bool HasAnyHolsterItem() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_omniState == kOmniHolster || g_omniState == kOmniHeld) return true;
    for (const auto& it : g_inv) if (it.used) return true;
    return false;
}

bool IsOmniHeld() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_omniRaw && IsBodyHeldByAnyHand(g_omniRaw);
}

bool IsKeyItemHeld(const char* logical) {
    std::lock_guard<std::mutex> lk(g_mu);
    InvItem* it = FindInvLogical(logical);
    return it && !it->stowed && it->raw && IsBodyHeldByAnyHand(it->raw);
}

bool Tick(const HandFrame hands[2], const float headLocalPos[3], float torsoYaw,
          const float headWorldPos[3], bool recallButtonDown, double nowSec) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_lastHands[0] = hands[0];
        g_lastHands[1] = hands[1];
        if (headWorldPos) {
            g_lastHeadW[0] = headWorldPos[0];
            g_lastHeadW[1] = headWorldPos[1];
            g_lastHeadW[2] = headWorldPos[2];
        }
    }

    const bool gameplay = g_cb.isGameplayVR && g_cb.isGameplayVR() &&
                          !(g_cb.isPaused && g_cb.isPaused()) &&
                          !(g_cb.isCutsceneHidden && g_cb.isCutsceneHidden());
    if (!gameplay) {
        g_recallBtnArmed = false;
        return false;
    }

    const int pState = g_cb.getPlayerState ? g_cb.getPlayerState() : 0;
    const float scale = g_cb.getWorldScale ? g_cb.getWorldScale() : 1.0f;

    // 1) Remapped Recall Omni-Tool button edge (role 6)
    if (!recallButtonDown) {
        g_recallBtnArmed = true;
    } else if (g_recallBtnArmed) {
        g_recallBtnArmed = false;
        g_recallResult.store(1u, std::memory_order_release);
        g_recallPending.store(g_recallEpoch.load(std::memory_order_acquire), std::memory_order_release);
    }

    // 2) Execute pending Omni-Tool recall on the game thread (source/omni_recall_gb.inc)
    if (uint32_t pendEpoch = g_recallPending.exchange(0u, std::memory_order_acq_rel)) {
        const bool canRecall = (pendEpoch == g_recallEpoch.load(std::memory_order_acquire)) &&
                               (pState == 0) &&
                               (g_omniState == kOmniLoose) &&
                               (g_omniName[0] != '\0') &&
                               (!g_cb.getHeldBody || (!g_cb.getHeldBody(0) && !g_cb.getHeldBody(1)));
        if (canRecall && g_cb.runGlobalFunc) {
            uint32_t ackBefore = g_omniStoreAcks;
            g_recallCommitting = true;
            bool ok = g_cb.runGlobalFunc("PlayerToolHandler", "", "_Global_VRRecallOwnedOmni");
            g_recallCommitting = false;
            if (ok && g_omniStoreAcks != ackBefore) {
                g_recallResult.store(2u, std::memory_order_release);
                if (g_cb.pulseHaptic) g_cb.pulseHaptic(1, 0.45f, 0.04f);
                if (g_log) g_log("VR inventory: Omni-Tool recalled to right shoulder");
            } else {
                g_recallResult.store(3u, std::memory_order_release);
            }
        } else {
            g_recallResult.store(3u, std::memory_order_release);
        }
    }

    // Track Omni-Tool held vs loose transitions automatically from live vrphys state
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_omniRaw) {
            bool heldNow = IsBodyHeldByAnyHand(g_omniRaw);
            if (heldNow && (g_omniState == kOmniDrawing || g_omniState == kOmniLoose || g_omniState == kOmniHolster)) {
                g_omniState = kOmniHeld;
            } else if (!heldNow && g_omniState == kOmniHeld) {
                g_omniState = kOmniLoose;
            }
        }
    }

    // 3) Physical shoulder stow & retrieve (Right shoulder = Omni-Tool, Left shoulder = Key Items)
    bool consumedShoulder = false;
    if ((pState == 0 || pState == 1) && g_cb.inShoulderSlot && headLocalPos) {
        for (int h = 0; h < 2; ++h) {
            if (!hands[h].valid) {
                g_prevInSlot[h] = false; g_prevGrip[h] = false; g_prevGrab[h] = false;
                g_stowReadyBody[h] = nullptr; g_stowReadySlot[h] = -1;
                continue;
            }
            const bool gripNow  = (hands[h].grip > 0.55f);
            const bool gripRise = gripNow && !g_prevGrip[h];
            g_prevGrip[h] = gripNow;
            const bool grabNow  = gripNow || (hands[h].trigger > 0.35f);
            const bool grabFall = !grabNow && g_prevGrab[h];
            g_prevGrab[h] = grabNow;

            const void* heldBody = g_cb.getHeldBody ? g_cb.getHeldBody(h) : nullptr;
            bool isHoldingOmni = false;
            bool isHoldingKey  = false;
            bool hasStowedOmni = false;
            bool hasStowedKey  = false;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                isHoldingOmni = heldBody && (heldBody == g_omniRaw);
                isHoldingKey  = heldBody && (FindInvBody(heldBody) != nullptr);
                hasStowedOmni = (g_omniState == kOmniHolster) && (g_omniName[0] != '\0');
                for (const auto& it : g_inv) if (it.used && it.stowed) { hasStowedKey = true; break; }
            }

            // Use Windows wider s26fz_deposit_score when holding a stowable item,
            // and tighter s26fy_slot_score when reaching empty-handed to draw.
            const bool holdingStowable = isHoldingOmni || isHoldingKey;
            const bool inLeftSlot  = g_cb.inShoulderSlot(0, headLocalPos, torsoYaw, hands[h].localPos, scale, holdingStowable);
            const bool inRightSlot = g_cb.inShoulderSlot(1, headLocalPos, torsoYaw, hands[h].localPos, scale, holdingStowable);
            const int  slot = inRightSlot ? 1 : (inLeftSlot ? 0 : -1);

            // Track 120ms stow-ready grace window (matching source/shoulder_gestures_fw.inc s26fw_stow_update)
            if (isHoldingOmni && inRightSlot) {
                g_stowReadyBody[h] = heldBody;
                g_stowReadySlot[h] = 1;
                g_stowReadyAt[h]   = nowSec;
            } else if (isHoldingKey && inLeftSlot) {
                g_stowReadyBody[h] = heldBody;
                g_stowReadySlot[h] = 0;
                g_stowReadyAt[h]   = nowSec;
            } else if (!heldBody || g_stowReadyBody[h] != heldBody || (nowSec - g_stowReadyAt[h]) > 0.14) {
                if (!grabFall) {
                    g_stowReadyBody[h] = nullptr;
                    g_stowReadySlot[h] = -1;
                }
            }

            // Readiness buzz (7%) when eligible for stow or retrieve
            const bool readyStow = (slot == 1 && isHoldingOmni) || (slot == 0 && isHoldingKey);
            const bool readyDraw = (!heldBody) && ((slot == 1 && hasStowedOmni) || (slot == 0 && hasStowedKey));
            if ((readyStow || readyDraw) && (!g_prevInSlot[h] || (nowSec - g_lastBuzz[h]) > 0.14)) {
                if (g_cb.pulseHaptic) g_cb.pulseHaptic(h, 0.08f, 0.025f);
                g_lastBuzz[h] = nowSec;
            }
            g_prevInSlot[h] = (slot >= 0);

            if ((nowSec - g_lastActionSec) < 0.30) continue;

            // Stow on release inside shoulder slot (or within 140ms grace window after exiting)
            const bool stowGraceOk = g_stowReadyBody[h] && (nowSec - g_stowReadyAt[h]) <= 0.14;
            const bool stowOmniNow = grabFall && ((slot == 1 && isHoldingOmni) ||
                                                  (stowGraceOk && g_stowReadySlot[h] == 1 && g_stowReadyBody[h] == g_omniRaw));
            const bool stowKeyNow  = grabFall && ((slot == 0 && isHoldingKey) ||
                                                  (stowGraceOk && g_stowReadySlot[h] == 0 && FindInvBody(g_stowReadyBody[h]) != nullptr));

            if (stowOmniNow && g_cb.runGlobalFunc) {
                const void* bodyToStow = heldBody ? heldBody : g_stowReadyBody[h];
                g_stowReadyBody[h] = nullptr; g_stowReadySlot[h] = -1;
                if (bodyToStow && g_cb.releaseBody) g_cb.releaseBody(bodyToStow);
                if (g_cb.runGlobalFunc("PlayerToolHandler", "", "_Global_VROmniShoulderStoreOwned")) {
                    if (g_cb.pulseHaptic) g_cb.pulseHaptic(h, 0.45f, 0.040f);
                    if (g_log) g_log("VR inventory: stowed Omni-Tool '%s' into right shoulder (hand %d)", g_omniName, h);
                    g_lastActionSec = nowSec;
                    consumedShoulder = true;
                }
            } else if (stowKeyNow && g_cb.runGlobalFunc) {
                const void* bodyToStow = heldBody ? heldBody : g_stowReadyBody[h];
                g_stowReadyBody[h] = nullptr; g_stowReadySlot[h] = -1;
                g_stowSelectBody = bodyToStow;
                if (bodyToStow && g_cb.releaseBody) g_cb.releaseBody(bodyToStow);
                bool ok = g_cb.runGlobalFunc("PlayerToolHandler", "cScrPlayerToolHandler", "_Global_VRShoulderStoreTool");
                g_stowSelectBody = nullptr;
                if (ok) {
                    if (g_cb.pulseHaptic) g_cb.pulseHaptic(h, 0.45f, 0.040f);
                    if (g_log) g_log("VR inventory: stowed key item into left shoulder (hand %d)", h);
                    g_lastActionSec = nowSec;
                    consumedShoulder = true;
                }
            } else if (gripRise && !heldBody && slot == 1 && hasStowedOmni && g_cb.runGlobalFunc) {
                g_retrieveHandPending = h;
                g_retrieveExpireSec = nowSec + 0.5;
                if (g_cb.runGlobalFunc("PlayerToolHandler", "", "_Global_VROmniShoulderDrawOwned")) {
                    const void* omniBody = nullptr;
                    char omniNm[192] = {};
                    { std::lock_guard<std::mutex> lk(g_mu); omniBody = g_omniRaw; CopyStr(omniNm, sizeof(omniNm), g_omniName); }
                    if (omniBody && g_cb.forceLatchBody && !IsBodyHeldByAnyHand(omniBody)) {
                        g_cb.forceLatchBody(h, omniBody, hands[h].worldPos, hands[h].worldRotRM, omniNm[0] ? omniNm : "OmniTool");
                        if (g_cb.pulseHaptic) g_cb.pulseHaptic(h, 0.45f, 0.040f);
                    }
                    if (g_log) g_log("VR inventory: drew Omni-Tool '%s' from right shoulder (hand %d)", omniNm, h);
                    g_lastActionSec = nowSec;
                    consumedShoulder = true;
                }
            } else if (gripRise && !heldBody && slot == 0 && hasStowedKey && g_cb.runGlobalFunc) {
                g_retrieveHandPending = h;
                g_retrieveExpireSec = nowSec + 0.5;
                if (g_cb.runGlobalFunc("PlayerToolHandler", "cScrPlayerToolHandler", "_Global_VRShoulderRetrieve")) {
                    if (g_log) g_log("VR inventory: drew key item from left shoulder (hand %d)", h);
                    g_lastActionSec = nowSec;
                    consumedShoulder = true;
                }
            }
        }
    }

    if (g_retrieveHandPending >= 0 && nowSec > g_retrieveExpireSec) {
        g_retrieveHandPending = -1;
    }
    return consumedShoulder;
}

bool HandleToken(const char* obj, const char* cls, const char* fn, bool* outResult) {
    if (!obj || !outResult) return false;
    if (!cls) cls = "";
    if (!fn)  fn  = "";

    if (std::strcmp(obj, "VRCOMFORT") == 0 && std::strcmp(cls, "GRIPMODEL") == 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        if (std::strcmp(fn, "END") == 0 || !fn[0]) g_gripModelScope[0] = '\0';
        else CopyStr(g_gripModelScope, sizeof(g_gripModelScope), fn);
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VRGUIDE") == 0 && std::strcmp(fn, "HELD") == 0) {
        *outResult = IsKeyItemHeld(cls);
        return true;
    }

    if (std::strcmp(obj, "VROMNIMAP") == 0) {
        if (fn[0] == 'L') ResetMapState("VROMNIMAP:Leave");
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VROMNI") == 0) {
        const void* latchOmni = nullptr;
        char latchName[192] = {};
        int latchHand = -1;
        HandFrame latchHf{};
        {
            std::lock_guard<std::mutex> lk(g_mu);
            const char op = fn[0];
            if (cls[0] && (op == 'P' || op == 'I' || op == 'D' || op == 'G' || op == 'S' || op == 'H')) {
                CopyStr(g_omniName, sizeof(g_omniName), cls);
            }
            switch (op) {
                case 'P': g_omniState = kOmniHolster; break;
                case 'I':
                    g_omniState = kOmniInserted;
                    if (g_omniRaw && g_cb.releaseBody) g_cb.releaseBody(g_omniRaw);
                    g_omniRaw = nullptr; g_omniWrap = nullptr; g_omniOwner = nullptr;
                    break;
                case 'D': g_omniState = kOmniFree; break;
                case 'G':
                case 'R': {
                    g_omniState = kOmniDrawing;
                    if (g_omniRaw) {
                        int pick = -1;
                        if (op == 'R' && g_retrieveHandPending >= 0 && g_retrieveHandPending < 2 &&
                            g_lastHands[g_retrieveHandPending].valid) {
                            pick = g_retrieveHandPending;
                        } else if (g_lastHands[1].valid && (g_lastHands[1].trigger > 0.30f || g_lastHands[1].grip > 0.40f)) {
                            pick = 1;
                        } else if (g_lastHands[0].valid && (g_lastHands[0].trigger > 0.30f || g_lastHands[0].grip > 0.40f)) {
                            pick = 0;
                        } else if (g_lastHands[1].valid) {
                            pick = 1;
                        } else if (g_lastHands[0].valid) {
                            pick = 0;
                        }
                        if (pick >= 0) {
                            latchOmni = g_omniRaw;
                            CopyStr(latchName, sizeof(latchName), g_omniName[0] ? g_omniName : "OmniTool");
                            latchHand = pick;
                            latchHf = g_lastHands[pick];
                        }
                    }
                    break;
                }
                case 'S':
                    g_omniState = kOmniInserted;
                    g_omniRaw = nullptr; g_omniWrap = nullptr; g_omniOwner = nullptr;
                    break;
                case 'H': g_omniState = kOmniHolster; break;
                case 'F': g_omniState = kOmniFree; break;
                case 'Y':
                    ++g_omniStoreAcks;
                    g_omniState = kOmniHolster;
                    if (g_omniRaw && g_cb.releaseBody) g_cb.releaseBody(g_omniRaw);
                    g_omniRaw = nullptr; g_omniWrap = nullptr; g_omniOwner = nullptr;
                    break;
                case 'U': case 'C': case 'X': default: break;
            }
        }
        if (latchOmni && latchHand >= 0 && g_cb.forceLatchBody &&
            !IsBodyHeldByAnyHand(latchOmni)) {
            if (g_cb.forceLatchBody(latchHand, latchOmni, latchHf.worldPos, latchHf.worldRotRM, latchName)) {
                { std::lock_guard<std::mutex> lk(g_mu); g_omniState = kOmniHeld; }
                if (g_cb.pulseHaptic) g_cb.pulseHaptic(latchHand, 0.40f, 0.035f);
            }
        }
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VROMNIBIND") == 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        if (fn[0] == 'B') {
            g_omniBindScope = true;
            CopyStr(g_omniBindName, sizeof(g_omniBindName), cls);
        } else if (fn[0] == 'E') {
            g_omniBindScope = false;
            g_omniBindName[0] = '\0';
        }
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VROMNIUP") == 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        if (fn[0] == 'B') { g_omniUpScope = true; g_omniUpRaw = nullptr; g_omniUpOwner = nullptr; }
        else if (fn[0] == 'E') { g_omniUpScope = false; }
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VROMNIPRES") == 0 || std::strcmp(obj, "VROMNIBODY") == 0 ||
        std::strcmp(obj, "VROMNIRET") == 0 || std::strcmp(obj, "VROMNIDOCK") == 0 ||
        std::strcmp(obj, "VROMNIDELTA") == 0 || std::strcmp(obj, "VROMNITHETA") == 0) {
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VROMNIHELD") == 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        *outResult = (fn[0] == 'Q') && g_omniRaw && (g_omniState == kOmniHeld) &&
                     (!cls[0] || std::strcmp(cls, g_omniName) == 0) &&
                     IsBodyHeldByAnyHand(g_omniRaw);
        return true;
    }

    if (std::strcmp(obj, "VROMNISTOW") == 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        InvItem* it = FindInvLogical(cls);
        *outResult = (fn[0] == 'Q') && g_stowSelectBody && it && !it->stowed && (it->raw == g_stowSelectBody);
        return true;
    }

    if (std::strcmp(obj, "VRKEYHELD") == 0) {
        *outResult = IsKeyItemHeld(cls);
        return true;
    }

    if (std::strcmp(obj, "VROMNIRECALL") == 0) {
        if (std::strcmp(fn, "REQUEST") == 0) {
            g_recallResult.store(1u, std::memory_order_release);
            g_recallPending.store(g_recallEpoch.load(std::memory_order_acquire), std::memory_order_release);
            *outResult = true;
            return true;
        }
        if (std::strcmp(fn, "PENDING") == 0) { *outResult = g_recallPending.load(std::memory_order_acquire) != 0; return true; }
        if (std::strcmp(fn, "DONE") == 0)    { *outResult = g_recallResult.load(std::memory_order_acquire) == 2u; return true; }
        if (std::strcmp(fn, "FAIL") == 0)    { *outResult = g_recallResult.load(std::memory_order_acquire) == 3u; return true; }
        if (std::strcmp(fn, "COMMIT") == 0)  {
            *outResult = g_recallCommitting && (!cls[0] || std::strcmp(cls, g_omniName) == 0);
            return true;
        }
        *outResult = false;
        return true;
    }

    if (std::strcmp(obj, "VROMNIPANEL") == 0) {
        const char op = fn[0];
        if (op == 'A') { if (g_panelCommitScope) g_panelCommitAck = true; *outResult = true; return true; }
        if (op == 'B') {
            std::lock_guard<std::mutex> lk(g_mu);
            g_panelScope = true; CopyStr(g_panelName, sizeof(g_panelName), cls);
            g_panelRaw = nullptr; g_panelOwner = nullptr;
            *outResult = true; return true;
        }
        if (op == 'E') {
            std::lock_guard<std::mutex> lk(g_mu);
            g_panelScope = false; g_panelName[0] = '\0';
            *outResult = true; return true;
        }
        if (op == 'Q' || op == 'N') {
            const void* omniRaw = nullptr;
            const void* panelRaw = nullptr;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                if (g_omniState == kOmniHeld && g_omniRaw && g_panelRaw && CiEq(cls, g_panelName)) {
                    omniRaw = g_omniRaw;
                    panelRaw = g_panelRaw;
                }
            }
            const float nearM = (op == 'N' && CiEq(cls, "LiftExitPanel")) ? 0.08f : 0.03f;
            if (omniRaw && panelRaw && IsBodyHeldByAnyHand(omniRaw) &&
                BodiesInContactOrNear(omniRaw, panelRaw, nearM) && g_cb.runGlobalFunc) {
                g_panelCommitAck = false;
                g_panelCommitScope = true;
                g_cb.runGlobalFunc("PlayerToolHandler", "cScrPlayerToolHandler", "_Global_VRPhysicalOmniCommitPanel");
                g_panelCommitScope = false;
                if (g_panelCommitAck && g_cb.pulseHaptic) {
                    for (int h = 0; h < 2; ++h)
                        if (g_cb.getHeldBody && g_cb.getHeldBody(h) == omniRaw) g_cb.pulseHaptic(h, 0.55f, 0.05f);
                }
            }
            *outResult = true;
            return true;
        }
        *outResult = false;
        return true;
    }

    if (std::strcmp(obj, "VROMNITECH") == 0) {
        if (fn[0] == 'X' && g_omniRaw && IsBodyHeldByAnyHand(g_omniRaw) && g_cb.runGlobalFunc) {
            g_cb.runGlobalFunc("PlayerToolHandler", "cScrPlayerToolHandler", "_Global_VRPhysicalOmniUseAuthoredInsert");
        }
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VROMNICHIP") == 0) {
        const char op = fn[0];
        if (op == 'B') {
            std::lock_guard<std::mutex> lk(g_mu);
            g_chipScope = true; CopyStr(g_chipName, sizeof(g_chipName), cls);
            g_chipRaw = nullptr; g_chipOwner = nullptr;
            *outResult = true; return true;
        }
        if (op == 'E') {
            std::lock_guard<std::mutex> lk(g_mu);
            g_chipScope = false;
            *outResult = true; return true;
        }
        if (op == 'I' || op == 'P') {
            const void* latchChip = nullptr;
            char latchName[96] = {};
            int latchHand = -1;
            HandFrame latchHf{};
            {
                std::lock_guard<std::mutex> lk(g_mu);
                if (g_chipRaw && g_chipOwner && CiEq(cls, g_chipName)) {
                    const char* logical = cls;
                    if (CiEq(cls, "securitychip_broken_1") || CiEq(cls, "securitychip_broken_2") ||
                        CiEq(cls, "securitychip_broken_3") || CiEq(cls, "securitychip_broken_4")) {
                        logical = "ConfigChipTool";
                    }
                    RegisterInvItem(logical, cls, g_chipRaw, g_chipOwner, false);
                    // Latch into hand on interactive pickup/regrab (only when Trigger or Grip is
                    // actively held, so background save/map bootstrap never hijacks an empty hand).
                    int pick = -1;
                    if (g_lastHands[1].valid && (g_lastHands[1].trigger > 0.30f || g_lastHands[1].grip > 0.40f)) pick = 1;
                    else if (g_lastHands[0].valid && (g_lastHands[0].trigger > 0.30f || g_lastHands[0].grip > 0.40f)) pick = 0;
                    if (pick >= 0) {
                        latchChip = g_chipRaw;
                        CopyStr(latchName, sizeof(latchName), cls);
                        latchHand = pick;
                        latchHf = g_lastHands[pick];
                    }
                }
            }
            if (latchChip && latchHand >= 0 && g_cb.forceLatchBody &&
                !IsBodyHeldByAnyHand(latchChip)) {
                if (g_cb.forceLatchBody(latchHand, latchChip, latchHf.worldPos, latchHf.worldRotRM, latchName)) {
                    if (g_cb.pulseHaptic) g_cb.pulseHaptic(latchHand, 0.40f, 0.035f);
                }
            }
            *outResult = true; return true;
        }
        if (op == 'C' || op == 'D') {
            const void* raw = nullptr;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                if (g_chipRaw && CiEq(cls, g_chipName)) raw = g_chipRaw;
                ++g_chipCommitSerial;
                ForgetInvBody(raw);
            }
            if (raw) {
                if (g_cb.releaseBody) g_cb.releaseBody(raw);
                alignas(16) float z[4] = {0,0,0,0};
                if (p_SetVelocity) p_SetVelocity(raw, z);
                if (p_SetOmega)    p_SetOmega(raw, z);
            }
            *outResult = true; return true;
        }
        if (op == 'X' || op == 'Y' || op == 'Z' || op == 'Q') {
            const void* chipRaw = nullptr;
            const void* omniTarget = nullptr;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                if (g_chipRaw && CiEq(cls, g_chipName)) chipRaw = g_chipRaw;
                omniTarget = g_omniUpRaw;
                if (op == 'Z' && chipRaw && g_chipOwner) {
                    RegisterInvItem("ConfigChipTool", cls, chipRaw, g_chipOwner, false);
                }
            }
            bool trigger = (chipRaw && IsBodyHeldByAnyHand(chipRaw) && g_omniState == kOmniInserted && omniTarget);
            if (trigger && op == 'Q') {
                trigger = BodiesInContactOrNear(chipRaw, omniTarget, 0.04f);
            }
            if (trigger && g_cb.runGlobalFunc) {
                g_cb.runGlobalFunc("PlayerToolHandler", "cScrPlayerToolHandler", "_Global_VRPhysicalUpgradeChipCommit");
            }
            *outResult = true; return true;
        }
        *outResult = true;
        return true;
    }

    if (std::strcmp(obj, "VROMNIINV") == 0) {
        const char op = fn[0];
        if (op == 'A') {
            std::lock_guard<std::mutex> lk(g_mu);
            RegisterInvItem(cls, cls, nullptr, nullptr, true);
            *outResult = true; return true;
        }
        if (op == 'B') {
            std::lock_guard<std::mutex> lk(g_mu);
            InvItem* it = FindInvLogical(cls);
            if (it && it->stowed) { CopyStr(g_selectedLogical, sizeof(g_selectedLogical), cls); *outResult = true; }
            else *outResult = false;
            return true;
        }
        if (op == 'S') {
            std::lock_guard<std::mutex> lk(g_mu);
            InvItem* it = FindInvLogical(cls);
            if (it) { it->stowed = true; *outResult = true; }
            else *outResult = false;
            return true;
        }
        if (op == 'R') {
            const void* raw = nullptr;
            char logicalCopy[96] = {};
            {
                std::lock_guard<std::mutex> lk(g_mu);
                if (g_chipRaw && g_chipOwner && g_chipName[0]) {
                    InvItem* it = RegisterInvItem(cls, g_chipName, g_chipRaw, g_chipOwner, false);
                    if (it) { raw = it->raw; CopyStr(logicalCopy, sizeof(logicalCopy), it->logical); }
                }
            }
            if (raw && g_cb.runGlobalFunc) {
                g_cb.runGlobalFunc("PlayerToolHandler", "cScrPlayerToolHandler", "_Global_VRShoulderRetrieveBodyAccepted");
                int h = (g_retrieveHandPending >= 0 && g_retrieveHandPending < 2) ? g_retrieveHandPending : 0;
                g_retrieveHandPending = -1;
                HandFrame hf;
                { std::lock_guard<std::mutex> lk(g_mu); hf = g_lastHands[h]; }
                if (hf.valid && g_cb.forceLatchBody) {
                    g_cb.forceLatchBody(h, raw, hf.worldPos, hf.worldRotRM, logicalCopy);
                    if (g_cb.pulseHaptic) g_cb.pulseHaptic(h, 0.40f, 0.035f);
                }
                *outResult = true;
                return true;
            }
            *outResult = false;
            return true;
        }
        if (op == 'K' || op == 'D') {
            if (!CiEq(cls, "Tracer_Fluid")) { *outResult = true; return true; }
            const void* raw = nullptr;
            { std::lock_guard<std::mutex> lk(g_mu); InvItem* it = FindInvLogical(cls); if (it && !it->stowed) raw = it->raw; }
            if (!raw || !IsBodyHeldByAnyHand(raw)) { g_tracerNearReady = false; *outResult = true; return true; }
            if (g_cb.markHintNear) g_cb.markHintNear(16);
            if (op == 'K') {
                if (g_cb.runGlobalFunc) g_cb.runGlobalFunc("PlayerToolHandler", "cScrPlayerToolHandler", "_Global_VRTracerCapAuthorize");
                *outResult = true; return true;
            }
            if (p_GetMatrix) {
                float bm[16]; p_GetMatrix(raw, bm);
                float head[3];
                { std::lock_guard<std::mutex> lk(g_mu); std::memcpy(head, g_lastHeadW, sizeof(head)); }
                const float scale = g_cb.getWorldScale ? g_cb.getWorldScale() : 1.0f;
                float bx = bm[12] - head[0], by = bm[13] - head[1], bz = bm[14] - head[2];
                float body2 = bx*bx + by*by + bz*bz;
                float nx = bx + bm[4]*0.1234528f, ny = by + bm[5]*0.1234528f, nz = bz + bm[6]*0.1234528f;
                float neck2 = nx*nx + ny*ny + nz*nz;
                float nr = (g_tracerNearReady ? 0.34f : 0.28f) * scale;
                float br = (g_tracerNearReady ? 0.28f : 0.22f) * scale;
                if (neck2 <= nr*nr || body2 <= br*br) {
                    if (!g_tracerNearReady && g_cb.pulseHaptic) {
                        for (int h = 0; h < 2; ++h)
                            if (g_cb.getHeldBody && g_cb.getHeldBody(h) == raw) g_cb.pulseHaptic(h, 0.25f, 0.03f);
                    }
                    g_tracerNearReady = true;
                    if (g_cb.runGlobalFunc) g_cb.runGlobalFunc("PlayerToolHandler", "cScrPlayerToolHandler", "_Global_VRTracerNearFace");
                } else {
                    g_tracerNearReady = false;
                }
            }
            *outResult = true; return true;
        }
        if (op == 'T') {
            if (CiEq(cls, "StunRod") && IsKeyItemHeld(cls) && g_cb.runGlobalFunc) {
                g_cb.runGlobalFunc("PlayerToolHandler", "cScrPlayerToolHandler", "_Global_VRBatonCommit");
            }
            *outResult = true; return true;
        }
        if (op == 'U') {
            if (IsKeyItemHeld(cls) && g_cb.runGlobalFunc) {
                g_cb.runGlobalFunc("PlayerToolHandler", "cScrPlayerToolHandler", "_Global_VRShoulderUseCommit");
            }
            *outResult = true; return true;
        }
        if (op == 'C') {
            const void* raw = nullptr;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                InvItem* it = FindInvLogical(cls);
                if (it) raw = it->raw;
                ForgetInvBody(raw);
            }
            if (raw) {
                if (g_cb.pulseHaptic) {
                    for (int h = 0; h < 2; ++h)
                        if (g_cb.getHeldBody && g_cb.getHeldBody(h) == raw) g_cb.pulseHaptic(h, 0.55f, 0.05f);
                }
                if (g_cb.releaseBody) g_cb.releaseBody(raw);
                alignas(16) float z[4] = {0,0,0,0};
                if (p_SetVelocity) p_SetVelocity(raw, z);
                if (p_SetOmega)    p_SetOmega(raw, z);
            }
            *outResult = true; return true;
        }
        *outResult = false;
        return true;
    }

    (void)g_panelCooldownUntil;
    (void)g_chipCooldownUntil;
    (void)g_chipCommitSerial;
    return false;
}

} // namespace vrinv
