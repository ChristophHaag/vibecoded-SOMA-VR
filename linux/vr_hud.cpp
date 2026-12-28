#include "vr_hud.h"
#include "inline_hook.h"

#include <GL/gl.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>

// Share Windows's exact 30-deg yaw / 20-deg pitch atomic deadzone comfort anchor
// (source/hint_anchor_hs.inc) with zero modifications to the Windows source file.
namespace hint_anchor {
using i32 = int32_t;
using u32 = uint32_t;
static float ext_Sqrtf(float x) { return std::sqrt(x); }
static float h9_abs(float x) { return std::fabs(x); }
static bool  h9_good(float x, float lim) { return std::isfinite(x) && x > -lim && x < lim; }
static void  h10_copy_f(float* dst, const float* src, int n) { std::memcpy(dst, src, (size_t)n * sizeof(float)); }
static float h5755eb_wrap_pi(float a) {
    while (a >  3.14159265358979f) a -= 6.28318530717959f;
    while (a < -3.14159265358979f) a += 6.28318530717959f;
    return a;
}
static int   h5755bl_resolve_atan2f() { return 1; }
static float p_h5755blAtan2f(float y, float x) { return std::atan2(y, x); }
#include "../source/hint_anchor_hs.inc"
} // namespace hint_anchor

