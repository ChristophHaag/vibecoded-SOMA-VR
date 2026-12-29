#include "vr_physics.h"
#include "inline_hook.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <mutex>

// Direct reuse of Windows authored item grip table (source/authored_grips_el.inc)
// with zero modifications to the Windows source file.
namespace authored_grips {
using i32 = int32_t;
using u32 = uint32_t;
typedef struct {
    char  name[96];
    i32   hand, kind;
    float rotation[9], fraction[3], joint[5][4];
} S26EJGrip;

static int h576c_ci_streq(const char* a, const char* b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (std::tolower((unsigned char)*a) != std::tolower((unsigned char)*b)) return 0;
        ++a; ++b;
    }
    return (*a == '\0' && *b == '\0') ? 1 : 0;
}

#include "../source/authored_grips_el.inc"

static const S26EJGrip* FindAnyKind(int hand, const char* entityName) {
    if (!entityName || !entityName[0]) return nullptr;
    for (int kind = 0; kind < 3; ++kind) {
        if (const S26EJGrip* g = s26el_default_grip(hand, kind, entityName)) return g;
    }
    // Also match when SOMA appends numeric instance suffixes (e.g. "powerpack_1_2" or "Phone_1")
    for (u32 i = 0; i < sizeof(g_s26elDefaultGrips) / sizeof(g_s26elDefaultGrips[0]); ++i) {
        const S26EJGrip* e = &g_s26elDefaultGrips[i];
        if (e->hand != hand) continue;
        size_t nlen = std::strlen(e->name);
        if (nlen == 0 || std::strchr(e->name, '@')) continue;
        bool prefixMatch = true;
        for (size_t k = 0; k < nlen; ++k) {
            if (std::tolower((unsigned char)entityName[k]) != std::tolower((unsigned char)e->name[k])) {
                prefixMatch = false;
                break;
            }
        }
        if (prefixMatch && (entityName[nlen] == '\0' || entityName[nlen] == '_')) {
            return e;
        }
    }
    return nullptr;
}
} // namespace authored_grips

