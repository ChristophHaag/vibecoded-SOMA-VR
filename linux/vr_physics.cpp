#include "vr_physics.h"
#include "inline_hook.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <mutex>

namespace vrphys {

using PFN_NewtonBodyAddForce      = void (*)(const void* body, const float* force);
using PFN_NewtonBodyAddTorque     = void (*)(const void* body, const float* torque);
using PFN_NewtonBodySetVelocity   = void (*)(const void* body, const float* vel);
using PFN_NewtonBodySetOmega      = void (*)(const void* body, const float* omega);
using PFN_NewtonBodyGetMatrix     = void (*)(const void* body, float* mtx);
using PFN_NewtonBodyGetMassMatrix = void (*)(const void* body, float* mass, float* ix, float* iy, float* iz);
using PFN_NewtonBodyGetAABB       = void (*)(const void* body, float* p0, float* p1);
using PFN_NewtonBodyGetFirstJoint = void* (*)(const void* body);

static PFN_NewtonBodyAddForce      o_AddForce      = nullptr;
static PFN_NewtonBodyAddTorque     o_AddTorque     = nullptr;
static PFN_NewtonBodySetVelocity   o_SetVelocity   = nullptr;
static PFN_NewtonBodySetOmega      p_SetOmega      = nullptr;
static PFN_NewtonBodyGetMatrix     p_GetMatrix     = nullptr;
static PFN_NewtonBodyGetMassMatrix p_GetMass       = nullptr;
static PFN_NewtonBodyGetAABB       p_GetAABB       = nullptr;
static PFN_NewtonBodyGetFirstJoint p_GetFirstJoint = nullptr;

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
static std::atomic<int>         g_heldSawForce{0};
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
            // Never latch mechanically jointed bodies (drawers, doors, levers, wheels).
            if (!p_GetFirstJoint || p_GetFirstJoint(body) == nullptr) {
                NoteCandidate(body, horiz);
            }
        }
        if (body == held) {
            if (horiz > kMinHorizForce) g_heldSawForce.store(1, std::memory_order_release);
            // Replace SOMA's camera-relative grab force with pure gravity so our 6DOF
            // hand velocity controller owns the object cleanly.
            float mass = 0.0f, ix = 0.0f, iy = 0.0f, iz = 0.0f;
            p_GetMass(body, &mass, &ix, &iy, &iz);
            alignas(16) float grav[4] = { 0.0f, -9.81f * mass, 0.0f, 0.0f };
            o_AddForce(body, grav);
            return;
        }
    }
    o_AddForce(body, f);
}