namespace vrhud {

// GCC 4.8 libstdc++ COW std::string stack buffer (refcount = -1 forces deep-copy).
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

using PFN_GetViewport      = void* (*)();
using PFN_GetGameHudSet    = void* (*)();
using PFN_GuiGetSet        = void* (*)(void* gui, const void* nameStr);
using PFN_GuiCreateSet     = void* (*)(void* gui, const void* nameStr, void* skin);
using PFN_ViewportAddSet   = void  (*)(void* viewport, void* guiSet);
using PFN_GuiSetGetSkin    = void* (*)(void* guiSet);
using PFN_GuiSetSetIs3D    = void  (*)(void* guiSet, bool is3D);
using PFN_GuiSetSetCull    = void  (*)(void* guiSet, bool cull);
using PFN_GuiSetSet3DSize  = void  (*)(void* guiSet, const float* vec3);
using PFN_GuiSetSet3DXform = void  (*)(void* guiSet, const float* mtx16);
using PFN_GuiSetSetVirt    = void  (*)(void* guiSet, const float* size2, float minZ, float maxZ, const float* off2);
using PFN_GuiSetRenderClip = void  (*)(void* guiSet);
using PFN_VoiceSceneOnDraw = void  (*)(void* voiceScene);

static PFN_GetViewport      p_GetViewport      = nullptr;
static PFN_GetGameHudSet    p_GetGameHudSet    = nullptr;
static PFN_GuiGetSet        p_GuiGetSet        = nullptr;
static PFN_GuiCreateSet     p_GuiCreateSet     = nullptr;
static PFN_ViewportAddSet   p_ViewportAddSet   = nullptr;
static PFN_GuiSetGetSkin    p_GuiSetGetSkin    = nullptr;
static PFN_GuiSetSetIs3D    p_GuiSetSetIs3D    = nullptr;
static PFN_GuiSetSetCull    p_GuiSetSetCull    = nullptr;
static PFN_GuiSetSet3DSize  p_GuiSetSet3DSize  = nullptr;
static PFN_GuiSetSet3DXform p_GuiSetSet3DXform = nullptr;
static PFN_GuiSetSetVirt    p_GuiSetSetVirt    = nullptr;
static PFN_GuiSetRenderClip o_GuiSetRenderClip = nullptr;
static PFN_VoiceSceneOnDraw o_VoiceSceneOnDraw = nullptr;

static void** p_gpGui  = nullptr;
static void** p_gpBase = nullptr;
static LogFn  g_log    = nullptr;

static bool     g_gameplayVR    = false;
static bool     g_viewValid     = false;
static float    g_curView[16]   = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
static float    g_worldScale    = 1.0f;
static uint32_t g_frameNum      = 0;
static uint32_t g_recenterEpoch = 0;
static float    g_subtitleDist  = 1.65f;

static hint_anchor::S26HSHintAnchor g_subAnchor{};

static void* g_subGui  = nullptr;
static void* g_subSet  = nullptr;
static void* g_subVp   = nullptr;
static void* g_hintGui = nullptr;
static void* g_hintSet = nullptr;
static void* g_hintVp  = nullptr;
static bool  g_subLogged  = false;
static bool  g_hintLogged = false;

static uint32_t              g_hintNearUntil[27] = {};
static std::atomic<uint32_t> g_hintDoneMask{0};

// Build HPL3 3D cGuiSet world transform from rigid row-major view matrix V
// (exact match to source/s26n.c s26hr_hint_matrix).
// Panel local origin (0,0) is top-left: offset (leftX, topY, -dist) in view metres.
static void BuildPanelMatrix(const float V[16], float leftX, float topY, float dist,
                             float worldScale, float outM[16]) {
    std::memset(outM, 0, 16 * sizeof(float));
    outM[15] = 1.0f;
    for (int a = 0; a < 3; ++a) {
        outM[a * 4 + 0] = V[a];
        outM[a * 4 + 1] = V[4 + a];
        outM[a * 4 + 2] = V[8 + a];
        const float eyeA = -(V[a] * V[3] + V[4 + a] * V[7] + V[8 + a] * V[11]);
        outM[a * 4 + 3] = eyeA + worldScale * (leftX * V[a] + topY * V[4 + a] - dist * V[8 + a]);
    }
}

static void* EnsureSpatialSet(const char* setName, void*& cachedGui, void*& cachedSet, void*& cachedVp,
                              float widthM, float heightM, float leftX, float topY,
                              hint_anchor::S26HSHintAnchor& anchor, bool& loggedFlag) {
    if (!g_gameplayVR || !g_viewValid || !p_gpGui || !*p_gpGui || !p_GetViewport || !p_GetGameHudSet ||
        !p_GuiGetSet || !p_GuiCreateSet || !p_ViewportAddSet || !p_GuiSetSetIs3D ||
        !p_GuiSetSet3DSize || !p_GuiSetSet3DXform || !p_GuiSetSetVirt) {
        return nullptr;
    }
    void* gui = *p_gpGui;
    void* vp  = p_GetViewport();
    void* hud = p_GetGameHudSet();
    if (!gui || !vp || !hud) return nullptr;

    if (cachedGui != gui) {
        cachedGui = gui;
        cachedSet = nullptr;
        cachedVp  = nullptr;
    }
    if (!cachedSet) {
        CowStr<32> ns(setName);
        cachedSet = p_GuiGetSet(gui, ns.stdStrPtr());
        if (!cachedSet) {
            void* skin = p_GuiSetGetSkin ? p_GuiSetGetSkin(hud) : nullptr;
            cachedSet = p_GuiCreateSet(gui, ns.stdStrPtr(), skin);
        }
        if (!cachedSet) return nullptr;
    }
    if (cachedVp != vp) {
        p_ViewportAddSet(vp, cachedSet);
        cachedVp = vp;
        if (!loggedFlag && g_log) {
            loggedFlag = true;
            g_log("Spatial 3D HUD ready: '%s' attached to viewport %p (dist=%.2fm, size=%.2fx%.2fm)",
                  setName, vp, g_subtitleDist, widthM, heightM);
        }
    }

    float anchoredView[16];
    if (!hint_anchor::s26hs_hint_view(&anchor, g_curView, anchoredView, g_frameNum, g_recenterEpoch)) {
        std::memcpy(anchoredView, g_curView, sizeof(anchoredView));
    }
    float M[16];
    BuildPanelMatrix(anchoredView, leftX, topY, g_subtitleDist, g_worldScale, M);

    const float vSize[2] = { 1024.0f, 768.0f };
    const float vOff[2]  = { 0.0f, 0.0f };
    const float phys[3]  = { widthM * g_worldScale, heightM * g_worldScale, g_worldScale };
    p_GuiSetSetVirt(cachedSet, vSize, -1000.0f, 1000.0f, vOff);
    p_GuiSetSet3DSize(cachedSet, phys);
    p_GuiSetSet3DXform(cachedSet, M);
    if (p_GuiSetSetCull) p_GuiSetSetCull(cachedSet, false);
    p_GuiSetSetIs3D(cachedSet, true);
    return cachedSet;
}

static void d_GuiSetRenderClip(void* guiSet) {
    // Bypass scene depth test strictly while drawing our spatial 3D subtitles & hints
    // so text never clips into nearby walls or held physics objects.
    if (g_gameplayVR && guiSet && (guiSet == g_subSet || guiSet == g_hintSet)) {
        GLboolean wasDepth = glIsEnabled(GL_DEPTH_TEST);
        glDisable(GL_DEPTH_TEST);
        o_GuiSetRenderClip(guiSet);
        if (wasDepth) glEnable(GL_DEPTH_TEST);
        return;
    }
    o_GuiSetRenderClip(guiSet);
}

static void d_VoiceSceneOnDraw(void* voiceScene) {
    if (g_gameplayVR && g_viewValid && p_gpBase && *p_gpBase) {
        // Subtitle panel: 1.50m x 1.125m (4:3 virtual 1024x768) with comfortable slight lift
        // so bottom-aligned subtitles sit clearly in lower-center view at g_subtitleDist.
        void* subSet = EnsureSpatialSet("VR_Subtitles", g_subGui, g_subSet, g_subVp,
                                        1.50f, 1.125f, -0.75f, 0.62f, g_subAnchor, g_subLogged);
        if (subSet) {
            void** hudSlot = (void**)((uint8_t*)(*p_gpBase) + 0x30);
            void* savedHud = *hudSlot;
            *hudSlot = subSet;
            o_VoiceSceneOnDraw(voiceScene);
            *hudSlot = savedHud;
            return;
        }
    }
    o_VoiceSceneOnDraw(voiceScene);
}

bool InstallHooks(LogFn logFn) {
    g_log = logFn;
    p_gpGui            = (void**)dlsym(RTLD_DEFAULT, "_ZN3hpl5gpGuiE");
    p_gpBase           = (void**)dlsym(RTLD_DEFAULT, "gpBase");
    p_GetViewport      = (PFN_GetViewport)dlsym(RTLD_DEFAULT, "_ZN18cGlobalScriptFuncs11GetViewportEv");
    p_GetGameHudSet    = (PFN_GetGameHudSet)dlsym(RTLD_DEFAULT, "_ZN18cGlobalScriptFuncs13GetGameHudSetEv");
    p_GuiGetSet        = (PFN_GuiGetSet)dlsym(RTLD_DEFAULT, "_ZN3hpl4cGui14GetSetFromNameERKSs");
    p_GuiCreateSet     = (PFN_GuiCreateSet)dlsym(RTLD_DEFAULT, "_ZN3hpl4cGui9CreateSetERKSsPNS_8cGuiSkinE");
    p_ViewportAddSet   = (PFN_ViewportAddSet)dlsym(RTLD_DEFAULT, "_ZN3hpl9cViewport9AddGuiSetEPNS_7cGuiSetE");
    p_GuiSetGetSkin    = (PFN_GuiSetGetSkin)dlsym(RTLD_DEFAULT, "_ZN3hpl7cGuiSet7GetSkinEv");
    p_GuiSetSetIs3D    = (PFN_GuiSetSetIs3D)dlsym(RTLD_DEFAULT, "_ZN3hpl7cGuiSet7SetIs3DEb");
    p_GuiSetSetCull    = (PFN_GuiSetSetCull)dlsym(RTLD_DEFAULT, "_ZN3hpl7cGuiSet15SetCullBackfaceEb");
    p_GuiSetSet3DSize  = (PFN_GuiSetSet3DSize)dlsym(RTLD_DEFAULT, "_ZN3hpl7cGuiSet9Set3DSizeERKNS_8cVector3IfEE");
    p_GuiSetSet3DXform = (PFN_GuiSetSet3DXform)dlsym(RTLD_DEFAULT, "_ZN3hpl7cGuiSet14Set3DTransformERKNS_7cMatrixIfEE");
    p_GuiSetSetVirt    = (PFN_GuiSetSetVirt)dlsym(RTLD_DEFAULT, "_ZN3hpl7cGuiSet14SetVirtualSizeERKNS_8cVector2IfEEffS4_");

    void* symClip  = dlsym(RTLD_DEFAULT, "_ZN3hpl7cGuiSet16RenderClipRegionEv");
    void* symVoice = dlsym(RTLD_DEFAULT, "_ZN22cLuxVoiceSceneInstance6OnDrawEv");
    bool okClip  = symClip  && hook::Install(symClip,  (void*)d_GuiSetRenderClip, (void**)&o_GuiSetRenderClip);
    bool okVoice = symVoice && hook::Install(symVoice, (void*)d_VoiceSceneOnDraw, (void**)&o_VoiceSceneOnDraw);
    if (g_log) {
        g_log("Spatial HUD hooks: RenderClipRegion=%d VoiceSceneOnDraw=%d gpGui=%p",
              okClip ? 1 : 0, okVoice ? 1 : 0, p_gpGui ? *p_gpGui : nullptr);
    }
    return okClip && okVoice;
}

void UpdateFrame(bool gameplayVR, const float hmdCamToWorld[16],
                 float worldScale, uint32_t frameNum, uint32_t recenterEpoch) {
    g_gameplayVR    = gameplayVR;
    g_worldScale    = (worldScale > 0.2f && worldScale < 4.0f) ? worldScale : 1.0f;
    g_frameNum      = frameNum;
    g_recenterEpoch = recenterEpoch;
    if (!gameplayVR || !hmdCamToWorld) {
        g_viewValid = false;
        return;
    }
    // Invert rigid camera->world (M = [R t; 0 1]) -> row-major world->camera view V = [R^T -R^T t; 0 1].
    const float* M = hmdCamToWorld;
    float* V = g_curView;
    std::memset(V, 0, 16 * sizeof(float));
    V[15] = 1.0f;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) V[r * 4 + c] = M[c * 4 + r];
        V[r * 4 + 3] = -(V[r * 4 + 0] * M[3] + V[r * 4 + 1] * M[7] + V[r * 4 + 2] * M[11]);
    }
    g_viewValid = true;
}