namespace vrphys {

using PFN_NewtonBodyAddForce      = void (*)(const void* body, const float* force);
using PFN_NewtonBodyAddTorque     = void (*)(const void* body, const float* torque);
using PFN_NewtonBodySetVelocity   = void (*)(const void* body, const float* vel);
using PFN_NewtonBodySetOmega      = void (*)(const void* body, const float* omega);
using PFN_NewtonBodyGetMatrix     = void (*)(const void* body, float* mtx);
using PFN_NewtonBodyGetMassMatrix = void (*)(const void* body, float* mass, float* ix, float* iy, float* iz);
using PFN_NewtonBodyGetAABB       = void (*)(const void* body, float* p0, float* p1);
using PFN_NewtonBodyGetFirstJoint = void* (*)(const void* body);
using PFN_NewtonBodyGetNextJoint  = void* (*)(const void* body, const void* joint);
using PFN_NewtonJointGetBody      = const void* (*)(const void* joint);
using PFN_NewtonBodySetMatrix     = void (*)(const void* body, const float* mtx);
using PFN_NewtonBodyGetUserData   = void* (*)(const void* body);
using PFN_NewtonTransformCb       = void (*)(const void* body, const float* mtx, int threadIdx);
using PFN_NewtonGetTransformCb    = PFN_NewtonTransformCb (*)(const void* body);
using PFN_HplBodySetGravity       = void (*)(void* bodyWrapper, bool active);
using PFN_HplBodySetCollideChar   = void (*)(void* bodyWrapper, bool active);

static PFN_NewtonBodyAddForce      o_AddForce      = nullptr;
static PFN_NewtonBodyAddTorque     o_AddTorque     = nullptr;
static PFN_NewtonBodySetVelocity   o_SetVelocity   = nullptr;
static PFN_NewtonBodySetOmega      p_SetOmega      = nullptr;
static PFN_NewtonBodyGetMatrix     p_GetMatrix     = nullptr;
static PFN_NewtonBodyGetMassMatrix p_GetMass       = nullptr;
static PFN_NewtonBodyGetAABB       p_GetAABB       = nullptr;
static PFN_NewtonBodyGetFirstJoint p_GetFirstJoint = nullptr;
static PFN_NewtonBodyGetNextJoint  p_GetNextJoint  = nullptr;
static PFN_NewtonJointGetBody      p_JointGetBody0 = nullptr;
static PFN_NewtonJointGetBody      p_JointGetBody1 = nullptr;
static PFN_NewtonBodySetMatrix     p_SetMatrix     = nullptr;
static PFN_NewtonBodyGetUserData   p_GetUserData   = nullptr;
static PFN_NewtonGetTransformCb    p_GetXformCb    = nullptr;
static PFN_HplBodySetGravity       p_SetGravity    = nullptr;
static PFN_HplBodySetCollideChar   p_SetCollideCh  = nullptr;

struct SavedBodyFlags {
    void* wrapper     = nullptr;
    bool  valid       = false;
    bool  gravity     = true;
    bool  collideChar = true;
};

static void SaveAndDisableHoldFlags(void* wrapper, SavedBodyFlags& out) {
    out = {};
    if (!wrapper) return;
    out.wrapper     = wrapper;
    out.gravity     = (*(const uint8_t*)((const uint8_t*)wrapper + 0x2ac)) != 0;
    out.collideChar = (*(const uint8_t*)((const uint8_t*)wrapper + 0x202)) != 0;
    out.valid       = true;
    if (p_SetGravity)   p_SetGravity(wrapper, false);
    if (p_SetCollideCh) p_SetCollideCh(wrapper, false);
}

static void RestoreHoldFlags(SavedBodyFlags& saved) {
    if (!saved.valid || !saved.wrapper) { saved = {}; return; }
    if (p_SetGravity)   p_SetGravity(saved.wrapper, saved.gravity);
    if (p_SetCollideCh) p_SetCollideCh(saved.wrapper, saved.collideChar);
    saved = {};
}

static LogFn g_log = nullptr;
static std::atomic<bool> g_enabled{false};
static std::atomic<bool> g_grabStateActive{false};
static std::atomic<bool> g_grabHeld{false};

struct Candidate {
    const void* body     = nullptr;
    double      heldSec  = 0.0;
    double      lastSeen = 0.0;
    float       horiz    = 0.0f;
    bool        seen     = false;
};

static std::mutex  g_candMutex;
static Candidate   g_cands[16];

static std::atomic<const void*> g_heldBody{nullptr};
static std::atomic<const void*> g_handBody[2] = {nullptr, nullptr};
static std::atomic<int>         g_heldSawForce{0};
static std::atomic<bool>        g_heldFromScript{false};
static SavedBodyFlags           g_heldSavedFlags{};
static SavedBodyFlags           g_handSavedFlags[2]{};
static bool   g_handForced[2] = {false, false};
static float  g_handRelRot[2][9] = { {1,0,0, 0,1,0, 0,0,1}, {1,0,0, 0,1,0, 0,0,1} };
static bool   g_handRelValid[2]  = {false, false};
static float  g_handPrevPos[2][3] = {};
static bool   g_handPrevValid[2] = {false, false};
static double g_handLatchTime[2] = {0.0, 0.0};
static const authored_grips::S26EJGrip* g_handGrip[2] = {nullptr, nullptr};

struct GripProfileEntry {
    const void* raw = nullptr;
    void*       owner = nullptr;
    char        profile[96] = {};
};
static std::mutex       g_gripProfMutex;
static GripProfileEntry g_gripProfiles[64]{};
static int              g_gripProfileCount = 0;

static const char* LookupGripProfile(const void* raw, const char* fallback) {
    if (!raw) return fallback;
    std::lock_guard<std::mutex> lk(g_gripProfMutex);
    for (int i = 0; i < g_gripProfileCount; ++i) {
        if (g_gripProfiles[i].raw == raw && g_gripProfiles[i].profile[0]) {
            return g_gripProfiles[i].profile;
        }
    }
    return fallback;
}
// Connected dynamic sibling bodies (loose multi-body props, e.g. crate+lid, no static world anchor).
static std::mutex               g_assemblyMutex;
static const void*              g_assemblyBodies[16] = {};
static int                      g_assemblyCount = 0;

static bool CollectLooseAssembly(const void* root, const void* out[16], int* outCount) {
    if (!root || !p_GetMass) return false;
    float m = 0, ix = 0, iy = 0, iz = 0;
    p_GetMass(root, &m, &ix, &iy, &iz);
    if (m <= 0.001f) return false;
    out[0] = root;
    int n = 1;
    if (!p_GetFirstJoint) { *outCount = n; return true; }
    void* fj = p_GetFirstJoint(root);
    if (!fj) { *outCount = n; return true; }
    if (!p_GetNextJoint || !p_JointGetBody0 || !p_JointGetBody1) return false;

    for (int qi = 0; qi < n; ++qi) {
        const void* cur = out[qi];
        for (void* j = p_GetFirstJoint(cur); j; j = p_GetNextJoint(cur, j)) {
            const void* b0 = p_JointGetBody0(j);
            const void* b1 = p_JointGetBody1(j);
            const void* other = (b0 == cur) ? b1 : b0;
            if (!other) return false; // anchored to static world (door/drawer/lever/wheel)
            float om = 0, oix = 0, oiy = 0, oiz = 0;
            p_GetMass(other, &om, &oix, &oiy, &oiz);
            if (om <= 0.001f) return false; // anchored to static body
            bool seen = false;
            for (int k = 0; k < n; ++k) if (out[k] == other) { seen = true; break; }
            if (!seen) {
                if (n >= 16) return false;
                out[n++] = other;
            }
        }
    }
    *outCount = n;
    return true;
}

static bool IsAssemblySibling(const void* body) {
    if (g_assemblyCount <= 1) return false;
    std::lock_guard<std::mutex> lk(g_assemblyMutex);
    for (int i = 1; i < g_assemblyCount; ++i) {
        if (g_assemblyBodies[i] == body) return true;
    }
    return false;
}
static double                   g_heldQuietSince = 0.0;
static float                    g_wantVel[3] = {0.0f, 0.0f, 0.0f};
static std::atomic<bool>        g_wantVelValid{false};

static bool   g_relRotValid = false;
static float  g_relRot[9] = {1,0,0, 0,1,0, 0,0,1}; // body orientation relative to hand at grab start
static bool   g_prevHandValid = false;
static float  g_prevHandPos[3] = {};
static double g_prevTickTime = 0.0;
static double g_latchTime = 0.0;
static float  g_heldRadius = 0.06f;

// Two-handed carry state (secondary hand joins primary hand on heavy/large objects)
static int    g_primaryHand = 1;
static bool   g_twoHandActive = false;
static float  g_twoHandMidOffset[3] = {};
static float  g_twoHandRelRot[9] = {1,0,0, 0,1,0, 0,0,1};

// Authored grip match (from source/authored_grips_el.inc)
static std::mutex g_focusNameMutex;
static char       g_focusedName[128] = {};
static const authored_grips::S26EJGrip* g_activeAuthoredGrip = nullptr;

static constexpr float  kMinHorizForce = 0.4f;  // N (mass-independent threshold)
static constexpr double kLatchSeconds  = 0.04;  // sustained horizontal drive before latching
static constexpr double kStaleSeconds  = 0.18;  // candidate expiry
static constexpr double kQuietSeconds  = 0.16;  // release if engine stops driving body

static double NowSec() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void NoteCandidate(const void* body, float horiz) {
    std::lock_guard<std::mutex> lk(g_candMutex);
    int empty = -1;
    for (int i = 0; i < 16; ++i) {
        if (g_cands[i].body == body) {
            g_cands[i].seen = true;
            if (horiz > g_cands[i].horiz) g_cands[i].horiz = horiz;
            return;
        }
        if (!g_cands[i].body && empty < 0) empty = i;
    }
    if (empty >= 0) {
        g_cands[empty] = { body, 0.0, 0.0, horiz, true };
    }
}

static void d_AddForce(const void* body, const float* f) {
    if (g_enabled.load(std::memory_order_acquire) &&
        g_grabStateActive.load(std::memory_order_acquire) &&
        body && f && p_GetMatrix && p_GetMass) {
        float horiz = std::sqrt(f[0] * f[0] + f[2] * f[2]);
        const void* held = g_heldBody.load(std::memory_order_acquire);

        if (!held && g_grabHeld.load(std::memory_order_relaxed) && horiz > kMinHorizForce) {
            // Allow single loose bodies AND loose multi-body assemblies (zero static-world anchors),
            // while never latching mechanically anchored joints (drawers, doors, levers, wheels).
            const void* tmp[16];
            int cnt = 0;
            if (CollectLooseAssembly(body, tmp, &cnt)) {
                NoteCandidate(body, horiz);
            }
        }
        if (body == held || body == g_handBody[0].load(std::memory_order_acquire) ||
            body == g_handBody[1].load(std::memory_order_acquire)) {
            if (body == held && horiz > kMinHorizForce) g_heldSawForce.store(1, std::memory_order_release);
            // Replace SOMA's camera-relative grab force with pure gravity so our 6DOF
            // hand velocity controller owns the object cleanly.
            float mass = 0.0f, ix = 0.0f, iy = 0.0f, iz = 0.0f;
            p_GetMass(body, &mass, &ix, &iy, &iz);
            alignas(16) float grav[4] = { 0.0f, -9.81f * mass, 0.0f, 0.0f };
            o_AddForce(body, grav);
            return;
        }
        if (held && IsAssemblySibling(body)) {
            // Neutralize gravity on connected dynamic siblings of a held multi-body assembly
            // (matching source/multibody_t.inc shared gravity support).
            return;
        }
    }
    o_AddForce(body, f);
}

static void d_AddTorque(const void* body, const float* t) {
    if (g_enabled.load(std::memory_order_acquire) && body &&
        (body == g_heldBody.load(std::memory_order_acquire) ||
         body == g_handBody[0].load(std::memory_order_acquire) ||
         body == g_handBody[1].load(std::memory_order_acquire))) {
        // Cancel SOMA's camera-relative grab alignment torque; wrist controls rotation.
        return;
    }
    o_AddTorque(body, t);
}

static void d_SetVelocity(const void* body, const float* v) {
    if (g_enabled.load(std::memory_order_acquire) && body &&
        body == g_heldBody.load(std::memory_order_acquire) &&
        g_wantVelValid.load(std::memory_order_acquire)) {
        alignas(16) float vel[4] = { g_wantVel[0], g_wantVel[1], g_wantVel[2], 0.0f };
        o_SetVelocity(body, vel);
        return;
    }
    o_SetVelocity(body, v);
}

// 3x3 row-major matrix helpers
static void Mul3x3(const float A[9], const float B[9], float C[9]) {
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            C[r * 3 + c] = A[r * 3 + 0] * B[0 * 3 + c]
                         + A[r * 3 + 1] * B[1 * 3 + c]
                         + A[r * 3 + 2] * B[2 * 3 + c];
}

static void Mul3x3ATB(const float A[9], const float B[9], float C[9]) {
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            C[r * 3 + c] = A[0 * 3 + r] * B[0 * 3 + c]
                         + A[1 * 3 + r] * B[1 * 3 + c]
                         + A[2 * 3 + r] * B[2 * 3 + c];
}

static void Mul3x3ABT(const float A[9], const float B[9], float C[9]) {
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            C[r * 3 + c] = A[r * 3 + 0] * B[c * 3 + 0]
                         + A[r * 3 + 1] * B[c * 3 + 1]
                         + A[r * 3 + 2] * B[c * 3 + 2];
}

bool InstallHooks(LogFn logFn) {
    g_log = logFn;
    auto resolve = [&](const char* name) -> void* {
        void* p = dlsym(RTLD_DEFAULT, name);
        if (!p && g_log) g_log("VR physics: symbol not found: %s", name);
        return p;
    };

    p_GetMatrix     = (PFN_NewtonBodyGetMatrix)resolve("NewtonBodyGetMatrix");
    p_GetMass       = (PFN_NewtonBodyGetMassMatrix)resolve("NewtonBodyGetMassMatrix");
    p_GetAABB       = (PFN_NewtonBodyGetAABB)resolve("NewtonBodyGetAABB");
    p_SetOmega      = (PFN_NewtonBodySetOmega)resolve("NewtonBodySetOmega");
    p_GetFirstJoint = (PFN_NewtonBodyGetFirstJoint)resolve("NewtonBodyGetFirstJoint");
    p_GetNextJoint  = (PFN_NewtonBodyGetNextJoint)resolve("NewtonBodyGetNextJoint");
    p_JointGetBody0 = (PFN_NewtonJointGetBody)resolve("NewtonJointGetBody0");
    p_JointGetBody1 = (PFN_NewtonJointGetBody)resolve("NewtonJointGetBody1");
    p_SetMatrix     = (PFN_NewtonBodySetMatrix)resolve("NewtonBodySetMatrix");
    p_GetUserData   = (PFN_NewtonBodyGetUserData)resolve("NewtonBodyGetUserData");
    p_GetXformCb    = (PFN_NewtonGetTransformCb)resolve("NewtonBodyGetTransformCallback");
    p_SetGravity    = (PFN_HplBodySetGravity)resolve("_ZN3hpl18cPhysicsBodyNewton10SetGravityEb");
    p_SetCollideCh  = (PFN_HplBodySetCollideChar)resolve("_ZN3hpl12iPhysicsBody19SetCollideCharacterEb");

    void* addF = resolve("NewtonBodyAddForce");
    void* addT = resolve("NewtonBodyAddTorque");
    void* setV = resolve("NewtonBodySetVelocity");

    if (!addF || !setV || !p_GetMatrix || !p_GetMass) {
        if (g_log) g_log("VR physics: missing required Newton symbols; 6DOF grabbing disabled");
        return false;
    }

    bool okF = hook::Install(addF, (void*)d_AddForce, (void**)&o_AddForce);
    bool okV = hook::Install(setV, (void*)d_SetVelocity, (void**)&o_SetVelocity);
    bool okT = addT ? hook::Install(addT, (void*)d_AddTorque, (void**)&o_AddTorque) : false;

    if (g_log) {
        g_log("VR physics: Newton hooks AddForce=%d SetVel=%d AddTorque=%d SetOmega=%d FirstJoint=%d",
              okF ? 1 : 0, okV ? 1 : 0, okT ? 1 : 0, p_SetOmega ? 1 : 0, p_GetFirstJoint ? 1 : 0);
    }
    return okF && okV;
}

void NoteFocusedEntityName(const char* name) {
    std::lock_guard<std::mutex> lk(g_focusNameMutex);
    if (name && name[0]) {
        std::strncpy(g_focusedName, name, sizeof(g_focusedName) - 1);
        g_focusedName[sizeof(g_focusedName) - 1] = '\0';
    } else {
        g_focusedName[0] = '\0';
    }
}

void RegisterGripProfile(const void* rawNewton, void* owner, const char* profile) {
    if (!rawNewton || !profile || !profile[0]) return;
    std::lock_guard<std::mutex> lk(g_gripProfMutex);
    int slot = -1;
    for (int i = 0; i < g_gripProfileCount; ++i) {
        if (g_gripProfiles[i].raw == rawNewton || (owner && g_gripProfiles[i].owner == owner)) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        if (g_gripProfileCount >= 64) return;
        slot = g_gripProfileCount++;
    }
    g_gripProfiles[slot].raw   = rawNewton;
    g_gripProfiles[slot].owner = owner;
    std::strncpy(g_gripProfiles[slot].profile, profile, sizeof(g_gripProfiles[slot].profile) - 1);
    g_gripProfiles[slot].profile[sizeof(g_gripProfiles[slot].profile) - 1] = '\0';
}

void ClearGripProfiles() {
    std::lock_guard<std::mutex> lk(g_gripProfMutex);
    g_gripProfileCount = 0;
}

void SetEnabled(bool enabled) {
    if (!enabled && g_enabled.load(std::memory_order_relaxed)) {
        g_heldBody.store(nullptr, std::memory_order_release);
        g_heldFromScript.store(false, std::memory_order_release);
        RestoreHoldFlags(g_heldSavedFlags);
        for (int h = 0; h < 2; ++h) {
            g_handBody[h].store(nullptr, std::memory_order_release);
            RestoreHoldFlags(g_handSavedFlags[h]);
            g_handForced[h] = false;
            g_handRelValid[h] = false;
            g_handPrevValid[h] = false;
            g_handGrip[h] = nullptr;
        }
        g_wantVelValid.store(false, std::memory_order_release);
        g_relRotValid = false;
        g_prevHandValid = false;
        g_twoHandActive = false;
        g_activeAuthoredGrip = nullptr;
        { std::lock_guard<std::mutex> lk(g_assemblyMutex); g_assemblyCount = 0; }
    }
    g_enabled.store(enabled, std::memory_order_release);
}

void SetGrabStateActive(bool active) {
    bool prev = g_grabStateActive.exchange(active, std::memory_order_acq_rel);
    if (prev && !active) {
        const void* held = g_heldBody.exchange(nullptr, std::memory_order_acq_rel);
        g_heldFromScript.store(false, std::memory_order_release);
        RestoreHoldFlags(g_heldSavedFlags);
        g_wantVelValid.store(false, std::memory_order_release);
        g_relRotValid = false;
        g_prevHandValid = false;
        g_twoHandActive = false;
        g_activeAuthoredGrip = nullptr;
        { std::lock_guard<std::mutex> lk(g_assemblyMutex); g_assemblyCount = 0; }
        if (held && g_log) g_log("VR physics: released held body %p (left Grab state)", held);
        std::lock_guard<std::mutex> lk(g_candMutex);
        for (int i = 0; i < 16; ++i) g_cands[i] = {};
    }
}

bool LatchGrabStateBody(void* bodyWrapper, const void* rawNewton,
                        const char* itemName, int preferredHand) {
    if (!g_enabled.load(std::memory_order_acquire) || !rawNewton || !p_GetMatrix || !p_GetMass) {
        return false;
    }
    const void* tmp[16];
    int cnt = 0;
    if (!CollectLooseAssembly(rawNewton, tmp, &cnt)) {
        return false;
    }
    if (!bodyWrapper && p_GetUserData) bodyWrapper = p_GetUserData(rawNewton);
    if (g_heldBody.load(std::memory_order_acquire) == rawNewton) {
        g_heldFromScript.store(true, std::memory_order_release);
        return true;
    }
    RestoreHoldFlags(g_heldSavedFlags);
    SaveAndDisableHoldFlags(bodyWrapper, g_heldSavedFlags);

    g_primaryHand = (preferredHand == 0 || preferredHand == 1) ? preferredHand : 1;
    g_twoHandActive = false;
    g_heldFromScript.store(true, std::memory_order_release);
    g_heldBody.store(rawNewton, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(g_assemblyMutex);
        for (int i = 0; i < cnt; ++i) g_assemblyBodies[i] = tmp[i];
        g_assemblyCount = cnt;
    }
    g_heldSawForce.store(1, std::memory_order_release);
    const double now = NowSec();
    g_heldQuietSince = now;
    g_latchTime = now;
    g_relRotValid = false;
    g_prevHandValid = false;

    char ename[128] = {};
    if (itemName && itemName[0]) {
        std::strncpy(ename, itemName, sizeof(ename) - 1);
    } else {
        std::lock_guard<std::mutex> lk(g_focusNameMutex);
        std::memcpy(ename, g_focusedName, sizeof(ename));
    }
    const char* profName = LookupGripProfile(rawNewton, ename);
    g_activeAuthoredGrip = authored_grips::FindAnyKind(g_primaryHand, profName);

    float mass = 0, ix = 0, iy = 0, iz = 0;
    p_GetMass(rawNewton, &mass, &ix, &iy, &iz);
    if (g_log) {
        g_log("VR physics: script-latched body %p (hand=%d %.2f kg, item='%s', authoredGrip=%s)",
              rawNewton, g_primaryHand, mass, ename,
              g_activeAuthoredGrip ? g_activeAuthoredGrip->name : "none");
    }
    return true;
}

// Build an orthonormal row-major 3x3 basis from two hands (X = primary->secondary axis,
// Y = blended hand up orthogonalized, Z = cross(X, Y)).
static bool BuildTwoHandBasis(const float p0[3], const float p1[3],
                              const float r0[9], const float r1[9],
                              float outRot[9]) {
    float ax[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
    float len = std::sqrt(ax[0]*ax[0] + ax[1]*ax[1] + ax[2]*ax[2]);
    if (len < 0.05f) return false;
    ax[0] /= len; ax[1] /= len; ax[2] /= len;

    // Average local up (column 1 of row-major r0, r1)
    float up[3] = { r0[1] + r1[1], r0[4] + r1[4], r0[7] + r1[7] };
    float d = up[0]*ax[0] + up[1]*ax[1] + up[2]*ax[2];
    up[0] -= d*ax[0]; up[1] -= d*ax[1]; up[2] -= d*ax[2];
    float ulen = std::sqrt(up[0]*up[0] + up[1]*up[1] + up[2]*up[2]);
    if (ulen < 1e-4f) { up[0] = 0.0f; up[1] = 1.0f; up[2] = 0.0f; ulen = 1.0f; }
    up[0] /= ulen; up[1] /= ulen; up[2] /= ulen;

    float az[3] = {
        ax[1]*up[2] - ax[2]*up[1],
        ax[2]*up[0] - ax[0]*up[2],
        ax[0]*up[1] - ax[1]*up[0]
    };
    outRot[0] = ax[0]; outRot[1] = up[0]; outRot[2] = az[0];
    outRot[3] = ax[1]; outRot[4] = up[1]; outRot[5] = az[1];
    outRot[6] = ax[2]; outRot[7] = up[2]; outRot[8] = az[2];
    return true;
}

int Tick(const bool handValid[2],
         const float handPos[2][3],
         const float handRotRM[2][9],
         const bool grabHeld[2]) {
    int latchedMask = 0;
    const bool anyGrab = grabHeld[0] || grabHeld[1];
    g_grabHeld.store(anyGrab, std::memory_order_relaxed);
    if (!g_enabled.load(std::memory_order_acquire) || !o_SetVelocity || !p_GetMatrix) return 0;

    const double now = NowSec();
    const void* held = g_heldBody.load(std::memory_order_acquire);

    // 1) Duration-based mass-independent latch from candidate pool
    if (!held) {
        const void* latchBody = nullptr;
        float latchHoriz = 0.0f;
        {
            std::lock_guard<std::mutex> lk(g_candMutex);
            int best = -1;
            for (int i = 0; i < 16; ++i) {
                Candidate& c = g_cands[i];
                if (!c.body) continue;
                if (c.seen) {
                    if (c.lastSeen > 0.0) {
                        double gap = std::min(now - c.lastSeen, kStaleSeconds);
                        c.heldSec += gap;
                    }
                    c.lastSeen = now;
                    if (c.heldSec >= kLatchSeconds &&
                        (best < 0 || c.heldSec > g_cands[best].heldSec)) {
                        best = i;
                    }
                } else if (c.lastSeen > 0.0 && (now - c.lastSeen) > kStaleSeconds) {
                    c = {};
                }
                c.seen = false;
            }
            if (best >= 0 && anyGrab) {
                latchBody  = g_cands[best].body;
                latchHoriz = g_cands[best].horiz;
                for (int i = 0; i < 16; ++i) g_cands[i] = {};
            }
        }
        if (latchBody) {
            g_primaryHand = (grabHeld[1] && handValid[1]) ? 1 : (handValid[0] ? 0 : 1);
            g_twoHandActive = false;
            g_heldBody.store(latchBody, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(g_assemblyMutex);
                if (!CollectLooseAssembly(latchBody, g_assemblyBodies, &g_assemblyCount)) g_assemblyCount = 0;
            }
            g_heldSawForce.store(1, std::memory_order_release);
            g_heldQuietSince = now;
            g_latchTime = now;
            g_relRotValid = false;
            g_prevHandValid = false;
            held = latchBody;
            latchedMask |= (1 << g_primaryHand);

            // Check shared authored grip catalog (source/authored_grips_el.inc) + VRCOMFORT/GRIPMODEL
            char ename[128] = {};
            {
                std::lock_guard<std::mutex> lk(g_focusNameMutex);
                std::memcpy(ename, g_focusedName, sizeof(ename));
            }
            const char* profName = LookupGripProfile(held, ename);
            g_activeAuthoredGrip = authored_grips::FindAnyKind(g_primaryHand, profName);

            float mass = 0, ix = 0, iy = 0, iz = 0;
            p_GetMass(held, &mass, &ix, &iy, &iz);
            if (g_log) {
                g_log("VR physics: latched body %p (hand=%d %.2f kg, %.1f N, item='%s', authoredGrip=%s)",
                      held, g_primaryHand, mass, latchHoriz, ename,
                      g_activeAuthoredGrip ? g_activeAuthoredGrip->name : "none");
            }
        }
    } else {
        std::lock_guard<std::mutex> lk(g_candMutex);
        for (int i = 0; i < 16; ++i) g_cands[i].seen = false;
    }

    // 2) Release check: when engine stops driving body (or all grab buttons released).
    // Bodies latched via PlayerState_Interact_Grab::SetupGrab stay held for the entire
    // Grab state lifetime because Windows PlayerState_Interact_Grab.hps omits AddForce in VR.
    if (held) {
        const bool fromScript = g_heldFromScript.load(std::memory_order_acquire);
        if (g_heldSawForce.exchange(0, std::memory_order_acq_rel) || fromScript) {
            g_heldQuietSince = now;
        }
        if (!anyGrab || (!fromScript && (now - g_heldQuietSince) > kQuietSeconds)) {
            if (g_log) g_log("VR physics: released held body %p", held);
            g_heldBody.store(nullptr, std::memory_order_release);
            g_heldFromScript.store(false, std::memory_order_release);
            RestoreHoldFlags(g_heldSavedFlags);
            g_wantVelValid.store(false, std::memory_order_release);
            g_relRotValid = false;
            g_prevHandValid = false;
            g_twoHandActive = false;
            g_activeAuthoredGrip = nullptr;
            { std::lock_guard<std::mutex> lk(g_assemblyMutex); g_assemblyCount = 0; }
            return latchedMask;
        }
    }

    // Drive any independently force-latched per-hand bodies (Omni-Tool, key items, phone)
    // alongside normal SOMA Grab state so left & right hands can carry separate items simultaneously!
    const float indepDt = std::max(1e-4f, std::min(0.1f, (g_prevTickTime > 0.0) ? (float)(now - g_prevTickTime) : (1.0f / 60.0f)));
    for (int h = 0; h < 2; ++h) {
        const void* hb = g_handBody[h].load(std::memory_order_acquire);
        if (!hb || hb == held) continue;
        if (!grabHeld[h] || !handValid[h]) {
            g_handBody[h].store(nullptr, std::memory_order_release);
            RestoreHoldFlags(g_handSavedFlags[h]);
            g_handForced[h] = false;
            g_handRelValid[h] = false;
            g_handPrevValid[h] = false;
            g_handGrip[h] = nullptr;
            continue;
        }
        float bm[16];
        p_GetMatrix(hb, bm);
        float bx = bm[12], by = bm[13], bz = bm[14];
        float bodyRot[9] = { bm[0], bm[4], bm[8], bm[1], bm[5], bm[9], bm[2], bm[6], bm[10] };
        float desiredRot[9];
        Mul3x3(handRotRM[h], g_handRelRot[h], desiredRot);

        float hvx = 0, hvy = 0, hvz = 0;
        if (g_handPrevValid[h]) {
            hvx = (handPos[h][0] - g_handPrevPos[h][0]) / indepDt;
            hvy = (handPos[h][1] - g_handPrevPos[h][1]) / indepDt;
            hvz = (handPos[h][2] - g_handPrevPos[h][2]) / indepDt;
        }
        g_handPrevPos[h][0] = handPos[h][0];
        g_handPrevPos[h][1] = handPos[h][1];
        g_handPrevPos[h][2] = handPos[h][2];
        g_handPrevValid[h] = true;

        float ramp = std::min(1.0f, std::max(0.25f, (float)((now - g_handLatchTime[h]) / 0.12)));
        float vx = (handPos[h][0] - bx) * (12.0f * ramp) + hvx;
        float vy = (handPos[h][1] - by) * (12.0f * ramp) + hvy;
        float vz = (handPos[h][2] - bz) * (12.0f * ramp) + hvz;
        float sp = std::sqrt(vx*vx + vy*vy + vz*vz);
        if (sp > 14.0f) { float s = 14.0f / sp; vx *= s; vy *= s; vz *= s; }
        alignas(16) float vel[4] = { vx, vy, vz, 0.0f };
        o_SetVelocity(hb, vel);
        if (p_SetOmega) {
            float errRot[9];
            Mul3x3ABT(desiredRot, bodyRot, errRot);
            float wx = 0.5f * (errRot[7] - errRot[5]) * (12.0f * ramp);
            float wy = 0.5f * (errRot[2] - errRot[6]) * (12.0f * ramp);
            float wz = 0.5f * (errRot[3] - errRot[1]) * (12.0f * ramp);
            float om = std::sqrt(wx*wx + wy*wy + wz*wz);
            if (om > 12.0f) { float s = 12.0f / om; wx *= s; wy *= s; wz *= s; }
            alignas(16) float omega[4] = { wx, wy, wz, 0.0f };
            p_SetOmega(hb, omega);
        }
    }

    const int pri = g_primaryHand;
    const int sec = 1 - pri;
    if (!held || !handValid[pri]) {
        g_prevTickTime = now;
        return latchedMask;
    }

    // 3) Read held body's current 4x4 column-major Newton matrix
    float bm[16];
    p_GetMatrix(held, bm);
    float bx = bm[12], by = bm[13], bz = bm[14];
    float bodyRot[9] = {
        bm[0], bm[4], bm[8],
        bm[1], bm[5], bm[9],
        bm[2], bm[6], bm[10]
    };

    if (!g_relRotValid) {
        if (g_activeAuthoredGrip) {
            std::memcpy(g_relRot, g_activeAuthoredGrip->rotation, sizeof(g_relRot));
        } else {
            Mul3x3ATB(handRotRM[pri], bodyRot, g_relRot);
        }
        g_relRotValid = true;
    }

    // Secondary hand joins for two-handed carry/stabilization when gripping near held body
    bool wantTwoHand = handValid[sec] && grabHeld[sec];
    if (wantTwoHand && !g_twoHandActive) {
        float dx = handPos[sec][0] - bx, dy = handPos[sec][1] - by, dz = handPos[sec][2] - bz;
        if (dx*dx + dy*dy + dz*dz < 0.45f * 0.45f) {
            float twoBasis[9];
            if (BuildTwoHandBasis(handPos[pri], handPos[sec], handRotRM[pri], handRotRM[sec], twoBasis)) {
                float mid[3] = {
                    0.5f * (handPos[pri][0] + handPos[sec][0]),
                    0.5f * (handPos[pri][1] + handPos[sec][1]),
                    0.5f * (handPos[pri][2] + handPos[sec][2])
                };
                g_twoHandMidOffset[0] = bx - mid[0];
                g_twoHandMidOffset[1] = by - mid[1];
                g_twoHandMidOffset[2] = bz - mid[2];
                Mul3x3ATB(twoBasis, bodyRot, g_twoHandRelRot);
                g_twoHandActive = true;
                latchedMask |= (1 << sec);
                if (g_log) g_log("VR physics: secondary hand %d joined two-hand carry", sec);
            }
        }
    } else if (!wantTwoHand && g_twoHandActive) {
        g_twoHandActive = false;
        Mul3x3ATB(handRotRM[pri], bodyRot, g_relRot);
    }

    // Estimate object half-extent for fallback finger curl
    if (p_GetAABB) {
        alignas(16) float p0[4] = {}, p1[4] = {};
        p_GetAABB(held, p0, p1);
        float hx = 0.5f * (p1[0] - p0[0]);
        float hy = 0.5f * (p1[1] - p0[1]);
        float hz = 0.5f * (p1[2] - p0[2]);
        float smallest = std::min(hx, std::min(hy, hz));
        g_heldRadius = std::max(0.025f, std::min(0.12f, smallest));
    }

    // Compute target position & desired orientation (single-hand vs two-hand)
    float targetPos[3] = { handPos[pri][0], handPos[pri][1], handPos[pri][2] };
    float desiredRot[9];
    if (g_twoHandActive) {
        targetPos[0] = 0.5f * (handPos[pri][0] + handPos[sec][0]) + g_twoHandMidOffset[0];
        targetPos[1] = 0.5f * (handPos[pri][1] + handPos[sec][1]) + g_twoHandMidOffset[1];
        targetPos[2] = 0.5f * (handPos[pri][2] + handPos[sec][2]) + g_twoHandMidOffset[2];
        float twoBasis[9];
        if (BuildTwoHandBasis(handPos[pri], handPos[sec], handRotRM[pri], handRotRM[sec], twoBasis)) {
            Mul3x3(twoBasis, g_twoHandRelRot, desiredRot);
        } else {
            Mul3x3(handRotRM[pri], g_relRot, desiredRot);
        }
    } else {
        Mul3x3(handRotRM[pri], g_relRot, desiredRot);
    }

    // 4) Feed-forward + spring linear velocity toward grip target
    float dt = (g_prevTickTime > 0.0) ? (float)(now - g_prevTickTime) : (1.0f / 60.0f);
    dt = std::max(1e-4f, std::min(0.1f, dt));
    float hvx = 0.0f, hvy = 0.0f, hvz = 0.0f;
    if (g_prevHandValid) {
        hvx = (targetPos[0] - g_prevHandPos[0]) / dt;
        hvy = (targetPos[1] - g_prevHandPos[1]) / dt;
        hvz = (targetPos[2] - g_prevHandPos[2]) / dt;
    }
    g_prevHandPos[0] = targetPos[0];
    g_prevHandPos[1] = targetPos[1];
    g_prevHandPos[2] = targetPos[2];
    g_prevHandValid = true;
    g_prevTickTime = now;

    const float ramp = std::min(1.0f, std::max(0.15f, (float)((now - g_latchTime) / 0.15)));
    constexpr float kApproach = 10.0f;
    constexpr float kMaxSpeed = 14.0f;
    float vx = (targetPos[0] - bx) * (kApproach * ramp) + hvx;
    float vy = (targetPos[1] - by) * (kApproach * ramp) + hvy;
    float vz = (targetPos[2] - bz) * (kApproach * ramp) + hvz;
    float sp = std::sqrt(vx * vx + vy * vy + vz * vz);
    if (sp > kMaxSpeed) {
        float s = kMaxSpeed / sp;
        vx *= s; vy *= s; vz *= s;
    }
    g_wantVel[0] = vx; g_wantVel[1] = vy; g_wantVel[2] = vz;
    g_wantVelValid.store(true, std::memory_order_release);
    alignas(16) float vel[4] = { vx, vy, vz, 0.0f };
    o_SetVelocity(held, vel);

    // 5) 6DOF orientation tracking via angular velocity
    if (p_SetOmega) {
        float errRot[9];
        Mul3x3ABT(desiredRot, bodyRot, errRot);
        float wx = 0.5f * (errRot[7] - errRot[5]);
        float wy = 0.5f * (errRot[2] - errRot[6]);
        float wz = 0.5f * (errRot[3] - errRot[1]);
        constexpr float kAngGain = 10.0f;
        constexpr float kMaxOmega = 10.0f;
        wx *= kAngGain * ramp; wy *= kAngGain * ramp; wz *= kAngGain * ramp;
        float om = std::sqrt(wx * wx + wy * wy + wz * wz);
        if (om > kMaxOmega) {
            float s = kMaxOmega / om;
            wx *= s; wy *= s; wz *= s;
        }
        alignas(16) float omega[4] = { wx, wy, wz, 0.0f };
        p_SetOmega(held, omega);
    }
    return latchedMask;
}

bool IsHolding() {
    return g_heldBody.load(std::memory_order_acquire) != nullptr ||
           g_handBody[0].load(std::memory_order_acquire) != nullptr ||
           g_handBody[1].load(std::memory_order_acquire) != nullptr;
}

const void* GetHeldBody(int hand) {
    if (hand >= 0 && hand < 2) {
        if (const void* hb = g_handBody[hand].load(std::memory_order_acquire)) return hb;
    }
    const void* b = g_heldBody.load(std::memory_order_acquire);
    if (b && (hand < 0 || hand == g_primaryHand || g_twoHandActive)) return b;
    if (hand < 0) {
        if (const void* hb = g_handBody[1].load(std::memory_order_acquire)) return hb;
        if (const void* hb = g_handBody[0].load(std::memory_order_acquire)) return hb;
    }
    return nullptr;
}

bool IsBodyHeld(const void* rawNewton) {
    if (!rawNewton) return false;
    return g_heldBody.load(std::memory_order_acquire) == rawNewton ||
           g_handBody[0].load(std::memory_order_acquire) == rawNewton ||
           g_handBody[1].load(std::memory_order_acquire) == rawNewton;
}

bool ForceLatchBody(int hand, const void* rawNewton, const float handPos[3],
                    const float handRotRM[9], const char* itemName) {
    if (!rawNewton || hand < 0 || hand > 1 || !handPos || !handRotRM || !p_SetMatrix) return false;
    const char* profName = LookupGripProfile(rawNewton, itemName);
    const authored_grips::S26EJGrip* grip = authored_grips::FindAnyKind(hand, profName);
    float desiredRot[9];
    if (grip) {
        Mul3x3(handRotRM, grip->rotation, desiredRot);
    } else {
        std::memcpy(desiredRot, handRotRM, sizeof(desiredRot));
    }
    float bm[16] = {
        desiredRot[0], desiredRot[3], desiredRot[6], 0.0f,
        desiredRot[1], desiredRot[4], desiredRot[7], 0.0f,
        desiredRot[2], desiredRot[5], desiredRot[8], 0.0f,
        handPos[0],    handPos[1],    handPos[2],    1.0f
    };
    p_SetMatrix(rawNewton, bm);
    if (p_GetXformCb) {
        if (auto cb = p_GetXformCb(rawNewton)) cb(rawNewton, bm, 0);
    }
    alignas(16) float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (o_SetVelocity) o_SetVelocity(rawNewton, zero);
    if (p_SetOmega)    p_SetOmega(rawNewton, zero);

    g_handGrip[hand] = grip;
    if (grip) {
        std::memcpy(g_handRelRot[hand], grip->rotation, sizeof(g_handRelRot[hand]));
    } else {
        float I[9] = {1,0,0, 0,1,0, 0,0,1};
        std::memcpy(g_handRelRot[hand], I, sizeof(g_handRelRot[hand]));
    }
    g_handRelValid[hand] = true;
    g_handPrevPos[hand][0] = handPos[0];
    g_handPrevPos[hand][1] = handPos[1];
    g_handPrevPos[hand][2] = handPos[2];
    g_handPrevValid[hand] = true;
    g_handLatchTime[hand] = NowSec();
    g_handForced[hand] = true;
    RestoreHoldFlags(g_handSavedFlags[hand]);
    if (p_GetUserData) SaveAndDisableHoldFlags(p_GetUserData(rawNewton), g_handSavedFlags[hand]);
    g_handBody[hand].store(rawNewton, std::memory_order_release);
    if (g_log) g_log("VR physics: force-latched '%s' (%p) into hand %d (profile=%s)",
                     itemName ? itemName : "?", rawNewton, hand, grip ? grip->name : "none");
    return true;
}

void ReleaseBody(const void* rawNewton) {
    if (!rawNewton) return;
    for (int h = 0; h < 2; ++h) {
        const void* exp = rawNewton;
        if (g_handBody[h].compare_exchange_strong(exp, nullptr, std::memory_order_acq_rel)) {
            RestoreHoldFlags(g_handSavedFlags[h]);
            g_handForced[h] = false;
            g_handRelValid[h] = false;
            g_handPrevValid[h] = false;
            g_handGrip[h] = nullptr;
        }
    }
    const void* expected = rawNewton;
    if (g_heldBody.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel)) {
        g_heldFromScript.store(false, std::memory_order_release);
        RestoreHoldFlags(g_heldSavedFlags);
        g_wantVelValid.store(false, std::memory_order_release);
        g_relRotValid = false;
        g_prevHandValid = false;
        g_twoHandActive = false;
        g_activeAuthoredGrip = nullptr;
        std::lock_guard<std::mutex> lk(g_assemblyMutex);
        g_assemblyCount = 0;
    }
}

void ReleaseHand(int hand) {
    if (hand < 0 || hand > 1) return;
    if (const void* hb = g_handBody[hand].exchange(nullptr, std::memory_order_acq_rel)) {
        RestoreHoldFlags(g_handSavedFlags[hand]);
        g_handForced[hand] = false;
        g_handRelValid[hand] = false;
        g_handPrevValid[hand] = false;
        g_handGrip[hand] = nullptr;
        (void)hb;
    }
    if (hand == g_primaryHand) {
        ReleaseBody(g_heldBody.load(std::memory_order_acquire));
    }
}

bool GetHeldFingerCurl(int hand, float outCurl[5]) {
    if (!outCurl || hand < 0 || hand > 1) return false;
    const authored_grips::S26EJGrip* useGrip = nullptr;
    if (g_handBody[hand].load(std::memory_order_acquire) != nullptr) {
        useGrip = g_handGrip[hand];
    } else if (g_heldBody.load(std::memory_order_acquire) != nullptr &&
               (hand == g_primaryHand || g_twoHandActive)) {
        useGrip = (hand == g_primaryHand) ? g_activeAuthoredGrip : nullptr;
    } else {
        return false;
    }
    if (useGrip) {
        bool anyNonZero = false;
        for (int f = 0; f < 5; ++f) {
            float sum = 0.0f;
            for (int d = 0; d < 4; ++d) sum += useGrip->joint[f][d];
            outCurl[f] = std::max(0.0f, std::min(1.0f, sum * 0.25f));
            if (outCurl[f] > 0.01f) anyNonZero = true;
        }
        if (anyNonZero) return true;
    }
    float t = (g_heldRadius - 0.025f) / (0.12f - 0.025f);
    t = std::max(0.0f, std::min(1.0f, t));
    float c = 0.85f - 0.50f * t;
    outCurl[0] = c * 0.55f;
    outCurl[1] = c * 0.92f;
    outCurl[2] = c;
    outCurl[3] = c * 1.02f;
    outCurl[4] = c * 1.05f;
    return true;
}

} // namespace vrphys