static void d_AddTorque(const void* body, const float* t) {
    if (g_enabled.load(std::memory_order_acquire) && body &&
        body == g_heldBody.load(std::memory_order_acquire)) {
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

void SetEnabled(bool enabled) {
    if (!enabled && g_enabled.load(std::memory_order_relaxed)) {
        g_heldBody.store(nullptr, std::memory_order_release);
        g_wantVelValid.store(false, std::memory_order_release);
        g_relRotValid = false;
        g_prevHandValid = false;
    }
    g_enabled.store(enabled, std::memory_order_release);
}

void SetGrabStateActive(bool active) {
    bool prev = g_grabStateActive.exchange(active, std::memory_order_acq_rel);
    if (prev && !active) {
        const void* held = g_heldBody.exchange(nullptr, std::memory_order_acq_rel);
        g_wantVelValid.store(false, std::memory_order_release);
        g_relRotValid = false;
        g_prevHandValid = false;
        if (held && g_log) g_log("VR physics: released held body %p (left Grab state)", held);
        std::lock_guard<std::mutex> lk(g_candMutex);
        for (int i = 0; i < 16; ++i) g_cands[i] = {};
    }
}

void Tick(bool handValid, const float handPos[3], const float handRotRM[9], bool grabHeld) {
    g_grabHeld.store(grabHeld, std::memory_order_relaxed);
    if (!g_enabled.load(std::memory_order_acquire) || !o_SetVelocity || !p_GetMatrix) return;

    const double now = NowSec();
    const void* held = g_heldBody.load(std::memory_order_acquire);

    // 1) Duration-based mass-independent latch from candidate pool
    if (!held) {
        const void* latchBody = nullptr;
        float latchHoriz = 0.0f;
        double latchDur = 0.0;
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
            if (best >= 0 && grabHeld) {
                latchBody  = g_cands[best].body;
                latchHoriz = g_cands[best].horiz;
                latchDur   = g_cands[best].heldSec;
                for (int i = 0; i < 16; ++i) g_cands[i] = {};
            }
        }
        if (latchBody) {
            g_heldBody.store(latchBody, std::memory_order_release);
            g_heldSawForce.store(1, std::memory_order_release);
            g_heldQuietSince = now;
            g_latchTime = now;
            g_relRotValid = false;
            g_prevHandValid = false;
            held = latchBody;
            float mass = 0, ix = 0, iy = 0, iz = 0;
            p_GetMass(held, &mass, &ix, &iy, &iz);
            if (g_log) {
                g_log("VR physics: latched held body %p (%.2f kg, %.1f N for %.2fs)",
                      held, mass, latchHoriz, latchDur);
            }
        }
    } else {
        std::lock_guard<std::mutex> lk(g_candMutex);
        for (int i = 0; i < 16; ++i) g_cands[i].seen = false;
    }

    // 2) Release check: when engine stops driving body (or trigger released)
    if (held) {
        if (g_heldSawForce.exchange(0, std::memory_order_acq_rel)) {
            g_heldQuietSince = now;
        } else if (!grabHeld || (now - g_heldQuietSince) > kQuietSeconds) {
            if (g_log) g_log("VR physics: released held body %p", held);
            g_heldBody.store(nullptr, std::memory_order_release);
            g_wantVelValid.store(false, std::memory_order_release);
            g_relRotValid = false;
            g_prevHandValid = false;
            return;
        }
    }

    if (!held || !handValid || !handPos || !handRotRM) return;

    // 3) Read held body's current 4x4 column-major Newton matrix
    float bm[16];
    p_GetMatrix(held, bm);
    float bx = bm[12], by = bm[13], bz = bm[14];
    // Convert Newton column-major 3x3 to row-major 3x3
    float bodyRot[9] = {
        bm[0], bm[4], bm[8],
        bm[1], bm[5], bm[9],
        bm[2], bm[6], bm[10]
    };

    if (!g_relRotValid) {
        // Preserve natural grab angle: relRot = handRot^T * bodyRot
        Mul3x3ATB(handRotRM, bodyRot, g_relRot);
        g_relRotValid = true;
    }

    // Estimate object half-extent for finger curl feedback
    if (p_GetAABB) {
        alignas(16) float p0[4] = {}, p1[4] = {};
        p_GetAABB(held, p0, p1);
        float hx = 0.5f * (p1[0] - p0[0]);
        float hy = 0.5f * (p1[1] - p0[1]);
        float hz = 0.5f * (p1[2] - p0[2]);
        float smallest = std::min(hx, std::min(hy, hz));
        g_heldRadius = std::max(0.025f, std::min(0.12f, smallest));
    }

    // 4) Feed-forward + spring linear velocity toward right-hand grip centre
    float dt = (g_prevTickTime > 0.0) ? (float)(now - g_prevTickTime) : (1.0f / 60.0f);
    dt = std::max(1e-4f, std::min(0.1f, dt));
    float hvx = 0.0f, hvy = 0.0f, hvz = 0.0f;
    if (g_prevHandValid) {
        hvx = (handPos[0] - g_prevHandPos[0]) / dt;
        hvy = (handPos[1] - g_prevHandPos[1]) / dt;
        hvz = (handPos[2] - g_prevHandPos[2]) / dt;
    }
    g_prevHandPos[0] = handPos[0];
    g_prevHandPos[1] = handPos[1];
    g_prevHandPos[2] = handPos[2];
    g_prevHandValid = true;
    g_prevTickTime = now;

    const float ramp = std::min(1.0f, std::max(0.15f, (float)((now - g_latchTime) / 0.15)));
    constexpr float kApproach = 10.0f;
    constexpr float kMaxSpeed = 14.0f;
    float vx = (handPos[0] - bx) * (kApproach * ramp) + hvx;
    float vy = (handPos[1] - by) * (kApproach * ramp) + hvy;
    float vz = (handPos[2] - bz) * (kApproach * ramp) + hvz;
    float sp = std::sqrt(vx * vx + vy * vy + vz * vz);
    if (sp > kMaxSpeed) {
        float s = kMaxSpeed / sp;
        vx *= s; vy *= s; vz *= s;
    }
    g_wantVel[0] = vx; g_wantVel[1] = vy; g_wantVel[2] = vz;
    g_wantVelValid.store(true, std::memory_order_release);
    alignas(16) float vel[4] = { vx, vy, vz, 0.0f };
    o_SetVelocity(held, vel);

    // 5) 6DOF wrist orientation tracking via angular velocity
    if (p_SetOmega) {
        float desiredRot[9], errRot[9];
        Mul3x3(handRotRM, g_relRot, desiredRot);
        Mul3x3ABT(desiredRot, bodyRot, errRot); // R_err = R_desired * R_body^T

        // Rotation vector from skew-symmetric part of R_err: 0.5 * (R - R^T)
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
}

bool IsHolding() {
    return g_heldBody.load(std::memory_order_acquire) != nullptr;
}

bool GetHeldFingerCurl(float outCurl[5]) {
    if (!IsHolding() || !outCurl) return false;
    // Map held object half-extent (2.5 cm .. 12 cm) -> natural grasp curl (0.85 .. 0.35).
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