void ResetWorldRefs() {
    g_subGui = g_subSet = g_subVp = nullptr;
    g_hintGui = g_hintSet = g_hintVp = nullptr;
    g_subAnchor.valid = 0;
    hint_anchor::g_s26hsHintAnchor.valid = 0;
    g_viewValid = false;
}

void SetSubtitleDistance(float meters) {
    if (std::isfinite(meters)) {
        g_subtitleDist = std::max(0.75f, std::min(4.0f, meters));
    }
}

float GetSubtitleDistance() {
    return g_subtitleDist;
}

void PrepareHintSurface() {
    // Upper-view hint panel matching source/s26n.c s26_prepare_hint_surface & s26hr_hint_matrix.
    (void)EnsureSpatialSet("VR_Hints", g_hintGui, g_hintSet, g_hintVp,
                           1.80f, 1.35f, -0.90f, 0.75f, hint_anchor::g_s26hsHintAnchor, g_hintLogged);
}

void MarkHintNear(int id, uint32_t curFrame) {
    if (id >= 0 && id < 27) g_hintNearUntil[id] = curFrame + 90;
}

void MarkHintDone(int id) {
    if (id >= 0 && id < 27) g_hintDoneMask.fetch_or(1u << id, std::memory_order_release);
}

bool ConsumeHintDone(int id) {
    if (id < 0 || id >= 27) return false;
    uint32_t bit = 1u << id;
    return (g_hintDoneMask.fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0;
}

bool IsHintNear(int id, uint32_t curFrame, int playerState, bool holdingPhys) {
    if (id < 0 || id >= 27) return false;
    if (id == 2)  return (playerState == 8 || playerState == 9);
    if (id == 20) return holdingPhys;
    return g_hintNearUntil[id] != 0 && (int32_t)(g_hintNearUntil[id] - curFrame) > 0;
}

} // namespace vrhud
