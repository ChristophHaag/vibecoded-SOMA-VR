#include "vr_interact.h"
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
using PFN_NewtonGetMatrix = void (*)(const void* body, float* mtx);
using PFN_NewtonGetAABB   = void (*)(const void* body, float* p0, float* p1);

static PFN_GetMainBody     o_PropGetMainBody  = nullptr;
static PFN_GetMainBody     o_AreaGetMainBody  = nullptr;
static PFN_MapOnEnter      o_MapOnEnter       = nullptr;
static PFN_MapDestroy      o_MapDestroy       = nullptr;
static PFN_EntOnInteract   p_EntOnInteract    = nullptr;
static PFN_EntCanInteract  p_EntCanInteract   = nullptr;
static PFN_EntInteractDis  p_EntInteractDis   = nullptr;
static PFN_NewtonGetMatrix p_NewtonGetMatrix  = nullptr;
static PFN_NewtonGetAABB   p_NewtonGetAABB    = nullptr;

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
    (void)headWorldPos;
    (void)dt;
    if (g_mapTransitioning.load(std::memory_order_acquire)) return;
    if (!g_cb.isGameplayVR || !g_cb.isGameplayVR()) return;
    if (g_cb.isPaused && g_cb.isPaused()) return;
    if (g_cb.isCutsceneHidden && g_cb.isCutsceneHidden()) return;
    if (g_cb.getPlayerState && g_cb.getPlayerState() != 0) return;

    const float scale = g_cb.getWorldScale ? g_cb.getWorldScale() : 1.0f;
    const float touchDist = 0.028f * scale;
    const float rearmDist = 0.065f * scale;

    std::lock_guard<std::mutex> lk(g_stateMutex);
    // 1) Registered physical rocker/push buttons (Prop_Button / Prop_MovingButton -> VRROCKERY)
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

        if (p_EntInteractDis && p_EntInteractDis(r.owner)) continue;
        for (int h = 0; h < 2; ++h) {
            if (!hands[h].valid || hands[h].holding) continue;
            float center[3] = {};
            float dTip  = DistPointToBodyAABB(r.mainRaw, hands[h].tipPos, center);
            float dPalm = DistPointToBodyAABB(r.mainRaw, hands[h].palmPos, nullptr);
            if (std::min(dTip, dPalm) <= touchDist) {
                if (p_EntCanInteract && !p_EntCanInteract(r.owner, 0, r.mainWrap)) continue;
                r.blocked = true;
                r.handMask = (1u << h);
                if (p_EntOnInteract) {
                    CowStr<4> empty("");
                    bool ok = p_EntOnInteract(r.owner, 0, r.mainWrap, center, empty.stdStrPtr());
                    if (ok && g_cb.pulseHaptic) g_cb.pulseHaptic(h, 0.35f, 0.030f);
                    if (g_log && g_rockerHitLogs < 16) {
                        ++g_rockerHitLogs;
                        const char* ename = *(const char* const*)((const uint8_t*)r.owner + boff::kEntName);
                        g_log("VR rocker touch #%u: hand=%d prop='%s' ok=%d",
                              g_rockerHitLogs, h, ename ? ename : "?", ok ? 1 : 0);
                    }
                }
                break;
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

    return false;
}

bool InstallHooks(const HostCallbacks& cb, LogFn logFn) {
    g_cb  = cb;
    g_log = logFn;

    p_EntOnInteract   = (PFN_EntOnInteract)dlsym(RTLD_DEFAULT, "_ZN10iLuxEntity10OnInteractEiPN3hpl12iPhysicsBodyERKNS0_8cVector3IfEERKSs");
    p_EntCanInteract  = (PFN_EntCanInteract)dlsym(RTLD_DEFAULT, "_ZN10iLuxEntity11CanInteractEiPN3hpl12iPhysicsBodyE");
    p_EntInteractDis  = (PFN_EntInteractDis)dlsym(RTLD_DEFAULT, "_ZN10iLuxEntity22GetInteractionDisabledEv");
    p_NewtonGetMatrix = (PFN_NewtonGetMatrix)dlsym(RTLD_DEFAULT, "NewtonBodyGetMatrix");
    p_NewtonGetAABB   = (PFN_NewtonGetAABB)dlsym(RTLD_DEFAULT, "NewtonBodyGetAABB");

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
