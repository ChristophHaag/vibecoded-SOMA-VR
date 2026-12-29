#include "inline_hook.h"
#include "vr_comfort.h"
#include "vr_hands.h"
#include "vr_hud.h"
#include "vr_interact.h"
#include "vr_inventory.h"
#include "vr_mirror.h"
#include "vr_physics.h"
#include "vr_smaa.h"
#include "xr_session.h"

#include <SDL2/SDL.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <dlfcn.h>
#include <filesystem>
#include <mutex>

// ------------------------------------------------------------------ logging
static std::mutex g_logMutex;
static FILE* g_logFile = nullptr;
static double g_t0 = 0.0;
static bool g_isSomaProcess = false;

static double NowSec() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double t = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    if (g_t0 == 0.0) g_t0 = t;
    return t - g_t0;
}

static void Log(const char* fmt, ...) {
    if (!g_isSomaProcess) return;
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (!g_logFile) {
        const char* path = getenv("HPL3VR_LOG");
        if (!path || !path[0]) path = "/tmp/hpl3vr_linux.log";
        g_logFile = fopen(path, "w");
    }
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    double dt = NowSec();
    if (g_logFile) {
        fprintf(g_logFile, "[%7.3f] %s\n", dt, buf);
        fflush(g_logFile);
    }
    fprintf(stderr, "[hpl3vr %7.3f] %s\n", dt, buf);
}

// ------------------------------------------------------- Linux HPL3 offsets
// Verified from disassembly of unstripped Soma_NoSteam.bin.x86_64 (GCC 4.8).
namespace off {
    // hpl::cCamera
    constexpr ptrdiff_t kCamPos          = 0x00c; // cVector3f mvPosition
    constexpr ptrdiff_t kCamFov          = 0x024; // float mfFOV (radians)
    constexpr ptrdiff_t kCamAspect       = 0x028; // float mfAspect
    constexpr ptrdiff_t kCamPitch           = 0x040; // float mfPitch
    constexpr ptrdiff_t kCamYaw             = 0x044; // float mfYaw
    constexpr ptrdiff_t kCamRoll            = 0x048; // float mfRoll
    constexpr ptrdiff_t kCamExtPitch        = 0x05c; // float mfExtendedPitch
    constexpr ptrdiff_t kCamExtYaw          = 0x060; // float mfExtendedYaw
    constexpr ptrdiff_t kCamExtRoll         = 0x064; // float mfExtendedRoll
    constexpr ptrdiff_t kCamRotMode         = 0x068; // eCameraRotateMode (0=Euler, 1=Matrix)
    constexpr ptrdiff_t kCamViewMtx         = 0x070; // cMatrixf m_mtxView
    constexpr ptrdiff_t kCamRotMtx          = 0x1f0; // cMatrixf m_mtxRotation (used when rotMode==1)
    constexpr ptrdiff_t kCamFrustum      = 0x3c0; // cFrustum mFrustum
    constexpr ptrdiff_t kCamViewDirty       = 0x6b9; // bool mbViewUpdated
    constexpr ptrdiff_t kCamProjDirty       = 0x6ba; // bool mbProjectionUpdated
    constexpr ptrdiff_t kCamFrustumDirty    = 0x6bc; // bool mbFrustumUpdated
    constexpr ptrdiff_t kCamExtFrustumDirty = 0x6bd; // bool mbExtFrustumUpdated

    // hpl::cViewport
    constexpr ptrdiff_t kViewportCamera     = 0x018; // cCamera* mpCamera

    // hpl::cLowLevelSoundFmod (identical to Windows)
    constexpr ptrdiff_t kAudioVelocity      = 0x080; // float[3] mvListenerVelocity
    constexpr ptrdiff_t kAudioFmodSystem    = 0x0d0; // FMOD::System* mpLowLevelSystem
    constexpr ptrdiff_t kAudioEventSystem   = 0x0d8; // FMOD::EventSystem* mpEventSystem
    constexpr ptrdiff_t kViewportFrameBuf   = 0x048; // iFrameBuffer* mRenderTarget.mpFrameBuffer (NULL = screen)

    // hpl::cFrustum
    constexpr ptrdiff_t kFrustumFar      = 0x010;
    constexpr ptrdiff_t kFrustumNear     = 0x014;
    constexpr ptrdiff_t kFrustumAspect   = 0x018;
    constexpr ptrdiff_t kFrustumFov      = 0x01c;
    constexpr ptrdiff_t kFrustumProj     = 0x0c8;
    constexpr ptrdiff_t kFrustumView     = 0x148;
} // namespace off

// -------------------------------------------------------------- GL helpers
#define GL_FRAMEBUFFER_              0x8D40
#define GL_READ_FRAMEBUFFER_         0x8CA8
#define GL_DRAW_FRAMEBUFFER_         0x8CA9
#define GL_READ_FRAMEBUFFER_BINDING_ 0x8CAA
#define GL_DRAW_FRAMEBUFFER_BINDING_ 0x8CA6
#define GL_COLOR_ATTACHMENT0_        0x8CE0

typedef void (*PFN_GenFramebuffers)(GLsizei, GLuint*);
typedef void (*PFN_DeleteFramebuffers)(GLsizei, const GLuint*);
typedef void (*PFN_BindFramebuffer)(GLenum, GLuint);
typedef void (*PFN_FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef void (*PFN_BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
typedef void (*PFN_GetFramebufferAttachmentParameteriv)(GLenum, GLenum, GLenum, GLint*);

static PFN_GenFramebuffers      p_glGenFramebuffers = nullptr;
static PFN_DeleteFramebuffers   p_glDeleteFramebuffers = nullptr;
static PFN_BindFramebuffer      p_glBindFramebuffer = nullptr;
static PFN_BindFramebuffer      p_glBindFramebufferEXT = nullptr;
static PFN_FramebufferTexture2D p_glFramebufferTexture2D = nullptr;
static PFN_BlitFramebuffer      p_glBlitFramebuffer = nullptr;
static PFN_GetFramebufferAttachmentParameteriv p_glGetFbAttachParam = nullptr;

// --------------------------------------------------------------- mod state
static xrs::Session g_xr;
static bool g_xrAttempted = false;
static bool g_xrOk = false;
static bool g_noXr = false;
static bool g_sbsFallback = false;

static std::atomic<uint64_t> g_frame{0};
static std::atomic<uint64_t> g_renderCalls{0};
static std::atomic<uint64_t> g_stereoFrames{0};
static std::atomic<uint64_t> g_getFrustumCalls{0};
static std::atomic<uint64_t> g_setProjCalls{0};

static int  g_renderDepth = 0;
static bool g_inEyePass = false;
static int  g_eye = 0;
static bool g_xrFrameBegun = false;

static void* g_cameraObj = nullptr;
static GLuint g_lastPassFbo = 0;
static uint64_t g_fboBindHits = 0;

static GLuint g_eyeTex[2] = {0, 0};
static GLuint g_eyeFbo[2] = {0, 0};
static int    g_eyeW = 0, g_eyeH = 0;
static int    g_fullW = 0, g_fullH = 0;
static int    g_capturedMask = 0;

static bool  g_xrOriginSet = false;
static uint32_t g_recenterEpoch = 0;
static float g_xrOrigin[3] = {0, 0, 0};
static float g_worldScale = 1.0f;
static float g_curCamBasePos[3] = {0, 0, 0};
static float g_oCamPos[3] = {0, 0, 0};
static bool  g_oCamPosValid = false;
static float g_hmdCamMatrix[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
static bool  g_hmdCamMatrixValid = false;
static float g_curPlayerYaw = 0.0f;
static float g_baseYaw = 0.0f;
static bool  g_baseYawInit = false;
static vrcomfort::Settings g_cfg;
static int   g_turnMode = 1; // Windows parity: 0=smooth, 1=snap 30deg (default), 2=snap 45deg, 3=off
static float g_turnSpeed = 38.0f;
static int   g_iRenderDepth = 0;

// Menu vs Gameplay mode + floating head-tracked menu quad
static std::atomic<bool> g_gameplayMode{false};
static bool    g_pausedInGame = false;
static bool    g_menuQuadAnchored = false;
static XrPosef g_menuQuadPose{ {0, 0, 0, 1}, {0, 0, -1.8f} };
static bool    g_rendered3DThisFrame = false;
static void*   g_lastCameraLogged = nullptr;
static float g_menuQuadDist = 1.85f;
static bool  g_menuOverlayEnabled = true;
static bool  g_menuRuntimeActivated = false;
static bool  g_handFamilyRefreshPending = false;
static bool  g_inMenuStartupPublish = false;
static int   g_hideEffectMask = 0; // bit0=VideoDist/Lens, bit1=ChromAb, bit2=ImageTrail, bit3=RadialBlur
static bool  g_swapMoveHand = false;
static bool  g_fingerTrackingEnabled = true;
static bool  g_terminalLaserEnabled = true;
static bool  g_doubleTapSprint = false;
static bool  g_remoteGrabEnabled = false;
static float g_remoteRangeM = 2.0f;
static std::atomic<int> g_inputMode{0};       // 0=VR controllers, 1=KB/Mouse, 2=Gamepad (VRINPUT/MODE)
static std::atomic<int> g_grabSwapMask{0};    // bit0=L trigger<->grip, bit1=R trigger<->grip (VRCOMFORT/G)
static uint8_t g_grabSwapApplied[2] = {0, 0};

// Windows analog_bindings_q.inc: commit Trigger<->Grip swap only at neutral release (<0.05).
static void ApplyGrabSwap(float& trigL, float& gripL, float& trigR, float& gripR) {
    const int req = g_grabSwapMask.load(std::memory_order_acquire);
    float* t[2] = { &trigL, &trigR };
    float* g[2] = { &gripL, &gripR };
    for (int h = 0; h < 2; ++h) {
        const uint8_t want = (uint8_t)((req >> h) & 1);
        if (want != g_grabSwapApplied[h] && *t[h] < 0.05f && *g[h] < 0.05f && !vrphys::GetHeldBody(h)) {
            g_grabSwapApplied[h] = want;
        }
        if (g_grabSwapApplied[h]) std::swap(*t[h], *g[h]);
    }
}
static void* g_outlineEntity = nullptr;
static uint64_t g_outlineFrame = 0;
static std::atomic<bool> g_deathActive{false};
static std::atomic<bool> g_deathReady{false};
static std::atomic<bool> g_deathLoading{false};
static std::atomic<bool> g_deathRetry{false};
static bool  g_deathNeutral = false;
static std::atomic<float> g_moveAnalogX{0.0f};
static std::atomic<float> g_moveAnalogY{0.0f};
static std::mutex g_tearPullMutex;
static float g_tearPullDelta[3] = {0.0f, 0.0f, 0.0f};
static bool  g_tearPullValid = false;

// GCC 4.8 libstdc++ COW std::basic_string<CharT> stack helper (24-byte header before data).
// Negative refcount (-1 = leaked/unsharable) forces SOMA's _M_grab to deep-copy instead of
// aliasing or freeing our stack buffer.
template <typename CharT, size_t N>
struct CowStringBuf {
    struct alignas(8) Rep {
        size_t  len;
        size_t  cap;
        int32_t refcount;
        int32_t pad;
        CharT   data[N];
    } rep;
    CharT* ptr;

    explicit CowStringBuf(const char* s) {
        size_t len = 0;
        if (s) {
            while (s[len] && len + 1 < N) {
                rep.data[len] = (CharT)(unsigned char)s[len];
                ++len;
            }
        }
        rep.data[len] = (CharT)0;
        rep.len = len;
        rep.cap = len;
        rep.refcount = -1;
        rep.pad = 0;
        ptr = rep.data;
    }
    const void* stdStrPtr() const { return &ptr; }
};

// Synthetic SDL2 input queue driven by OpenXR controllers
static std::mutex g_sdlEventMutex;
static std::deque<SDL_Event> g_sdlEvents;
static SDL_Window* g_sdlWindow = nullptr;
static float g_menuCursorX = 0.0f, g_menuCursorY = 0.0f;
static bool  g_menuCursorInit = false;
static float g_turnAccumX = 0.0f, g_turnAccumY = 0.0f;
static int   g_pendingRelX = 0, g_pendingRelY = 0;

struct ControllerPrev {
    bool w=false, a=false, s=false, d=false;
    bool up=false, down=false, left=false, right=false;
    bool lmb=false, rmb=false;
    bool shift=false, keyE=false, space=false, lctrl=false, keyF=false, keyTab=false, esc=false;
    bool recenter=false;
};
static ControllerPrev g_ctrlPrev;

static bool g_firstInfoLogged = false;
static bool g_firstStereoLogged = false;
static float g_lastProj0 = 0.0f, g_lastProj5 = 0.0f;
static int   g_projLogCount = 0;

// Ring buffer for SetProjectionMatrix to bypass HPL3's pointer-identity early-out.
alignas(16) static float g_projPool[16][16];
static uint32_t g_projPoolIdx = 0;

// ------------------------------------------------ GL FBO capture & helpers
static void RecordFboBind(GLenum target, GLuint fb) {
    if (!g_inEyePass) return;
    ++g_fboBindHits;
    if (fb != 0 && (target == GL_FRAMEBUFFER_ || target == GL_DRAW_FRAMEBUFFER_)) {
        g_lastPassFbo = fb;
    }
}

static void Wrap_glBindFramebuffer(GLenum target, GLuint fb) {
    RecordFboBind(target, fb);
    if (p_glBindFramebuffer) p_glBindFramebuffer(target, fb);
}

static void Wrap_glBindFramebufferEXT(GLenum target, GLuint fb) {
    RecordFboBind(target, fb);
    if (p_glBindFramebufferEXT) p_glBindFramebufferEXT(target, fb);
}

static bool ResolveGlFns() {
    if (p_glBlitFramebuffer && p_glBindFramebuffer) return true;
    using GpaFn = __GLXextFuncPtr (*)(const GLubyte*);
    static GpaFn real_gpa = (GpaFn)dlsym(RTLD_NEXT, "glXGetProcAddressARB");
    if (!real_gpa) real_gpa = (GpaFn)dlsym(RTLD_NEXT, "glXGetProcAddress");
    if (!real_gpa) return false;

    auto get = [&](const char* n) -> void* { return (void*)real_gpa((const GLubyte*)n); };
    if (!p_glGenFramebuffers)      p_glGenFramebuffers      = (PFN_GenFramebuffers)get("glGenFramebuffers");
    if (!p_glDeleteFramebuffers)   p_glDeleteFramebuffers   = (PFN_DeleteFramebuffers)get("glDeleteFramebuffers");
    if (!p_glBindFramebuffer)      p_glBindFramebuffer      = (PFN_BindFramebuffer)get("glBindFramebuffer");
    if (!p_glBindFramebufferEXT)   p_glBindFramebufferEXT   = (PFN_BindFramebuffer)get("glBindFramebufferEXT");
    if (!p_glFramebufferTexture2D) p_glFramebufferTexture2D = (PFN_FramebufferTexture2D)get("glFramebufferTexture2D");
    if (!p_glBlitFramebuffer)      p_glBlitFramebuffer      = (PFN_BlitFramebuffer)get("glBlitFramebuffer");
    if (!p_glGetFbAttachParam)     p_glGetFbAttachParam     = (PFN_GetFramebufferAttachmentParameteriv)get("glGetFramebufferAttachmentParameteriv");
    return p_glGenFramebuffers && p_glBindFramebuffer &&
           p_glFramebufferTexture2D && p_glBlitFramebuffer;
}

static bool EnsureEyeTargets(int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (g_eyeFbo[0] && g_eyeW == w && g_eyeH == h) return true;
    if (!ResolveGlFns()) return false;

    if (g_eyeFbo[0] && p_glDeleteFramebuffers) p_glDeleteFramebuffers(2, g_eyeFbo);
    if (g_eyeTex[0]) glDeleteTextures(2, g_eyeTex);
    g_eyeFbo[0] = g_eyeFbo[1] = g_eyeTex[0] = g_eyeTex[1] = 0;

    GLint prevDraw = 0, prevRead = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING_, &prevDraw);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING_, &prevRead);

    glGenTextures(2, g_eyeTex);
    p_glGenFramebuffers(2, g_eyeFbo);
    for (int i = 0; i < 2; ++i) {
        glBindTexture(GL_TEXTURE_2D, g_eyeTex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        p_glBindFramebuffer(GL_FRAMEBUFFER_, g_eyeFbo[i]);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER_, GL_COLOR_ATTACHMENT0_,
                                 GL_TEXTURE_2D, g_eyeTex[i], 0);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER_, (GLuint)prevRead);
    p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER_, (GLuint)prevDraw);

    g_eyeW = w;
    g_eyeH = h;
    Log("Created per-eye capture FBOs: 2 x %dx%d (fbo=%u,%u)", w, h, g_eyeFbo[0], g_eyeFbo[1]);
    return true;
}

static void QueryFboColorSize(GLuint fbo, int* outW, int* outH) {
    if (fbo == 0 || !p_glGetFbAttachParam || !p_glBindFramebuffer) return;
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER_, fbo);
    GLint objType = 0, objName = 0;
    p_glGetFbAttachParam(GL_READ_FRAMEBUFFER_, GL_COLOR_ATTACHMENT0_,
                         0x8CD0 /* GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE */, &objType);
    p_glGetFbAttachParam(GL_READ_FRAMEBUFFER_, GL_COLOR_ATTACHMENT0_,
                         0x8CD1 /* GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME */, &objName);
    if (objType == GL_TEXTURE && objName > 0) {
        GLint prevTex = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
        glBindTexture(GL_TEXTURE_2D, (GLuint)objName);
        GLint tw = 0, th = 0;
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &tw);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &th);
        glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex);
        if (tw > 0 && th > 0) {
            *outW = tw;
            *outH = th;
        }
    }
}

static void CaptureEye(int eye, bool applyAsymCrop) {
    if (eye < 0 || eye > 1) return;
    if (!ResolveGlFns()) return;

    GLint prevDraw = 0, prevRead = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING_, &prevDraw);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING_, &prevRead);

    // SOMA renders the complete frame (3D + post-effects + 2D GUI) into its
    // internal main FBO (prevDraw != 0) and only blits to FBO 0 in SwapBuffers().
    GLuint src = (prevDraw != 0) ? (GLuint)prevDraw : g_lastPassFbo;

    GLint vp[4] = {0, 0, 0, 0};
    glGetIntegerv(GL_VIEWPORT, vp);
    int srcW = (g_fullW > 0) ? g_fullW : vp[2];
    int srcH = (g_fullH > 0) ? g_fullH : vp[3];
    QueryFboColorSize(src, &srcW, &srcH);
    if (srcW <= 0 || srcH <= 0) {
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER_, (GLuint)prevRead);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER_, (GLuint)prevDraw);
        return;
    }

    int capW = srcW, capH = srcH;
    if (g_xr.Ready()) g_xr.SwapchainSize(&capW, &capH);
    if (!EnsureEyeTargets(capW, capH)) {
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER_, (GLuint)prevRead);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER_, (GLuint)prevDraw);
        return;
    }

    int sx0 = 0, sy0 = 0, sx1 = srcW, sy1 = srcH;
    if (applyAsymCrop && g_xrOk && g_xr.Ready() && g_xr.View(eye).valid) {
        const XrFovf& f = g_xr.View(eye).fov;
        const float tl = std::tan(f.angleLeft),  tr = std::tan(f.angleRight);
        const float tu = std::tan(f.angleUp),    td = std::tan(f.angleDown);
        const float th = std::max(-tl, tr);
        const float tv = std::max(tu, -td);
        if (th > 1e-4f && tv > 1e-4f) {
            sx0 = (int)std::lround(((tl + th) / (2.0f * th)) * (float)srcW);
            sx1 = (int)std::lround(((tr + th) / (2.0f * th)) * (float)srcW);
            sy0 = (int)std::lround(((td + tv) / (2.0f * tv)) * (float)srcH);
            sy1 = (int)std::lround(((tu + tv) / (2.0f * tv)) * (float)srcH);
            sx0 = std::max(0, std::min(srcW, sx0));
            sx1 = std::max(0, std::min(srcW, sx1));
            sy0 = std::max(0, std::min(srcH, sy0));
            sy1 = std::max(0, std::min(srcH, sy1));
            if (sx1 <= sx0 || sy1 <= sy0) {
                sx0 = 0; sy0 = 0; sx1 = srcW; sy1 = srcH;
            }
        }
    }

    GLboolean wasSrgb = glIsEnabled(0x8DB9 /* GL_FRAMEBUFFER_SRGB */);
    if (wasSrgb) glDisable(0x8DB9);

    if (!g_firstStereoLogged && applyAsymCrop) {
        Log("CaptureEye(%d): srcFbo=%u (%dx%d) crop=(%d,%d)-(%d,%d) -> eye=%dx%d",
            eye, src, srcW, srcH, sx0, sy0, sx1, sy1, g_eyeW, g_eyeH);
    }

    p_glBindFramebuffer(GL_READ_FRAMEBUFFER_, src);
    if (src == 0) glReadBuffer(GL_BACK);
    p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER_, g_eyeFbo[eye]);
    p_glBlitFramebuffer(sx0, sy0, sx1, sy1, 0, 0, g_eyeW, g_eyeH,
                        GL_COLOR_BUFFER_BIT, GL_LINEAR);

    if (wasSrgb) glEnable(0x8DB9);
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER_, (GLuint)prevRead);
    p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER_, (GLuint)prevDraw);

    if (applyAsymCrop && g_cfg.smaa && g_gameplayMode.load()) {
        vrsmaa::Process(g_eyeTex[eye], g_eyeFbo[eye], g_eyeW, g_eyeH, Log);
    }

    g_capturedMask |= (1 << eye);
}

static void CompositeMirror() {
    if (!ResolveGlFns() || !g_eyeFbo[0] || g_capturedMask != 3) return;
    if (g_fullW <= 0 || g_fullH <= 0) return;

    p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER_, 0);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (g_xrOk && g_xr.Ready() && g_eyeTex[0] && g_eyeTex[1] &&
        g_xr.View(0).valid && g_xr.View(1).valid) {
        float bounds[2][4];
        bool ok = true;
        for (int e = 0; e < 2; ++e) {
            const XrFovf& f = g_xr.View(e).fov;
            bounds[e][0] = std::tan(f.angleLeft);
            bounds[e][1] = std::tan(f.angleDown);
            bounds[e][2] = std::tan(f.angleRight);
            bounds[e][3] = std::tan(f.angleUp);
            for (int k = 0; k < 4; ++k) if (!std::isfinite(bounds[e][k])) ok = false;
        }
        if (ok && vrmirror::DrawCombined(g_eyeTex[0], g_eyeTex[1],
                                         bounds[0], bounds[1],
                                         g_fullW, g_fullH, Log)) {
            p_glBindFramebuffer(GL_FRAMEBUFFER_, 0);
            return;
        }
    }

    float srcA = (float)g_eyeW / (float)g_eyeH;
    int dw = g_fullW, dh = (int)(g_fullW / srcA);
    if (dh > g_fullH) { dh = g_fullH; dw = (int)(g_fullH * srcA); }
    int dx = (g_fullW - dw) / 2, dy = (g_fullH - dh) / 2;

    p_glBindFramebuffer(GL_READ_FRAMEBUFFER_, g_eyeFbo[0]);
    p_glBlitFramebuffer(0, 0, g_eyeW, g_eyeH, dx, dy, dx + dw, dy + dh,
                        GL_COLOR_BUFFER_BIT, GL_LINEAR);
    p_glBindFramebuffer(GL_FRAMEBUFFER_, 0);
}

static void CompositeSideBySide() {
    if (!ResolveGlFns() || !g_eyeFbo[0] || g_capturedMask != 3) return;
    if (g_fullW <= 0 || g_fullH <= 0) return;
    const int half = g_fullW / 2;

    for (int e = 0; e < 2; ++e) {
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER_, g_eyeFbo[e]);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER_, 0);
        p_glBlitFramebuffer(0, 0, g_eyeW, g_eyeH,
                            e * half, 0, e * half + half, g_fullH,
                            GL_COLOR_BUFFER_BIT, GL_LINEAR);
    }
    p_glBindFramebuffer(GL_FRAMEBUFFER_, 0);
}

// --------------------------------------------------------- HPL3 engine hooks
using PFN_RenderViewport = void (*)(void* scene, void* viewport, float frameTime, uint32_t flags);
using PFN_RenderScene = void (*)(void* self, float frameTime, void* frustum, void* world,
                                 void* settings, void* target, bool toPost, void* callbacks);
using PFN_SetProj = void (*)(void* self, const float* proj);
using PFN_GetWindowFocus = bool (*)(void* self);
using PFN_SetRelMouse = void (*)(void* self, bool rel);
using PFN_CameraFloat = void (*)(void* camera, float val);
using PFN_CamUpdateMatrices = void (*)(void* camera);
using PFN_InputHandlerUpdate = void (*)(void* self, float dt);
using PFN_BroadcastAnalog    = void (*)(void* luxBase, int analogId, const float* vec3);

struct HplVec3 { float x, y, z; };
using PFN_GetClosestEntity = bool (*)(const float* avStart, const float* avDir,
                                      float afMaxDist, int alInteractType,
                                      bool abCheckLOS, void* apOut);
using PFN_MapHelperClosest = bool (*)(void* mapHelper, const float* avStart, const float* avDir,
                                      float afMaxDist, int alInteractType, bool abCheckLOS,
                                      float* outDist, void** outBody, void** outEntity);
using PFN_EntCanInteract    = bool (*)(void* ent, int interactType, void* body);
using PFN_EntInteractDis    = bool (*)(void* ent);
using PFN_SetGamePaused     = void (*)(bool paused);
using PFN_PlayerChangeState = void (*)(void* player, int state);
using PFN_GetLocalGuiPos    = bool (*)(void* self, HplVec3 avStart, HplVec3 avEnd, float* avOut);
using PFN_ImGuiBegin        = void (*)(void* self, float dt);
using PFN_ImGuiEnd          = void (*)(void* self);
using PFN_ImGuiSendVirtPos  = void (*)(void* self, const float* pos, const float* rel);
using PFN_ImGuiSendAction   = void (*)(void* self, int action, bool down, bool edge);
using PFN_ImGuiDestroy      = void (*)(void* self);
using PFN_EntitySetScaleMul = void (*)(void* entity, const float* scale);
using PFN_EntitySetMatrix   = void (*)(void* entity, const float* mtx);
using PFN_PlayerGetCharBody = void* (*)(void* player);
using PFN_CharBodyAddYaw    = void (*)(void* charBody, float delta);
using PFN_CharBodySetPos    = void (*)(void* charBody, const float* pos, bool smooth);
using PFN_CamSetPos         = void (*)(void* camera, const float* pos);
using PFN_ScriptSetGlobalRet = void (*)(void* script, const void* strPtr);
using PFN_MapCreateEntity   = void (*)(void* map, const void* nameStr, const void* fileStr,
                                       const float* mtx, const float* scale);
using PFN_SetCameraPosAdd   = void (*)(void* player, int type, const float* pos);
using PFN_RunGlobalFunc     = bool (*)(void* script, const void* objStr, const void* clsStr, const void* fnStr);
using PFN_StaticRunGlobal   = bool (*)(const void* objStr, const void* clsStr, const void* fnStr);
using PFN_PostEffectActive  = void (*)(void* self, bool active);
using PFN_PostEffectRender  = void* (*)(void* self, void* inputTex, void* tempFbo);
using PFN_CreateLogicTimer  = void* (*)(void* system, unsigned int rate);
using PFN_NewtonSetLinDamp  = void (*)(const void* body, float damp);
using PFN_NewtonSetAngDamp  = void (*)(const void* body, const float* damp);
using PFN_LoadResDirs       = void (*)(void* resources, const void* fileStr, bool addMain, bool useCache);
using PFN_GetFileSearcher   = void* (*)(void* resources);
using PFN_FileSearcherAdd   = void (*)(void* fileSearcher, const void* wpathStr, bool addToCache, bool replace);
using PFN_MeshIsVisible     = bool (*)(void* meshEntity);
using PFN_GetLightLevel     = float (*)(const float* pos, void* skipLight, float radiusAdd);
using PFN_AddEdgeGlow       = void (*)(void* effectHandler, void* entity, const float* rgba4,
                                       float alpha, float thickness, float lightLimit);

static PFN_RenderViewport    o_RenderViewport    = nullptr;
static PFN_RenderScene       o_RenderScene       = nullptr;
static PFN_SetProj           o_SetProj           = nullptr;
static PFN_GetWindowFocus    o_GetWindowFocus    = nullptr;
static PFN_SetRelMouse       o_SetRelMouse       = nullptr;
static PFN_CameraFloat       o_CamAddYaw         = nullptr;
static PFN_CameraFloat       o_CamSetYaw         = nullptr;
static PFN_CamUpdateMatrices o_CamUpdateMatrices = nullptr;
static PFN_InputHandlerUpdate o_InputHandlerUpdate = nullptr;
static PFN_BroadcastAnalog   p_BroadcastAnalog   = nullptr;
static PFN_GetClosestEntity  o_GetClosestEntity  = nullptr;
static PFN_MapHelperClosest  p_MapHelperClosest  = nullptr;
static PFN_EntCanInteract    p_EntCanInteract    = nullptr;
static PFN_EntInteractDis    p_EntInteractDis    = nullptr;
static PFN_SetGamePaused     o_SetGamePaused     = nullptr;
static PFN_PlayerChangeState o_PlayerChangeState = nullptr;
static PFN_GetLocalGuiPos    o_GetLocalGuiPos    = nullptr;
static PFN_ImGuiBegin        o_ImGuiBegin        = nullptr;
static PFN_ImGuiEnd          o_ImGuiEnd          = nullptr;
static PFN_ImGuiSendVirtPos  o_ImGuiSendVirtPos  = nullptr;
static PFN_ImGuiSendAction   o_ImGuiSendAction   = nullptr;
static PFN_ImGuiDestroy      o_ImGuiDestroy      = nullptr;
static PFN_EntitySetScaleMul o_EntitySetScaleMul = nullptr;
static PFN_EntitySetMatrix   o_EntitySetMatrix   = nullptr;
static PFN_MapCreateEntity   o_MapCreateEntity   = nullptr;
static PFN_SetCameraPosAdd   o_SetCameraPosAdd   = nullptr;
static PFN_RunGlobalFunc     o_RunGlobalFunc     = nullptr;
static PFN_StaticRunGlobal   p_StaticRunGlobal   = nullptr;
static PFN_PostEffectActive  o_PostChromAb       = nullptr;
static PFN_PostEffectActive  o_PostVideoDist     = nullptr;
static PFN_PostEffectRender  o_PostImageTrail    = nullptr;
static PFN_CreateLogicTimer  o_CreateLogicTimer  = nullptr;
static PFN_NewtonSetLinDamp  o_NewtonSetLinDamp  = nullptr;
static PFN_NewtonSetAngDamp  o_NewtonSetAngDamp  = nullptr;
static PFN_LoadResDirs       o_LoadResDirs       = nullptr;
static PFN_GetFileSearcher   p_GetFileSearcher   = nullptr;
static PFN_FileSearcherAdd   p_FileSearcherAdd   = nullptr;
static bool                  g_simRate120Active  = false;
static uint32_t              g_logicTimerCount   = 0;
static PFN_PlayerGetCharBody p_PlayerGetCharBody = nullptr;
static PFN_CharBodyAddYaw    p_CharBodyAddYaw    = nullptr;
static PFN_CharBodySetPos    p_CharBodySetPos    = nullptr;
static PFN_CamSetPos         p_CamSetPos         = nullptr;
static PFN_ScriptSetGlobalRet p_ScriptSetGlobalRet = nullptr;
static PFN_MeshIsVisible     p_MeshIsVisible     = nullptr;
static PFN_GetLightLevel     p_GetLightLevel     = nullptr;
static PFN_AddEdgeGlow       p_AddEdgeGlow       = nullptr;
using PFN_BodyGetJointNum    = int   (*)(void* body);
using PFN_BodyGetJoint       = void* (*)(void* body, int idx);
using PFN_NewtonGetMatrix    = void  (*)(const void* body, float* mtx);
using PFN_NewtonGetMass      = void  (*)(const void* body, float* mass, float* ix, float* iy, float* iz);
static PFN_BodyGetJointNum   p_BodyGetJointNum   = nullptr;
static PFN_BodyGetJoint      p_BodyGetJoint      = nullptr;
static PFN_NewtonGetMatrix   p_NewtonGetMatrix   = nullptr;
static PFN_NewtonGetMass     p_NewtonGetMass     = nullptr;
static void**                p_gpBase            = nullptr;
static void*                 g_playerObj         = nullptr;
static std::atomic<double>   g_scriptedHandsSeenTime{0.0};
static std::atomic<bool>     g_scriptHideHands{false};
static float                 g_handLightSmooth[2] = {0.85f, 0.85f};
static bool                  g_prevAimHover = false;
static bool                  g_prevPhysHold = false;
static bool                  g_prevTermTouch = false;

// Tracked SOMA ePlayerState (0=Normal, 1=Grab, 2=Push, 3=Wheel, 4=Slide, 5=SwingDoor, 6=Lever, 7=Tear,
//                            8=Terminal, 9=HandheldTerminal, 10=Read, 11=Ladder, 12=ClimbLedge,
//                            13=MovingButton, 14=InteractiveCamAnim, 15=Sit, 18=ZoomArea)
static std::atomic<int> g_playerState{0};
static int g_stateLogs = 0;

// Smooth VR closeup pullback for terminals/keypads (state 8) and readables (state 10)
static float g_terminalPullback = 0.32f;
static float g_readPullback     = 0.28f;
static float g_closeupPull      = 0.0f;
static float g_closeupBackDir[3] = {0.0f, 0.0f, 1.0f};
static bool  g_closeupDirCaptured = false;
static float g_lastCamYaw = 0.0f, g_lastCamPitch = 0.0f;

// Last interactable hit from d_GetClosestEntity (used to immediately latch Prop_Grab
// bodies on SetupGrab and bind HPL3 joint frames for SwingDoor/Slide/Lever/Wheel).
static std::mutex g_focusMutex;
static void*      g_lastFocusBody = nullptr;
static void*      g_lastFocusEnt  = nullptr;
static float      g_lastFocusPos[3] = {};
static char       g_lastFocusName[128] = {};

// Latest world-space palm grip poses published from RenderViewport for 120Hz mechanism tracking.
static std::mutex g_liveHandMutex;
static bool       g_liveHandValid[2] = {false, false};
static float      g_liveHandPos[2][3] = {};
static float      g_liveHandRot[2][9] = { {1,0,0, 0,1,0, 0,0,1}, {1,0,0, 0,1,0, 0,0,1} };
static std::atomic<float> g_mechStickX{0.0f};
static std::atomic<float> g_mechStickY{0.0f};

// Physical joint tracker for SwingDoor (5), Slide (4), Lever (6), Wheel (3).
// Drives Windows PlayerState_Interact_RotateBase.hps (z=5/4/3) & Slide.hps (z=5755)
// directly inside d_InputHandlerUpdate at full 120Hz logic rate.
struct MechTrack {
    bool        active        = false;
    int         state         = 0;
    int         hand          = 1;
    const void* rawNewton     = nullptr;
    float       pivot[3]      = {};
    float       pin[3]        = {0.0f, 1.0f, 0.0f};
    float       focusPos[3]   = {};
    float       localAnchor[3]= {};
    float       handStart[3]  = {};
    float       prevHand[3]   = {};
    float       prevRotRM[9]  = {1,0,0, 0,1,0, 0,0,1};
    float       baseHandAlong = 0.0f;
    float       baseBodyAlong = 0.0f;
    float       baseAngle     = 0.0f;
    bool        baseAngleOk   = false;
    float       mass          = 10.0f;
};
static std::mutex        g_mechMutex;
static MechTrack         g_mech{};
static std::atomic<bool> g_mechActive{false};

static void StopMechTrack() {
    std::lock_guard<std::mutex> lk(g_mechMutex);
    g_mech = {};
    g_mechActive.store(false, std::memory_order_release);
}

static void StartMechTrack(int state) {
    if (state != 3 && state != 4 && state != 5 && state != 6) {
        StopMechTrack();
        return;
    }
    void* body = nullptr;
    float focus[3] = {};
    {
        std::lock_guard<std::mutex> lk(g_focusMutex);
        body = g_lastFocusBody;
        std::memcpy(focus, g_lastFocusPos, sizeof(focus));
    }
    if (!body || !p_BodyGetJointNum || !p_BodyGetJoint || !p_NewtonGetMatrix) {
        StopMechTrack();
        return;
    }
    if (p_BodyGetJointNum(body) <= 0) {
        StopMechTrack();
        return;
    }
    void* joint = p_BodyGetJoint(body, 0);
    const void* rawNewton = *(const void* const*)((const uint8_t*)body + 0x290);
    if (!joint || !rawNewton) {
        StopMechTrack();
        return;
    }
    bool handOk = false;
    float hPos[3] = {}, hRot[9] = {1,0,0, 0,1,0, 0,0,1};
    {
        std::lock_guard<std::mutex> lk(g_liveHandMutex);
        handOk = g_liveHandValid[1];
        if (handOk) {
            std::memcpy(hPos, g_liveHandPos[1], sizeof(hPos));
            std::memcpy(hRot, g_liveHandRot[1], sizeof(hRot));
        }
    }
    if (!handOk) {
        StopMechTrack();
        return;
    }

    // Verified Linux iPhysicsJoint offsets: +0xc8 GetPinDir(), +0xd4 GetPivotPoint()
    const float* jPin   = (const float*)((const uint8_t*)joint + 0xc8);
    const float* jPivot = (const float*)((const uint8_t*)joint + 0xd4);
    float pin[3] = { jPin[0], jPin[1], jPin[2] };
    float plen = std::sqrt(pin[0]*pin[0] + pin[1]*pin[1] + pin[2]*pin[2]);
    if (!std::isfinite(plen) || plen < 1e-4f) {
        StopMechTrack();
        return;
    }
    pin[0] /= plen; pin[1] /= plen; pin[2] /= plen;

    float bm[16] = {};
    p_NewtonGetMatrix(rawNewton, bm);
    float d[3] = { focus[0] - bm[12], focus[1] - bm[13], focus[2] - bm[14] };
    float localA[3] = {
        d[0]*bm[0] + d[1]*bm[1] + d[2]*bm[2],
        d[0]*bm[4] + d[1]*bm[5] + d[2]*bm[6],
        d[0]*bm[8] + d[1]*bm[9] + d[2]*bm[10]
    };
    float mass = 10.0f, ix = 0, iy = 0, iz = 0;
    if (p_NewtonGetMass) p_NewtonGetMass(rawNewton, &mass, &ix, &iy, &iz);

    MechTrack m{};
    m.active    = true;
    m.state     = state;
    m.hand      = 1;
    m.rawNewton = rawNewton;
    m.pivot[0]  = jPivot[0]; m.pivot[1] = jPivot[1]; m.pivot[2] = jPivot[2];
    m.pin[0]    = pin[0];    m.pin[1]   = pin[1];    m.pin[2]   = pin[2];
    std::memcpy(m.focusPos, focus, sizeof(focus));
    std::memcpy(m.localAnchor, localA, sizeof(localA));
    std::memcpy(m.handStart, hPos, sizeof(hPos));
    std::memcpy(m.prevHand, hPos, sizeof(hPos));
    std::memcpy(m.prevRotRM, hRot, sizeof(hRot));
    m.baseHandAlong = hPos[0]*pin[0] + hPos[1]*pin[1] + hPos[2]*pin[2];
    m.baseBodyAlong = bm[12]*pin[0] + bm[13]*pin[1] + bm[14]*pin[2];
    m.mass = (mass > 0.0f && std::isfinite(mass)) ? mass : 10.0f;

    {
        std::lock_guard<std::mutex> lk(g_mechMutex);
        g_mech = m;
    }
    g_mechActive.store(true, std::memory_order_release);
}

static void LatchLastFocusGrab() {
    void* body = nullptr;
    char name[128] = {};
    {
        std::lock_guard<std::mutex> lk(g_focusMutex);
        body = g_lastFocusBody;
        std::memcpy(name, g_lastFocusName, sizeof(name));
    }
    if (!body) return;
    const void* rawNewton = *(const void* const*)((const uint8_t*)body + 0x290);
    if (!rawNewton) return;
    vrphys::LatchGrabStateBody(body, rawNewton, name, 1);
}

static void d_PlayerChangeState(void* player, int state) {
    if (player) g_playerObj = player;
    int prev = g_playerState.exchange(state, std::memory_order_acq_rel);
    vrphys::SetGrabStateActive(state == 1);
    if (state == 1 && !vrphys::IsHolding()) {
        LatchLastFocusGrab();
    }
    if (state == 3 || state == 4 || state == 5 || state == 6) {
        StartMechTrack(state);
    } else if (prev == 3 || prev == 4 || prev == 5 || prev == 6) {
        StopMechTrack();
    }
    if (prev != state) {
        g_outlineEntity = nullptr;
        if (state == 8 || state == 10 || state == 18) {
            // Lock world-space pullback axis at entry so turning your head has zero swimming.
            const float yaw = g_lastCamYaw;
            const float pitch = (state == 10) ? g_lastCamPitch : 0.0f;
            const float cp = std::cos(pitch), sp = std::sin(pitch);
            g_closeupBackDir[0] = std::sin(yaw) * cp;
            g_closeupBackDir[1] = -sp;
            g_closeupBackDir[2] = std::cos(yaw) * cp;
            g_closeupDirCaptured = true;
        }
        if (g_stateLogs < 32) {
            ++g_stateLogs;
            Log("Player state: %d -> %d (6DOF grab=%d)", prev, state, state == 1 ? 1 : 0);
        }
    }
    if (o_PlayerChangeState) o_PlayerChangeState(player, state);
}

// Right-hand world-space aim state for hand-anchored interaction & 3D laser pointer
static std::mutex          g_aimMutex;
static bool                g_handAimEnabled = true;
static bool                g_handAimValid   = false;
static float               g_handAimOrigin[3] = {};
static float               g_handAimDir[3]    = {0.0f, 0.0f, -1.0f};
static float               g_handPalmPos[3]   = {};
static bool                g_handPalmValid    = false;
static bool                g_aimHasTarget     = false;
static bool                g_aimDirectTouch   = false;
static float               g_aimHitDist       = 1.5f;
static int                 g_handAimLogs      = 0;

static int g_termRayLogs = 0;

static bool d_GetLocalGuiPos(void* self, HplVec3 avStart, HplVec3 avEnd, float* avOut) {
    if (g_xrOk && g_xr.Ready() && g_gameplayMode.load()) {
        // 0) Direct swept fingertip touch on published VRTERM surface (shared terminal_sweep_hr.inc)
        float touchVirt[2] = {};
        if (avOut && vrinteract::GetTerminalTouchState(touchVirt, nullptr)) {
            avOut[0] = touchVirt[0];
            avOut[1] = touchVirt[1];
            std::lock_guard<std::mutex> lk(g_aimMutex);
            g_aimHasTarget   = true;
            g_aimDirectTouch = true;
            g_aimHitDist     = 0.15f;
            return true;
        }
    }
    if (g_handAimEnabled && g_xrOk && g_xr.Ready() && g_gameplayMode.load()) {
        bool valid = false, palmValid = false;
        float origin[3], dir[3], palm[3];
        {
            std::lock_guard<std::mutex> lk(g_aimMutex);
            valid     = g_handAimValid;
            palmValid = g_handPalmValid;
            std::memcpy(origin, g_handAimOrigin, sizeof(origin));
            std::memcpy(dir,    g_handAimDir,    sizeof(dir));
            std::memcpy(palm,   g_handPalmPos,   sizeof(palm));
        }
        if (valid) {
            bool hit = false;
            bool touch = false;
            // 1) Direct fingertip/hand touch probe (<= 0.15m from palm)
            if (palmValid) {
                HplVec3 ts{ palm[0] - dir[0]*0.03f, palm[1] - dir[1]*0.03f, palm[2] - dir[2]*0.03f };
                HplVec3 te{ palm[0] + dir[0]*0.12f, palm[1] + dir[1]*0.12f, palm[2] + dir[2]*0.12f };
                if (o_GetLocalGuiPos(self, ts, te, avOut)) {
                    hit = true;
                    touch = true;
                }
            }
            // 2) Fallback to right-hand 3D laser ray
            if (!hit && g_terminalLaserEnabled) {
                HplVec3 s{ origin[0], origin[1], origin[2] };
                HplVec3 e{ origin[0] + dir[0] * 4.0f, origin[1] + dir[1] * 4.0f, origin[2] + dir[2] * 4.0f };
                hit = o_GetLocalGuiPos(self, s, e, avOut);
            }
            if (touch && !g_prevTermTouch) {
                g_xr.PulseHaptic(1, 0.14f, 0.015f);
            }
            g_prevTermTouch = touch;
            {
                std::lock_guard<std::mutex> lk(g_aimMutex);
                g_aimHasTarget   = hit;
                g_aimDirectTouch = touch;
                g_aimHitDist     = 2.0f;
            }
            if (hit && g_termRayLogs < 6 && avOut) {
                ++g_termRayLogs;
                Log("3D terminal hand %s hit -> local=(%.1f, %.1f)",
                    touch ? "touch" : "laser", avOut[0], avOut[1]);
            }
            return hit;
        }
    }
    return o_GetLocalGuiPos(self, avStart, avEnd, avOut);
}

static void d_ImGuiBegin(void* self, float dt) {
    if (o_ImGuiBegin) o_ImGuiBegin(self, dt);
    if (g_inputMode.load(std::memory_order_acquire) == 0) {
        vrinteract::OnImGuiBegin(self, dt, o_ImGuiSendVirtPos, o_ImGuiSendAction);
    }
}

static void d_ImGuiEnd(void* self) {
    vrinteract::OnImGuiEnd(self);
    // Suppress the misplaced 2D screen-space HUD cursor (cGuiSet::mbIs3D == 0)
    // on registered terminal GUIs and while focused on a 3D world-space terminal/keypad.
    const int pState = g_playerState.load(std::memory_order_relaxed);
    if (self && g_xrOk && g_xr.Ready() && g_gameplayMode.load() &&
        g_inputMode.load(std::memory_order_acquire) == 0 &&
        (pState == 8 || pState == 9 || vrinteract::IsRegisteredTerminalGui(self))) {
        uint8_t* guiSet = *(uint8_t**)((uint8_t*)self + 0x18);
        if ((guiSet && guiSet[0x111] == 0) || vrinteract::IsRegisteredTerminalGui(self)) {
            uint8_t* drawMouse = (uint8_t*)self + 0x648;
            uint8_t saved = *drawMouse;
            *drawMouse = 0;
            o_ImGuiEnd(self);
            *drawMouse = saved;
            return;
        }
    }
    o_ImGuiEnd(self);
}

static void d_ImGuiSendVirtPos(void* self, const float* pos, const float* rel) {
    if (g_inputMode.load(std::memory_order_acquire) == 0 &&
        vrinteract::HandleImGuiSendVirtPos(self)) {
        return; // Swallowed VRGUI/C or VRGUI/R (0,0) handshake or owned VR terminal frame.
    }
    o_ImGuiSendVirtPos(self, pos, rel);
    // When our 3D hand-laser hook (d_GetLocalGuiPos) drives mvMousePos without
    // raw SDL mouse motion, SOMA passes rel=(0,0) into cImGui::mvMouseRel (+0x4084).
    // Terminal apps like the comm-center radar tuner gate updates on
    // ImGui_GetMouseRel().Length() > 0.01f, so synthesize mvMouseRel from the
    // virtual cursor delta whenever raw rel is zero.
    if (self && g_xrOk && g_xr.Ready() && g_gameplayMode.load() && g_handAimEnabled) {
        uint8_t* p = (uint8_t*)self;
        float rx = *(const float*)(p + 0x4084);
        float ry = *(const float*)(p + 0x4088);
        if (std::fabs(rx) < 1e-4f && std::fabs(ry) < 1e-4f) {
            float curX  = *(const float*)(p + 0x4074);
            float curY  = *(const float*)(p + 0x4078);
            float prevX = *(const float*)(p + 0x407c);
            float prevY = *(const float*)(p + 0x4080);
            float dx = curX - prevX;
            float dy = curY - prevY;
            if (std::isfinite(dx) && std::isfinite(dy) &&
                std::fabs(dx) < 500.0f && std::fabs(dy) < 500.0f) {
                *(float*)(p + 0x4084) = dx;
                *(float*)(p + 0x4088) = dy;
            }
        }
    }
}

static void d_ImGuiSendAction(void* self, int action, bool down, bool edge) {
    if (g_inputMode.load(std::memory_order_acquire) == 0 &&
        vrinteract::ShouldSwallowImGuiAction(self, action, down)) {
        return;
    }
    if (o_ImGuiSendAction) o_ImGuiSendAction(self, action, down, edge);
}

static void d_ImGuiDestroy(void* self) {
    vrinteract::OnImGuiDestroy(self);
    if (o_ImGuiDestroy) o_ImGuiDestroy(self);
}

static void d_EntitySetScaleMul(void* entity, const float* scale) {
    // PlayerState_Interact_Read.hps shrinks readable props to gvReadableScale=(0.5,0.5,0.5)
    // for flatscreen closeups. Keep 1:1 real-world scale in stereo VR.
    if (g_xrOk && scale &&
        std::fabs(scale[0] - 0.5f) < 0.001f &&
        std::fabs(scale[1] - 0.5f) < 0.001f &&
        std::fabs(scale[2] - 0.5f) < 0.001f) {
        const float one[3] = { 1.0f, 1.0f, 1.0f };
        o_EntitySetScaleMul(entity, one);
        return;
    }
    o_EntitySetScaleMul(entity, scale);
}

static void d_MapCreateEntity(void* map, const void* nameStr, const void* fileStr,
                              const float* mtx, const float* scale) {
    if (nameStr && fileStr) {
        // GCC 4.8 COW std::string stores char* _M_p directly at offset 0.
        const char* name = *(const char* const*)nameStr;
        const char* file = *(const char* const*)fileStr;
        if (name && file && std::strncmp(name, "PlayerHands_", 12) == 0) {
            vrhands::HandFamily fam = vrhands::HandFamily::Human;
            if (std::strstr(file, "deepsea_mutilated"))      fam = vrhands::HandFamily::DeepSeaMutilated;
            else if (std::strstr(file, "hands_deepsea"))     fam = vrhands::HandFamily::DeepSea;
            else if (std::strstr(file, "hands_diving"))      fam = vrhands::HandFamily::Diving;
            else if (std::strstr(file, "hands_human"))       fam = vrhands::HandFamily::Human;
            vrhands::SetHandFamily(fam);
            Log("Story hand model detected: %s (%s) -> family %d", name, file, (int)fam);
        }
    }
    o_MapCreateEntity(map, nameStr, fileStr, mtx, scale);
}

static void d_EntitySetMatrix(void* entity, const float* mtx) {
    // PlayerHandsHandler.hps scales non-fullscale scripted first-person arms ("PlayerHands_*")
    // to 0.25x and offsets them by 0.25x from the camera for flatscreen wall avoidance.
    // Restore 1:1 real-world human scale and camera-relative offset in stereo VR, and detect
    // when scripted arms are visibly animating so our VR hands auto-hide (Windows VRSCENE H parity).
    if (g_xrOk && entity && mtx) {
        const char* name = *(const char* const*)((const uint8_t*)entity + 0xb0);
        if (name && std::strncmp(name, "PlayerHands_", 12) == 0) {
            if (p_MeshIsVisible) {
                using GetMeshFn = void* (*)(void*);
                void** vtbl = *(void***)entity;
                void* mesh = vtbl ? ((GetMeshFn)vtbl[0xe8 / sizeof(void*)])(entity) : nullptr;
                if (mesh && p_MeshIsVisible(mesh)) {
                    g_scriptedHandsSeenTime.store(NowSec(), std::memory_order_release);
                }
            }
            float sx = std::sqrt(mtx[0]*mtx[0] + mtx[1]*mtx[1] + mtx[2]*mtx[2]);
            if (sx > 0.20f && sx < 0.30f) {
                float fixed[16];
                std::memcpy(fixed, mtx, sizeof(fixed));
                float inv = 1.0f / sx;
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c)
                        fixed[r * 4 + c] *= inv;
                if (g_oCamPosValid) {
                    float dx = fixed[3]  - g_oCamPos[0];
                    float dy = fixed[7]  - g_oCamPos[1];
                    float dz = fixed[11] - g_oCamPos[2];
                    if (dx*dx + dy*dy + dz*dz < 0.25f * 0.25f) {
                        fixed[3]  = g_oCamPos[0] + dx * inv;
                        fixed[7]  = g_oCamPos[1] + dy * inv;
                        fixed[11] = g_oCamPos[2] + dz * inv;
                    }
                }
                o_EntitySetMatrix(entity, fixed);
                return;
            }
        }
    }
    o_EntitySetMatrix(entity, mtx);
}

static float HalfDampingFor120Hz(float d) {
    // Exact stable form from source/simulation_rate_gd.h: 1 - sqrt(1 - d) = d / (1 + sqrt(1 - d)).
    if (!(d > 0.0f && d < 1.0f)) return d;
    return d / (1.0f + std::sqrt(1.0f - d));
}

static void* d_CreateLogicTimer(void* system, unsigned int rate) {
    if (g_logicTimerCount++ == 0 && rate == 60u && g_cfg.simRate == 120) {
        void* t = o_CreateLogicTimer(system, 120u);
        if (t) {
            g_simRate120Active = true;
            Log("Experimental 120 Hz simulation active: cSystem::CreateLogicTimer(60 -> 120)");
            return t;
        }
    }
    return o_CreateLogicTimer(system, rate);
}

static void d_NewtonSetLinDamp(const void* body, float damp) {
    if (g_simRate120Active) damp = HalfDampingFor120Hz(damp);
    o_NewtonSetLinDamp(body, damp);
}

static void d_NewtonSetAngDamp(const void* body, const float* damp) {
    if (g_simRate120Active && damp) {
        float adj[3] = {
            HalfDampingFor120Hz(damp[0]),
            HalfDampingFor120Hz(damp[1]),
            HalfDampingFor120Hz(damp[2])
        };
        o_NewtonSetAngDamp(body, adj);
        return;
    }
    o_NewtonSetAngDamp(body, damp);
}

static void d_LoadResDirs(void* resources, const void* fileStr, bool addMain, bool useCache) {
    o_LoadResDirs(resources, fileStr, addMain, useCache);
    if (!g_menuOverlayEnabled || !resources || !p_GetFileSearcher || !p_FileSearcherAdd) return;
    void* fs = p_GetFileSearcher(resources);
    if (!fs) return;
    const char* assetDir = getenv("HPL3VR_ASSETS_DIR");
    if (!assetDir || !assetDir[0]) return;

    // Non-destructively overlay all SOMA-VR runtime assets (core shaders, scripts,
    // entities, graphics, and campaign map overrides) in memory via cFileSearcher::AddFile
    // without modifying SOMA's Steam installation directory.
    // Canonicalize paths first: cFileSearcher::AddFile records the input directory length
    // before cPlatform::GetFullFilePath (realpath) collapses ".."/symlinks, which causes
    // cString::SubW to throw std::out_of_range on duplicate filenames (e.g. lab_env.dds).
    static const char* kOverlaySubdirs[] = { "core", "script", "entities", "graphics", "maps" };
    int added = 0;
    std::error_code ec;
    std::filesystem::path assetRoot = std::filesystem::canonical(assetDir, ec);
    if (ec) {
        ec.clear();
        assetRoot = std::filesystem::weakly_canonical(assetDir, ec);
        if (ec) { ec.clear(); assetRoot = assetDir; }
    }
    for (const char* sub : kOverlaySubdirs) {
        std::filesystem::path dir = assetRoot / sub;
        if (!std::filesystem::is_directory(dir, ec)) { ec.clear(); continue; }
        for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_regular_file(ec)) { ec.clear(); continue; }
            std::filesystem::path canon = std::filesystem::canonical(it->path(), ec);
            if (ec) { ec.clear(); canon = it->path(); }
            std::string full = canon.string();
            if (full.size() >= 1020) continue;
            CowStringBuf<wchar_t, 1024> ws(full.c_str());
            p_FileSearcherAdd(fs, ws.stdStrPtr(), false, true);
            ++added;
        }
        ec.clear();
    }
    if (added > 0) {
        Log("Mounted %d non-destructive runtime overlay files from %s", added, assetRoot.c_str());
    }
}

static void d_PostChromAb(void* self, bool active) {
    bool hide = g_cfg.hideDistortion || ((g_hideEffectMask & 2) != 0);
    o_PostChromAb(self, (g_xrOk && hide) ? false : active);
}
static void d_PostVideoDist(void* self, bool active) {
    bool hide = g_cfg.hideDistortion || ((g_hideEffectMask & 1) != 0);
    o_PostVideoDist(self, (g_xrOk && hide) ? false : active);
}
static void* d_PostImageTrail(void* self, void* inputTex, void* tempFbo) {
    bool hide = g_cfg.hideDistortion || ((g_hideEffectMask & 4) != 0);
    if (g_xrOk && hide) return inputTex;
    return o_PostImageTrail(self, inputTex, tempFbo);
}

static void d_SetCameraPosAdd(void* player, int type, const float* pos) {
    // Suppress translational head-bob (eCameraAddType_Bob == 1) and screen shake
    // (eCameraAddType_Shake == 2) in VR for comfort parity with Windows.
    if (g_xrOk && g_cfg.hideShake && (type == 1 || type == 2)) {
        const float zero[3] = { 0.0f, 0.0f, 0.0f };
        o_SetCameraPosAdd(player, type, zero);
        return;
    }
    o_SetCameraPosAdd(player, type, pos);
}

extern "C" int S26AudioStatus(void);
static int g_audioMode = 2; // 0=off, 1=HMD listener, 2=HMD listener + Steam Audio HRTF

static uint64_t* p_texGpuBudget = nullptr;
static bool      g_texBudgetOwned = false;

static void ApplyTextureBudgetPolicy(bool enable) {
    if (!p_texGpuBudget) {
        p_texGpuBudget = (uint64_t*)dlsym(RTLD_DEFAULT, "_ZN3hpl15cTextureManager22mlStreamGpuMemoryLimitE");
    }
    if (!p_texGpuBudget) return;
    if (enable) {
        if (*p_texGpuBudget == 0x40000000ULL) {
            *p_texGpuBudget = 0x60000000ULL;
            g_texBudgetOwned = true;
            Log("Texture Budget Boost: mlStreamGpuMemoryLimit 1024 -> 1536 MiB");
        }
    } else if (g_texBudgetOwned) {
        if (*p_texGpuBudget == 0x60000000ULL) {
            *p_texGpuBudget = 0x40000000ULL;
            Log("Texture Budget Boost: restored mlStreamGpuMemoryLimit -> 1024 MiB");
        }
        g_texBudgetOwned = false;
    }
}

// Roomscale collision stepping (matching source/roomscale_hr.inc + roomscale_commit_ie.inc).
static uint64_t g_roomLastFrame = UINT64_MAX;
static uint32_t g_roomEpoch = 0;
static uint32_t g_roomNeutralEpoch = 0;
static bool  g_roomPending = false;
static bool  g_roomApplied = false;
static bool  g_roomSuspend = true;
static bool  g_roomHaveSample = false;
static float g_roomNeutral[2] = {0.0f, 0.0f};
static float g_roomLastHead[2] = {0.0f, 0.0f};
static float g_roomOriginSnap[3] = {0.0f, 0.0f, 0.0f};
static float g_roomBasisX[3] = {1.0f, 0.0f, 0.0f};
static float g_roomBasisZ[3] = {0.0f, 0.0f, 1.0f};
static int   g_roomLogs = 0;

static bool ApplyRoomscaleStep(const float d[3]) {
    if (!p_CharBodySetPos || !p_CamSetPos) return false;
    void* player = g_playerObj;
    if (!player && p_gpBase && *p_gpBase) player = *(void**)((uint8_t*)(*p_gpBase) + 0x120);
    if (!player || !p_PlayerGetCharBody) return false;
    uint8_t* c = (uint8_t*)p_PlayerGetCharBody(player);
    if (!c) return false;
    void* cam = *(void**)(c + 0x190);
    if (!cam || cam != g_cameraObj) return false;

    // Validate and collect all nodes from GCC 4.8 std::list<cVector3f> camera/entity history
    // lists (iCharacterBody + 0x1b0 and + 0x260) BEFORE mutating anything.
    float* pts[256];
    size_t count = 0;
    const ptrdiff_t lists[2] = { 0x1b0, 0x260 };
    for (int l = 0; l < 2; ++l) {
        uint8_t* sentinel = c + lists[l];
        uint8_t* node = *(uint8_t**)sentinel;
        uint8_t* prev = sentinel;
        size_t steps = 0;
        while (node && node != sentinel) {
            if (++steps > 128 || count >= 256) return false;
            if (*(uint8_t**)(node + 8) != prev) return false;
            float* v = (float*)(node + 16);
            for (int k = 0; k < 3; ++k) if (!std::isfinite(v[k]) || std::fabs(v[k]) > 1e6f) return false;
            pts[count++] = v;
            prev = node;
            node = *(uint8_t**)node;
        }
        if (node != sentinel || *(uint8_t**)(sentinel + 8) != prev) return false;
    }

    float* pPos  = (float*)(c + 0x4c);
    float* pLast = (float*)(c + 0x58);
    float* pCam  = (float*)((uint8_t*)cam + off::kCamPos);
    float newPos[3], newLast[3], newCam[3];
    for (int k = 0; k < 3; ++k) {
        if (!std::isfinite(pPos[k]) || !std::isfinite(pLast[k]) || !std::isfinite(pCam[k])) return false;
        newPos[k]  = pPos[k]  + d[k];
        newLast[k] = pLast[k] + d[k];
        newCam[k]  = pCam[k]  + d[k];
    }

    for (size_t i = 0; i < count; ++i) {
        pts[i][0] += d[0];
        pts[i][1] += d[1];
        pts[i][2] += d[2];
    }
    *(void**)(c + 0x190) = nullptr;
    p_CharBodySetPos(c, newPos, true);
    pLast[0] = newLast[0]; pLast[1] = newLast[1]; pLast[2] = newLast[2];
    *(void**)(c + 0x190) = cam;
    p_CamSetPos(cam, newCam);
    return true;
}

static bool HandleRoomscaleToken(void* script, const char* cls, const char* fn) {
    if (std::strcmp(fn, "RESET") == 0) {
        g_roomPending = false;
        g_roomSuspend = true;
        return true;
    }
    const bool active = g_xrOk && g_xr.Ready() && g_xrOriginSet && g_gameplayMode.load() &&
                        !g_pausedInGame && !g_scriptHideHands.load(std::memory_order_acquire) &&
                        g_xr.View(0).valid && g_xr.View(1).valid;
    if (!active) {
        g_roomPending = false;
        g_roomSuspend = true;
        return false;
    }

    if (std::strcmp(fn, "QUERY") == 0) {
        const uint64_t f = g_stereoFrames.load(std::memory_order_relaxed);
        if (f == g_roomLastFrame || !script || !p_ScriptSetGlobalRet) return false;
        const uint64_t gap = (g_roomLastFrame == UINT64_MAX) ? 99 : (f - g_roomLastFrame);
        g_roomLastFrame = f;
        g_roomPending = false;
        g_roomApplied = false;

        const float hx = 0.5f * (g_xr.View(0).pose.position.x + g_xr.View(1).pose.position.x);
        const float hz = 0.5f * (g_xr.View(0).pose.position.z + g_xr.View(1).pose.position.z);
        float dx = hx - g_xrOrigin[0];
        float dz = hz - g_xrOrigin[2];
        if (!std::isfinite(dx) || !std::isfinite(dz) || std::fabs(dx) > 32.0f || std::fabs(dz) > 32.0f) {
            g_roomSuspend = true;
            g_roomHaveSample = false;
            return false;
        }
        if (g_roomNeutralEpoch != g_recenterEpoch) {
            g_roomNeutral[0] = g_roomNeutral[1] = 0.0f;
            g_roomHaveSample = false;
            g_roomNeutralEpoch = g_recenterEpoch;
        }
        const float jump = std::hypot(hx - g_roomLastHead[0], hz - g_roomLastHead[1]);
        const bool discontinuity = g_roomHaveSample && (gap > 4 || jump > 0.50f);
        g_roomLastHead[0] = hx;
        g_roomLastHead[1] = hz;
        g_roomHaveSample = true;
        if (g_roomSuspend || discontinuity) {
            g_roomNeutral[0] = dx;
            g_roomNeutral[1] = dz;
            g_roomSuspend = false;
            return false;
        }

        dx -= g_roomNeutral[0];
        dz -= g_roomNeutral[1];
        const float len = std::hypot(dx, dz);
        if (!std::isfinite(len) || len <= 1e-5f) return false;
        float dist = len * g_worldScale;
        if (dist > 0.10f) dist = 0.10f;
        const float s = dist / len;
        const float cy = std::cos(g_curPlayerYaw), sy = std::sin(g_curPlayerYaw);
        const float wx = ( cy * dx + sy * dz) * s;
        const float wz = (-sy * dx + cy * dz) * s;

        char vbuf[96];
        std::snprintf(vbuf, sizeof(vbuf), "%.6f 0 %.6f", wx, wz);
        CowStringBuf<char, 96> retStr(vbuf);
        p_ScriptSetGlobalRet(script, retStr.stdStrPtr());

        g_roomBasisX[0] =  cy * g_worldScale; g_roomBasisX[1] = 0.0f; g_roomBasisX[2] = -sy * g_worldScale;
        g_roomBasisZ[0] =  sy * g_worldScale; g_roomBasisZ[1] = 0.0f; g_roomBasisZ[2] =  cy * g_worldScale;
        g_roomOriginSnap[0] = g_xrOrigin[0];
        g_roomOriginSnap[1] = g_xrOrigin[1];
        g_roomOriginSnap[2] = g_xrOrigin[2];
        g_roomEpoch = g_recenterEpoch;
        g_roomPending = true;
        return true;
    }

    const bool isApply = (std::strcmp(fn, "APPLY") == 0);
    const bool isAck   = (std::strcmp(fn, "ACK") == 0);
    if ((!isApply && !isAck) || !g_roomPending) return false;
    if (isAck) g_roomPending = false;
    if (g_roomEpoch != g_recenterEpoch) return false;
    if (g_xrOrigin[0] != g_roomOriginSnap[0] || g_xrOrigin[2] != g_roomOriginSnap[2]) return false;

    float d[3] = {0.0f, 0.0f, 0.0f};
    if (!cls || std::sscanf(cls, "%f,%f,%f", &d[0], &d[1], &d[2]) != 3) return false;
    if (!std::isfinite(d[0]) || !std::isfinite(d[1]) || !std::isfinite(d[2])) return false;
    if (std::fabs(d[1]) > 0.0001f || std::hypot(d[0], d[2]) > 0.101f) return false;

    if (isApply) {
        if (g_roomApplied) return false;
        g_roomApplied = ApplyRoomscaleStep(d);
        return g_roomApplied;
    }

    const float norm = g_roomBasisX[0]*g_roomBasisX[0] + g_roomBasisX[2]*g_roomBasisX[2];
    if (norm < 0.24f) return false;
    g_xrOrigin[0] += (d[0]*g_roomBasisX[0] + d[2]*g_roomBasisX[2]) / norm;
    g_xrOrigin[2] += (d[0]*g_roomBasisZ[0] + d[2]*g_roomBasisZ[2]) / norm;
    if (g_roomLogs < 4) {
        ++g_roomLogs;
        Log("Roomscale step committed #%d: d=(%.3f,%.3f) origin=(%.3f,%.3f)",
            g_roomLogs, d[0], d[2], g_xrOrigin[0], g_xrOrigin[2]);
    }
    return true;
}

static void SetScriptReturnVec3(void* script, const float v[3]) {
    if (!script || !p_ScriptSetGlobalRet) return;
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%.6f %.6f %.6f", v[0], v[1], v[2]);
    CowStringBuf<char, 96> s(buf);
    p_ScriptSetGlobalRet(script, s.stdStrPtr());
}

// VRBIND remappable controller button map (7 roles -> source 0..13, or 14=Unassigned).
// Roles: 0=Jump/Accept, 1=Run/Back, 2=Pause, 3=CenterCamera, 4=Crouch, 5=HandRebase, 6=RecallOmni
static int  g_bindMap[7] = { 0, 1, 2, 3, 4, 5, 14 };
static int  g_bindListenRole = -1;
static bool g_bindWaitRelease = false;
static int  g_bindPropRole = -1;
static int  g_bindPropSrc  = -1;
static bool g_bindChanged  = false;
static bool g_bindSuppress = false;
static bool g_bindRole6Touched = false;

static void BindSwapRole(int role, int src, bool userExplicit = true) {
    if (role < 0 || role >= 7 || src < 0 || src > 14) return;
    if (role == 6 && (userExplicit || src != 14)) g_bindRole6Touched = true;
    int prev = g_bindMap[role];
    if (prev == src) return;
    if (src < 14) {
        for (int i = 0; i < 7; ++i) {
            if (i != role && g_bindMap[i] == src) {
                g_bindMap[i] = prev;
                break;
            }
        }
    }
    g_bindMap[role] = src;
    if (userExplicit) {
        g_bindChanged = true;
        g_bindSuppress = true;
    }
}

// Optional OpenXR Eye Gaze bridge state (matching source/eye_bridge_s.inc).
static uint32_t g_eyeOptions = 3u; // bit0=Env, bit1=AI, bit2=Flashlight, bit3=ExtraDistortion
static float    g_eyeOriginW[3] = {};
static float    g_eyeDirW[3]    = {0.0f, 0.0f, -1.0f};
static float    g_eyeLocal[3]   = {0.0f, 0.0f, -1.0f};
static bool     g_eyeReadValid  = false;

static bool RefreshEyeGazeWorld() {
    g_eyeReadValid = false;
    if (!g_xrOk || !g_xr.Ready() || !g_gameplayMode.load() || !g_hmdCamMatrixValid) return false;
    const xrs::InputState& in = g_xr.Input();
    if (!in.eyeValid) return false;

    auto qRot = [](const XrQuaternionf& q, const float v[3], float o[3]) {
        float tx = 2.0f * (q.y * v[2] - q.z * v[1]);
        float ty = 2.0f * (q.z * v[0] - q.x * v[2]);
        float tz = 2.0f * (q.x * v[1] - q.y * v[0]);
        o[0] = v[0] + q.w * tx + (q.y * tz - q.z * ty);
        o[1] = v[1] + q.w * ty + (q.z * tx - q.x * tz);
        o[2] = v[2] + q.w * tz + (q.x * ty - q.y * tx);
    };
    const XrQuaternionf invH = {
        -in.eyeHeadPose.orientation.x, -in.eyeHeadPose.orientation.y,
        -in.eyeHeadPose.orientation.z,  in.eyeHeadPose.orientation.w
    };
    const float fwd[3] = { 0.0f, 0.0f, -1.0f };
    float rawDir[3], localDir[3];
    qRot(in.eyePose.orientation, fwd, rawDir);
    qRot(invH, rawDir, localDir);

    float off[3] = {
        in.eyePose.position.x - in.eyeHeadPose.position.x,
        in.eyePose.position.y - in.eyeHeadPose.position.y,
        in.eyePose.position.z - in.eyeHeadPose.position.z
    };
    if (std::sqrt(off[0]*off[0] + off[1]*off[1] + off[2]*off[2]) > 0.20f) return false;
    float offLocal[3];
    qRot(invH, off, offLocal);

    const float* M = g_hmdCamMatrix;
    for (int r = 0; r < 3; ++r) {
        const float offW = M[r*4+0]*offLocal[0] + M[r*4+1]*offLocal[1] + M[r*4+2]*offLocal[2];
        g_eyeOriginW[r] = M[r*4+3] + offW * g_worldScale;
        g_eyeDirW[r]    = M[r*4+0]*localDir[0] + M[r*4+1]*localDir[1] + M[r*4+2]*localDir[2];
        g_eyeLocal[r]   = localDir[r];
    }
    g_eyeReadValid = true;
    return true;
}

// Optional HTC Vive Waist Tracker heading calibration (matching source/tracking_q.inc).
static bool  g_waistCalibrated = false;
static int   g_waistAxis = 2;
static float g_waistMountC = 1.0f, g_waistMountS = 0.0f;
static bool  g_waistValidCur = false;
static float g_waistC = 1.0f, g_waistS = 0.0f, g_waistYaw = 0.0f;

static bool ComputeWaistHeading(const XrQuaternionf& q, float headC, float headS,
                                float& outC, float& outS, float& outYaw) {
    const float x = q.x, y = q.y, z = q.z, w = q.w;
    const float fc[3] = { -2.0f*(x*z - w*y), -2.0f*(y*z + w*x), 1.0f - 2.0f*(x*x + y*y) };
    const float fs[3] = { -1.0f + 2.0f*(y*y + z*z), -2.0f*(x*y - w*z), 2.0f*(x*z + w*y) };
    if (!g_waistCalibrated) {
        float best = -1.0f;
        for (int a = 0; a < 3; ++a) {
            float n = fc[a]*fc[a] + fs[a]*fs[a];
            if (n > best) { best = n; g_waistAxis = a; }
        }
    }
    const int a = g_waistAxis;
    const float n = std::hypot(fc[a], fs[a]);
    if (!(n > 0.15f && n < 1.1f)) return false;
    const float rc = fc[a] / n, rs = fs[a] / n;
    if (!g_waistCalibrated) {
        const float hn = std::hypot(headC, headS);
        if (!(hn > 0.9f && hn < 1.1f)) return false;
        const float hc = headC / hn, hs = headS / hn;
        g_waistMountC = hc * rc + hs * rs;
        g_waistMountS = hs * rc - hc * rs;
        g_waistCalibrated = true;
    }
    outC = g_waistMountC * rc - g_waistMountS * rs;
    outS = g_waistMountS * rc + g_waistMountC * rs;
    outYaw = std::atan2(outS, outC);
    return true;
}

static void SetGameplayMode(bool rel, const char* reason, bool resetOrigin);

static bool d_RunGlobalFunc(void* script, const void* objStr, const void* clsStr, const void* fnStr) {
    if (objStr) {
        // GCC 4.8 COW std::string stores char* _M_p directly at offset 0.
        const char* obj = *(const char* const*)objStr;
        if (obj && obj[0] == 'V' && obj[1] == 'R') {
            const char* cls = clsStr ? *(const char* const*)clsStr : "";
            const char* fn  = fnStr  ? *(const char* const*)fnStr  : "";
            if (!cls) cls = "";
            if (!fn)  fn  = "";

            if (std::strcmp(obj, "VRROOM") == 0 && fn[0]) {
                return HandleRoomscaleToken(script, cls, fn);
            }
            {
                bool handledRes = false;
                if (vrinteract::HandleToken(script, obj, cls, fn, &handledRes)) return handledRes;
                if (vrinv::HandleToken(obj, cls, fn, &handledRes)) return handledRes;
            }
            if (std::strcmp(obj, "VRAUDIO") == 0) {
                if (std::strcmp(fn, "ACTIVE") == 0) return S26AudioStatus() > 0;
                if (fn[0] >= '0' && fn[0] <= '2' && fn[1] == '\0') {
                    if (!g_inMenuStartupPublish) g_audioMode = fn[0] - '0';
                    return true;
                }
                return false;
            }
            if (std::strcmp(obj, "VRCOMFORT") == 0) {
                if (std::strcmp(cls, "T") == 0 && fn[0] >= '0' && fn[0] <= '3') {
                    g_turnMode = fn[0] - '0';
                    return true;
                }
                if (std::strcmp(cls, "V") == 0 && fn[0] >= '0' && fn[0] <= '3') {
                    g_cfg.vignetteMode = fn[0] - '0';
                    return true;
                }
                if (std::strcmp(cls, "M") == 0 && fn[0]) {
                    if      (fn[0] == 'B' || fn[0] == '3') g_cfg.moveMode = 3; // body-relative
                    else if (fn[0] == 'L' || fn[0] == '1') g_cfg.moveMode = 1; // left-hand
                    else if (fn[0] == 'R' || fn[0] == '2') g_cfg.moveMode = 2; // right-hand
                    else if (fn[0] == 'W' || fn[0] == '4') { g_cfg.moveMode = 4; g_waistCalibrated = false; } // hip tracker
                    else                                   g_cfg.moveMode = 0; // head-relative
                    return true;
                }
                if (std::strcmp(cls, "FTRESET") == 0 && fn[0]) {
                    if (std::strcmp(fn, "CANCEL") == 0) { g_xr.CancelFingerReset(); return true; }
                    if (std::strcmp(fn, "BEGIN") == 0)  return g_xr.BeginFingerReset();
                    const uint32_t st = g_xr.FingerResetState();
                    if (std::strcmp(fn, "WAIT") == 0)   return st == 1u;
                    if (std::strcmp(fn, "SAMPLE") == 0) return st == 2u;
                    if (std::strcmp(fn, "DONE") == 0)   return st == 3u;
                    if (std::strcmp(fn, "FAIL") == 0)   return st == 4u;
                    if (fn[0] >= '1' && fn[0] <= '5' && fn[1] == '\0') {
                        return st == 1u && g_xr.FingerResetCountdown() == (uint32_t)(fn[0] - '0');
                    }
                    return false;
                }
                if (std::strcmp(cls, "A") == 0 && fn[0]) {
                    g_swapMoveHand = (fn[0] == '1');
                    return true;
                }
                if (std::strcmp(cls, "G") == 0 && fn[0] >= '0' && fn[0] <= '3') {
                    g_grabSwapMask.store(fn[0] - '0', std::memory_order_release);
                    return true;
                }
                if (std::strcmp(cls, "F") == 0 && fn[0]) {
                    g_fingerTrackingEnabled = (fn[0] != '0');
                    return true;
                }
                if (std::strcmp(cls, "J") == 0 && fn[0]) {
                    g_doubleTapSprint = (fn[0] != '0');
                    return true;
                }
                if (std::strcmp(cls, "LASER") == 0 && fn[0]) {
                    g_terminalLaserEnabled = (fn[0] != '0');
                    return true;
                }
                if (std::strcmp(cls, "REMOTE") == 0 && fn[0]) {
                    g_remoteGrabEnabled = (fn[0] != '0');
                    if (!g_remoteGrabEnabled) g_outlineEntity = nullptr;
                    return true;
                }
                if (std::strcmp(cls, "RRANGE") == 0 && fn[0]) {
                    if (fn[0] >= '0' && fn[0] <= '4') {
                        g_remoteRangeM = 1.0f + 0.5f * (float)(fn[0] - '0');
                    }
                    return true;
                }
                if (std::strcmp(cls, "C") == 0 && fn[0]) {
                    if (fn[0] == 'R') { g_xrOriginSet = false; ++g_recenterEpoch; return true; }
                    if (fn[0] >= '0' && fn[0] <= '2') g_cfg.physicalCrouch = (fn[0] == '2');
                    return true;
                }
                if (std::strcmp(cls, "R") == 0 && fn[0] == 'C') {
                    g_xrOriginSet = false;
                    ++g_recenterEpoch;
                    g_menuQuadAnchored = false;
                    return true;
                }
                if (std::strcmp(cls, "W") == 0 && fn[0]) {
                    float s = std::strchr(fn, '.') ? std::strtof(fn, nullptr)
                                                   : (0.50f + 0.05f * (float)std::atoi(fn));
                    if (s >= 0.5f && s <= 2.0f) g_worldScale = s;
                    return true;
                }
                if (std::strcmp(cls, "D") == 0 && fn[0]) {
                    float d = std::strchr(fn, '.') ? std::strtof(fn, nullptr)
                                                   : (0.75f + 0.05f * (float)std::atoi(fn));
                    g_menuQuadDist = std::max(0.75f, std::min(4.0f, d));
                    g_menuQuadAnchored = false;
                    return true;
                }
                if (std::strcmp(cls, "S") == 0 && fn[0]) {
                    float d = std::strchr(fn, '.') ? std::strtof(fn, nullptr)
                                                   : (0.75f + 0.05f * (float)std::atoi(fn));
                    vrhud::SetSubtitleDistance(d);
                    return true;
                }
                if (std::strcmp(cls, "MIRROR") == 0 && fn[0]) {
                    g_cfg.desktopMirror = (fn[0] != '0');
                    return true;
                }
                if (std::strcmp(cls, "TB") == 0 && fn[0]) {
                    g_cfg.textureBudget = (fn[0] != '0');
                    ApplyTextureBudgetPolicy(g_cfg.textureBudget);
                    return true;
                }
                if (std::strcmp(cls, "INTERACT") == 0 && fn[0]) {
                    g_handAimEnabled = (fn[0] != '0');
                    return true;
                }
                if (std::strcmp(cls, "SMAA") == 0 && fn[0]) {
                    if (std::strcmp(fn, "READY") == 0) return true;
                    if (std::strcmp(fn, "ARM") == 0)         g_cfg.smaa = true;
                    else if (std::strcmp(fn, "DISARM") == 0) g_cfg.smaa = false;
                    else                                     g_cfg.smaa = (fn[0] != '0');
                    return true;
                }
                if (std::strcmp(cls, "E") == 0 && fn[0]) {
                    g_hideEffectMask = std::atoi(fn);
                    return true;
                }
                return true;
            }
            if (std::strcmp(obj, "VRFX") == 0) {
                if (std::strcmp(cls, "HideDistortion") == 0) return g_cfg.hideDistortion || ((g_hideEffectMask & 1) != 0);
                if (std::strcmp(cls, "HideChromatic") == 0)  return g_cfg.hideDistortion || ((g_hideEffectMask & 2) != 0);
                if (std::strcmp(cls, "HideTrails") == 0)     return g_cfg.hideDistortion || ((g_hideEffectMask & 4) != 0);
                if (std::strcmp(cls, "HideBlur") == 0)       return g_cfg.hideDistortion || ((g_hideEffectMask & 8) != 0);
                if (std::strcmp(cls, "SHAKE") == 0 && fn[0]) { g_cfg.hideShake = (fn[0] != '0'); return true; }
                if (std::strcmp(cls, "DIST") == 0 && fn[0])  { g_cfg.hideDistortion = (fn[0] != '0'); return true; }
                return false;
            }
            if (std::strcmp(obj, "VRBOB") == 0) {
                return false;
            }
            if (std::strcmp(obj, "VRHAND") == 0 && fn[0]) {
                static char s_lastHandTok = 0;
                if (fn[0] != s_lastHandTok) {
                    s_lastHandTok = fn[0];
                    if      (fn[0] == 'H') vrhands::SetHandFamily(vrhands::HandFamily::Human);
                    else if (fn[0] == 'D') vrhands::SetHandFamily(vrhands::HandFamily::Diving);
                    else if (fn[0] == 'S') vrhands::SetHandFamily(vrhands::HandFamily::DeepSea);
                    else if (fn[0] == 'M') vrhands::SetHandFamily(vrhands::HandFamily::DeepSeaMutilated);
                    Log("VRHAND token '%c' -> story hand family updated", fn[0]);
                }
                return true;
            }
            if (std::strcmp(obj, "VRHINT") == 0 && fn[0]) {
                if (std::strcmp(fn, "P") == 0) {
                    vrhud::PrepareHintSurface();
                    return true;
                }
                const bool live = g_xrOk && g_xr.Ready() && g_gameplayMode.load() &&
                                  !g_pausedInGame && !g_scriptHideHands.load(std::memory_order_acquire);
                if (std::strcmp(fn, "LIVE") == 0) return live;
                int id = (cls[0] >= '0' && cls[0] <= '9') ? std::atoi(cls) : -1;
                if (id < 0 || id >= 27) return false;
                const uint32_t curF = (uint32_t)g_stereoFrames.load(std::memory_order_relaxed);
                if (live && std::strcmp(fn, "N") == 0) { vrhud::MarkHintNear(id, curF); return true; }
                if (std::strcmp(fn, "DONE") == 0)      return vrhud::ConsumeHintDone(id);
                if (live && std::strcmp(fn, "NEAR") == 0) {
                    return vrhud::IsHintNear(id, curF, g_playerState.load(std::memory_order_relaxed),
                                             vrphys::IsHolding());
                }
                return false;
            }
            if (std::strcmp(obj, "VRGUIDE") == 0 && fn[0]) {
                const bool live = g_xrOk && g_xr.Ready() && g_gameplayMode.load() &&
                                  !g_pausedInGame && !g_scriptHideHands.load(std::memory_order_acquire);
                if (!live) return false;
                if (std::strcmp(fn, "ACTIVE") == 0) return true;
                if (std::strcmp(fn, "SCALE") == 0 && script && p_ScriptSetGlobalRet) {
                    char vbuf[64];
                    std::snprintf(vbuf, sizeof(vbuf), "%.6f %.6f %.6f", g_worldScale, g_worldScale, g_worldScale);
                    CowStringBuf<char, 64> retStr(vbuf);
                    p_ScriptSetGlobalRet(script, retStr.stdStrPtr());
                    return true;
                }
                if (std::strncmp(fn, "PHONE", 5) == 0) {
                    return vrinteract::HandleGuidePhoneToken(script, fn);
                }
                return false;
            }
            if (std::strcmp(obj, "VRGUIDEH") == 0) {
                return false;
            }
            if (std::strcmp(obj, "VRSCENE") == 0 && fn[0]) {
                g_scriptHideHands.store(fn[0] == 'H', std::memory_order_release);
                return true;
            }
            if (std::strcmp(obj, "VRUI") == 0 && fn[0]) {
                if (fn[0] == 'M' || fn[0] == 'L') {
                    g_pausedInGame = false;
                    SetGameplayMode(false, "VRUI", false);
                } else if (fn[0] == 'G') {
                    g_pausedInGame = false;
                    SetGameplayMode(true, "VRUI", true);
                }
                return true;
            }
            if (std::strcmp(obj, "VRLIFE") == 0 && fn[0]) {
                if (fn[0] == 'P') {
                    if (g_gameplayMode.load()) g_pausedInGame = true;
                    SetGameplayMode(false, "VRLIFE:Pause", false);
                } else if (fn[0] == 'R') {
                    g_pausedInGame = false;
                    SetGameplayMode(true, "VRLIFE:Resume", false);
                } else if (fn[0] == 'T' || fn[0] == 'L' || fn[0] == 'N' || fn[0] == 'B') {
                    g_pausedInGame = false;
                    g_deathActive.store(false, std::memory_order_release);
                    g_deathReady.store(false, std::memory_order_release);
                    g_deathRetry.store(false, std::memory_order_release);
                    if (fn[0] != 'L') g_deathLoading.store(false, std::memory_order_release);
                    SetGameplayMode(false, "VRLIFE:MenuOrLoad", false);
                } else if (fn[0] == 'G') {
                    g_pausedInGame = false;
                    SetGameplayMode(true, "VRLIFE:Gameplay", true);
                }
                return true;
            }
            if (std::strcmp(obj, "VRDRETRY") == 0) {
                return g_deathRetry.exchange(false, std::memory_order_acq_rel);
            }
            if (std::strcmp(obj, "VRDEATH") == 0 && fn[0]) {
                if (fn[0] == 'Q') {
                    return g_deathActive.load(std::memory_order_acquire) ||
                           g_deathLoading.load(std::memory_order_acquire);
                }
                if (fn[0] == 'B' && g_xrOk && g_xr.Ready()) {
                    g_deathReady.store(false, std::memory_order_release);
                    g_deathRetry.store(false, std::memory_order_release);
                    g_deathLoading.store(false, std::memory_order_release);
                    g_deathNeutral = false;
                    g_deathActive.store(true, std::memory_order_release);
                    g_pausedInGame = false;
                    SetGameplayMode(false, "VRDEATH:Begin", false);
                    return true;
                }
                if (fn[0] == 'R' && g_deathActive.load(std::memory_order_acquire)) {
                    g_deathNeutral = false;
                    g_deathRetry.store(false, std::memory_order_release);
                    g_deathReady.store(true, std::memory_order_release);
                    return true;
                }
                if (fn[0] == 'C' && g_deathActive.load(std::memory_order_acquire)) {
                    g_deathLoading.store(true, std::memory_order_release);
                    g_deathActive.store(false, std::memory_order_release);
                    g_deathReady.store(false, std::memory_order_release);
                    g_deathRetry.store(false, std::memory_order_release);
                    return true;
                }
                if (fn[0] == 'E' && g_deathLoading.load(std::memory_order_acquire)) {
                    g_deathLoading.store(false, std::memory_order_release);
                    SetGameplayMode(true, "VRDEATH:Restored", true);
                    return true;
                }
                return false;
            }
            if (std::strcmp(obj, "VRSIMRATE") == 0) {
                if (std::strcmp(fn, "SUPPORTED") == 0) return true;
                if (std::strcmp(fn, "GET") == 0)       return g_simRate120Active;
                if (std::strcmp(fn, "ON") == 0 || std::strcmp(fn, "OFF") == 0) {
                    if (FILE* f = fopen("hpl3vr_simulation_rate.txt", "wb")) {
                        fputs(fn[1] == 'N' ? "120\n" : "60\n", f);
                        fclose(f);
                        return true;
                    }
                    return false;
                }
                return g_simRate120Active;
            }
            if (std::strcmp(obj, "VRMODE") == 0 ||
                std::strcmp(obj, "VRMENUC") == 0 || std::strcmp(obj, "VRCFG") == 0) {
                return true;
            }
            if (std::strcmp(obj, "VRBIND") == 0) {
                if (std::strcmp(fn, "PROFILE") == 0) { g_xr.RefreshInteractionProfiles(); return true; }
                if (cls[0] == 'P' && (cls[1] == '0' || cls[1] == '1') && cls[2] == '\0' &&
                    fn[0] >= '0' && fn[0] <= '5' && fn[1] == '\0') {
                    return g_xr.ProfileIndex(cls[1] - '0') == (fn[0] - '0');
                }
                if (std::strcmp(fn, "CANCEL") == 0) {
                    g_bindListenRole = -1; g_bindPropRole = -1; g_bindPropSrc = -1;
                    g_bindSuppress = true;
                    return true;
                }
                if (std::strcmp(fn, "CHANGED") == 0) {
                    bool c = g_bindChanged; g_bindChanged = false; return c;
                }
                if (std::strcmp(fn, "LISTEN") == 0) return g_bindListenRole >= 0;
                if (cls[0] >= '0' && cls[0] <= '6' && cls[1] == '\0') {
                    const int role = cls[0] - '0';
                    if (std::strcmp(fn, "BEGIN") == 0) {
                        g_bindListenRole = role; g_bindWaitRelease = true;
                        g_bindPropRole = -1; g_bindPropSrc = -1;
                        g_bindSuppress = true;
                        return true;
                    }
                    if (std::strcmp(fn, "APPLY") == 0) {
                        if (g_bindPropRole == role && g_bindPropSrc >= 0 && g_bindPropSrc <= 14) {
                            BindSwapRole(role, g_bindPropSrc, true);
                            g_bindListenRole = -1; g_bindPropRole = -1; g_bindPropSrc = -1;
                            return true;
                        }
                        return false;
                    }
                    if (fn[0] == 'C' && fn[1]) {
                        int src = std::atoi(fn + 1);
                        return g_bindPropRole == role && g_bindPropSrc == src;
                    }
                    if (fn[0] == 'Q' && fn[1]) {
                        int src = std::atoi(fn + 1);
                        return g_bindMap[role] == src;
                    }
                    if (fn[0] >= '0' && fn[0] <= '9') {
                        BindSwapRole(role, std::atoi(fn), !g_inMenuStartupPublish);
                        return true;
                    }
                }
                return false;
            }
            if (std::strcmp(obj, "VREYES") == 0) {
                if (std::strcmp(fn, "VR") == 0)        return g_xrOk && g_xr.Ready();
                if (std::strcmp(fn, "AVAILABLE") == 0) return g_xrOk && g_xr.Input().eyeAvailable;
                if (std::strcmp(fn, "BLINK") == 0)     return false;
                if (std::strcmp(fn, "ACTIVE") == 0)    return RefreshEyeGazeWorld();
                if (std::strcmp(fn, "ENV") == 0)       return (g_eyeOptions & 1u) != 0;
                if (std::strcmp(fn, "AI") == 0)        return (g_eyeOptions & 2u) != 0;
                if (std::strcmp(fn, "FLASH") == 0)     return (g_eyeOptions & 4u) != 0;
                if (std::strcmp(fn, "DISTORT") == 0)   return (g_eyeOptions & 8u) != 0;
                if (std::strcmp(fn, "ORIGIN") == 0) {
                    if (!RefreshEyeGazeWorld()) return false;
                    SetScriptReturnVec3(script, g_eyeOriginW);
                    return true;
                }
                if (std::strcmp(fn, "DIRECTION") == 0) {
                    if (!g_eyeReadValid) return false;
                    SetScriptReturnVec3(script, g_eyeDirW);
                    return true;
                }
                if (std::strcmp(fn, "LOCAL") == 0) {
                    if (!g_eyeReadValid) return false;
                    SetScriptReturnVec3(script, g_eyeLocal);
                    return true;
                }
                if (cls[0] >= '0' && cls[0] <= '3' && cls[1] == '\0' && (fn[0] == '0' || fn[0] == '1')) {
                    const uint32_t bit = 1u << (cls[0] - '0');
                    if (fn[0] == '1') g_eyeOptions |= bit; else g_eyeOptions &= ~bit;
                    return true;
                }
                return false;
            }
            if (std::strcmp(obj, "VRACCESS") == 0) {
                return g_remoteGrabEnabled;
            }
            if (std::strcmp(obj, "VRREMOTE") == 0) {
                return true;
            }
            if (std::strcmp(obj, "VROUTLINE") == 0) {
                if (std::strcmp(cls, "POST") == 0 && std::strcmp(fn, "Q") == 0 &&
                    g_remoteGrabEnabled && g_gameplayMode.load() && !g_pausedInGame &&
                    !vrphys::IsHolding() && g_outlineEntity && p_AddEdgeGlow && p_gpBase && *p_gpBase) {
                    const uint64_t f = g_stereoFrames.load(std::memory_order_relaxed);
                    if (f >= g_outlineFrame && (f - g_outlineFrame) <= 2) {
                        void* effect = *(void**)((uint8_t*)(*p_gpBase) + 0xb0);
                        if (effect) {
                            // w=2.0 tags our 3mm rim-glow shell in deferred_base_vtx/game_edge_glow.hpsl
                            const float color[4] = { 0.20f, 0.75f, 0.90f, 2.0f };
                            p_AddEdgeGlow(effect, g_outlineEntity, color, 0.45f, 0.30f, 100.0f);
                        }
                    } else {
                        g_outlineEntity = nullptr;
                    }
                }
                return true;
            }
            if (std::strcmp(obj, "VRMESH") == 0 || std::strcmp(obj, "VROMNIRECALL") == 0) {
                return false;
            }
            if (std::strcmp(obj, "VRINPUT") == 0) {
                if (std::strcmp(cls, "MODE") == 0 && fn[0] >= '0' && fn[0] <= '2') {
                    g_inputMode.store(fn[0] - '0', std::memory_order_release);
                    return true;
                }
                const int im = g_inputMode.load(std::memory_order_acquire);
                if (std::strcmp(fn, "NATIVE") == 0)      return im != 0;
                if (std::strcmp(fn, "GAMEPAD_AIM") == 0) return im == 2;
                if (std::strcmp(fn, "PSICONS") == 0)     return false;
                if (std::strcmp(fn, "PSREFRESH") == 0)   return true;
                return g_xrOk && g_xr.Ready();
            }
            if (std::strcmp(obj, "State_Interact_Grab") == 0 && std::strcmp(fn, "SetupGrab") == 0) {
                bool ok = o_RunGlobalFunc(script, objStr, clsStr, fnStr);
                if (g_xrOk && g_xr.Ready() && g_gameplayMode.load()) {
                    vrphys::SetGrabStateActive(true);
                    LatchLastFocusGrab();
                }
                return ok;
            }
        }
    }
    return o_RunGlobalFunc(script, objStr, clsStr, fnStr);
}

static bool d_GetClosestEntity(const float* avStart, const float* avDir,
                               float afMaxDist, int alInteractType,
                               bool abCheckLOS, void* apOut) {
    if (g_handAimEnabled && alInteractType == 0 && avStart && avDir && apOut &&
        g_xrOk && g_xr.Ready() && g_gameplayMode.load()) {
        bool valid = false, palmValid = false;
        float origin[3], dir[3], palm[3], camBase[3];
        {
            std::lock_guard<std::mutex> lk(g_aimMutex);
            valid     = g_handAimValid;
            palmValid = g_handPalmValid;
            std::memcpy(origin,  g_handAimOrigin, sizeof(origin));
            std::memcpy(dir,     g_handAimDir,    sizeof(dir));
            std::memcpy(palm,    g_handPalmPos,   sizeof(palm));
            std::memcpy(camBase, g_curCamBasePos, sizeof(camBase));
        }
        if (valid) {
            float dx = avStart[0] - camBase[0];
            float dy = avStart[1] - camBase[1];
            float dz = avStart[2] - camBase[2];
            if (dx * dx + dy * dy + dz * dz < 0.75f * 0.75f) {
                auto isInteractable = [alInteractType](void* ent, void* body) -> bool {
                    if (!ent) return false;
                    if (p_EntInteractDis && p_EntInteractDis(ent)) return false;
                    if (p_EntCanInteract && !p_EntCanInteract(ent, alInteractType, body)) return false;
                    return true;
                };

                // cGlobalScriptFuncs::GetClosestEntity calls apOut->Scriptable_Release() on exit,
                // so o_GetClosestEntity MUST be invoked at most once per call. Use cLuxMapHelper's
                // raw-pointer overload for the short proximity-touch probe first, and only take
                // directTouch when the touched entity is actually interactable (never let static
                // desks/consoles shadow nearby buttons like CommRoomButton).
                bool directTouch = false;
                float touchStart[3] = {};
                if (palmValid && p_MapHelperClosest && p_gpBase && *p_gpBase) {
                    void* mapHelper = *(void**)((uint8_t*)(*p_gpBase) + 0xa0);
                    if (mapHelper) {
                        // Start 10cm behind the palm so poking flush console buttons hits the front face.
                        constexpr float kTouchBack = 0.10f;
                        touchStart[0] = palm[0] - dir[0] * kTouchBack;
                        touchStart[1] = palm[1] - dir[1] * kTouchBack;
                        touchStart[2] = palm[2] - dir[2] * kTouchBack;
                        float tDist = 0.0f;
                        void* tBody = nullptr;
                        void* tEnt  = nullptr;
                        if (p_MapHelperClosest(mapHelper, touchStart, dir, std::min(afMaxDist + kTouchBack, 0.28f),
                                               alInteractType, abCheckLOS, &tDist, &tBody, &tEnt) &&
                            isInteractable(tEnt, tBody)) {
                            directTouch = true;
                        }
                    }
                }

                // Back up the laser ray origin by 5cm along -dir so holding the controller tip
                // flush against a recessed/desk button never starts inside its physics box.
                constexpr float kLaserBack = 0.05f;
                float laserStart[3] = {
                    origin[0] - dir[0] * kLaserBack,
                    origin[1] - dir[1] * kLaserBack,
                    origin[2] - dir[2] * kLaserBack
                };
                const float effMaxDist = (g_remoteGrabEnabled && g_playerState.load(std::memory_order_relaxed) == 0 &&
                                          !vrphys::IsHolding())
                                             ? std::max(afMaxDist, g_remoteRangeM)
                                             : afMaxDist;
                const float* useStart = directTouch ? touchStart : laserStart;
                const float  useBack  = directTouch ? 0.10f : kLaserBack;
                const float  useMax   = directTouch ? std::min(afMaxDist + useBack, 0.28f)
                                                    : (effMaxDist + kLaserBack);
                bool hit = o_GetClosestEntity(useStart, dir, useMax, alInteractType, abCheckLOS, apOut);

                bool interactableHit = false;
                float hitDist = std::min(effMaxDist, 1.5f);
                if (hit) {
                    float* pDist = (float*)((uint8_t*)apOut + 0x10);
                    float d = *pDist - useBack;
                    if (d < 0.01f) d = 0.01f;
                    *pDist = d;
                    if (std::isfinite(d) && d > 0.01f && d <= effMaxDist) hitDist = d;
                    void* body = *(void**)((uint8_t*)apOut + 0x18);
                    void* ent  = *(void**)((uint8_t*)apOut + 0x20);
                    interactableHit = isInteractable(ent, body);
                    if (interactableHit && g_remoteGrabEnabled && !directTouch && d > 0.35f) {
                        g_outlineEntity = ent;
                        g_outlineFrame  = g_stereoFrames.load(std::memory_order_relaxed);
                    } else if (!interactableHit) {
                        g_outlineEntity = nullptr;
                    }
                    const char* ename = ent ? *(const char* const*)((const uint8_t*)ent + 0xb0) : nullptr;
                    vrphys::NoteFocusedEntityName(interactableHit ? ename : nullptr);
                    if (interactableHit && body) {
                        const float hitT = d + useBack;
                        std::lock_guard<std::mutex> flk(g_focusMutex);
                        g_lastFocusBody   = body;
                        g_lastFocusEnt    = ent;
                        g_lastFocusPos[0] = useStart[0] + dir[0] * hitT;
                        g_lastFocusPos[1] = useStart[1] + dir[1] * hitT;
                        g_lastFocusPos[2] = useStart[2] + dir[2] * hitT;
                        if (ename && ename[0]) {
                            std::strncpy(g_lastFocusName, ename, sizeof(g_lastFocusName) - 1);
                            g_lastFocusName[sizeof(g_lastFocusName) - 1] = '\0';
                        } else {
                            g_lastFocusName[0] = '\0';
                        }
                    }
                } else {
                    directTouch = false;
                    g_outlineEntity = nullptr;
                    vrphys::NoteFocusedEntityName(nullptr);
                }
                {
                    std::lock_guard<std::mutex> lk(g_aimMutex);
                    g_aimHasTarget   = interactableHit;
                    g_aimDirectTouch = directTouch && interactableHit;
                    g_aimHitDist     = hitDist;
                }
                if (g_handAimLogs < 4 && interactableHit) {
                    ++g_handAimLogs;
                    Log("Hand %s hit interactable at dist=%.2fm (max=%.2fm)",
                        directTouch ? "touch" : "aim", hitDist, afMaxDist);
                }
                return hit;
            }
        }
    }
    return o_GetClosestEntity(avStart, avDir, afMaxDist, alInteractType, abCheckLOS, apOut);
}

static void d_InputHandlerUpdate(void* self, float dt) {
    o_InputHandlerUpdate(self, dt);
    if (g_xrOk && g_xr.Ready() && g_gameplayMode.load() &&
        p_BroadcastAnalog && p_gpBase && *p_gpBase) {
        const int pState = g_playerState.load(std::memory_order_relaxed);
        const bool mechOn = g_mechActive.load(std::memory_order_acquire) &&
                            (pState == 3 || pState == 4 || pState == 5 || pState == 6);
        float mx = g_moveAnalogX.load(std::memory_order_relaxed);
        float my = g_moveAnalogY.load(std::memory_order_relaxed);
        if (std::fabs(mx) > 0.01f || std::fabs(my) > 0.01f) {
            // H57.55GE: tag VR locomotion in z=1.0 during physical mechanism states so
            // PlayerState_Interact_RotateBase doesn't double-drive the door/lever from walk stick.
            const float moveVec[3] = { mx, my, mechOn ? 1.0f : 0.0f };
            p_BroadcastAnalog(*p_gpBase, 1 /* eAnalogType_Move */, moveVec);
        }

        // Physical 1:1 mechanism tracking at full logic rate (120Hz) for SwingDoor/Slide/Lever/Wheel
        if (mechOn && p_NewtonGetMatrix && dt > 1e-4f) {
            float hPos[3] = {}, hRot[9] = {1,0,0, 0,1,0, 0,0,1};
            bool handOk = false;
            {
                std::lock_guard<std::mutex> hlk(g_liveHandMutex);
                handOk = g_liveHandValid[1];
                if (handOk) {
                    std::memcpy(hPos, g_liveHandPos[1], sizeof(hPos));
                    std::memcpy(hRot, g_liveHandRot[1], sizeof(hRot));
                }
            }
            if (handOk) {
                float pkt[3] = {};
                bool sendPkt = false;
                {
                    std::lock_guard<std::mutex> mlk(g_mechMutex);
                    if (g_mech.active && g_mech.state == pState && g_mech.rawNewton) {
                        float bm[16] = {};
                        p_NewtonGetMatrix(g_mech.rawNewton, bm);
                        const float* pin   = g_mech.pin;
                        const float* pivot = g_mech.pivot;
                        const float stickX = g_mechStickX.load(std::memory_order_relaxed);
                        const float stickY = g_mechStickY.load(std::memory_order_relaxed);
                        const float hv[3]  = {
                            (hPos[0] - g_mech.prevHand[0]) / dt,
                            (hPos[1] - g_mech.prevHand[1]) / dt,
                            (hPos[2] - g_mech.prevHand[2]) / dt
                        };

                        if (pState == 4) {
                            // Slide / Drawer (Windows H57.55EA / H57.55ED: z = 5755.0f)
                            const float actual   = bm[12]*pin[0] + bm[13]*pin[1] + bm[14]*pin[2];
                            const float handAl   = hPos[0]*pin[0] + hPos[1]*pin[1] + hPos[2]*pin[2];
                            const float targetAl = g_mech.baseBodyAlong + (handAl - g_mech.baseHandAlong);
                            float speed = 18.0f * (targetAl - actual);
                            if (std::fabs(stickY) > 0.25f) speed += stickY * 2.0f;
                            speed = std::max(-8.0f, std::min(8.0f, speed));
                            pkt[0] = speed; pkt[1] = 0.0f; pkt[2] = 5755.0f;
                            sendPkt = true;
                        } else {
                            // Hinge mechanisms: SwingDoor (5), Lever (6), Wheel (3)
                            const float* L = g_mech.localAnchor;
                            const float cur[3] = {
                                bm[0]*L[0] + bm[4]*L[1] + bm[8]*L[2]  + bm[12],
                                bm[1]*L[0] + bm[5]*L[1] + bm[9]*L[2]  + bm[13],
                                bm[2]*L[0] + bm[6]*L[1] + bm[10]*L[2] + bm[14]
                            };
                            const float des[3] = {
                                g_mech.focusPos[0] + (hPos[0] - g_mech.handStart[0]),
                                g_mech.focusPos[1] + (hPos[1] - g_mech.handStart[1]),
                                g_mech.focusPos[2] + (hPos[2] - g_mech.handStart[2])
                            };
                            float rad[3] = { cur[0] - pivot[0], cur[1] - pivot[1], cur[2] - pivot[2] };
                            float rAx = rad[0]*pin[0] + rad[1]*pin[1] + rad[2]*pin[2];
                            rad[0] -= pin[0]*rAx; rad[1] -= pin[1]*rAx; rad[2] -= pin[2]*rAx;
                            float radius = std::sqrt(rad[0]*rad[0] + rad[1]*rad[1] + rad[2]*rad[2]);

                            float dRad[3] = { des[0] - pivot[0], des[1] - pivot[1], des[2] - pivot[2] };
                            float dAx = dRad[0]*pin[0] + dRad[1]*pin[1] + dRad[2]*pin[2];
                            dRad[0] -= pin[0]*dAx; dRad[1] -= pin[1]*dAx; dRad[2] -= pin[2]*dAx;
                            float dRadius = std::sqrt(dRad[0]*dRad[0] + dRad[1]*dRad[1] + dRad[2]*dRad[2]);

                            float angleErr = 0.0f, handOmega = 0.0f;
                            if (radius > 0.025f && dRadius > 0.025f) {
                                rad[0] /= radius; rad[1] /= radius; rad[2] /= radius;
                                dRad[0] /= dRadius; dRad[1] /= dRadius; dRad[2] /= dRadius;
                                const float cx = rad[1]*dRad[2] - rad[2]*dRad[1];
                                const float cy = rad[2]*dRad[0] - rad[0]*dRad[2];
                                const float cz = rad[0]*dRad[1] - rad[1]*dRad[0];
                                const float pCos = rad[0]*dRad[0] + rad[1]*dRad[1] + rad[2]*dRad[2];
                                const float pSin = pin[0]*cx + pin[1]*cy + pin[2]*cz;
                                const float curA = std::atan2(pSin, pCos);
                                if (!g_mech.baseAngleOk) {
                                    g_mech.baseAngle = curA;
                                    g_mech.baseAngleOk = true;
                                } else {
                                    constexpr float kPi = 3.14159265358979323846f;
                                    angleErr = curA - g_mech.baseAngle;
                                    while (angleErr >  kPi) angleErr -= 2.0f * kPi;
                                    while (angleErr < -kPi) angleErr += 2.0f * kPi;
                                }
                                // Tangent = cross(pin, rad)
                                float tx = pin[1]*rad[2] - pin[2]*rad[1];
                                float ty = pin[2]*rad[0] - pin[0]*rad[2];
                                float tz = pin[0]*rad[1] - pin[1]*rad[0];
                                float tl = std::sqrt(tx*tx + ty*ty + tz*tz);
                                if (tl > 1e-4f) {
                                    tx /= tl; ty /= tl; tz /= tl;
                                    handOmega = (hv[0]*tx + hv[1]*ty + hv[2]*tz) / radius;
                                }
                            }

                            if (pState == 5) {
                                // SwingDoor (Windows H57.55CE + H57.55GC light-leaf anti-jitter + S26GP z=5.0f)
                                if (std::fabs(angleErr) < 0.0015f) angleErr = 0.0f;
                                if (std::fabs(handOmega) < 0.02f)  handOmega = 0.0f;
                                float omega = 24.0f * angleErr;
                                if (g_mech.mass > 4.0f) omega += handOmega;
                                if (std::fabs(stickX) > 0.25f) omega += stickX * 3.0f;
                                if (std::fabs(stickY) > 0.25f) omega -= stickY * 3.0f;
                                omega = std::max(-12.0f, std::min(12.0f, omega));
                                pkt[0] = omega; pkt[1] = 0.0f; pkt[2] = 5.0f;
                                sendPkt = true;
                            } else if (pState == 6) {
                                // Lever (Windows H57.56BD: signed hinge-space packet z=3.0f, y=1.0f)
                                float step = angleErr * 0.35f;
                                if (std::fabs(stickY) > 0.25f) step += stickY * 0.04f;
                                if (std::fabs(step) < 0.003f) step = 0.0f;
                                step = std::max(-0.06f, std::min(0.06f, step));
                                float signedAdd = std::max(-0.20f, std::min(0.20f, step * 0.85f * (g_simRate120Active ? 2.0f : 1.0f)));
                                pkt[0] = signedAdd; pkt[1] = 1.0f; pkt[2] = 3.0f;
                                sendPkt = true;
                            } else if (pState == 3) {
                                // Wheel (Windows H57.56BR: direct wheel omega z=4.0f, orbit + wrist twist)
                                float dR[9] = {};
                                for (int r = 0; r < 3; ++r)
                                    for (int c = 0; c < 3; ++c)
                                        dR[r*3+c] = hRot[r*3+0]*g_mech.prevRotRM[c*3+0]
                                                  + hRot[r*3+1]*g_mech.prevRotRM[c*3+1]
                                                  + hRot[r*3+2]*g_mech.prevRotRM[c*3+2];
                                const float wx = 0.5f * (dR[7] - dR[5]) / dt;
                                const float wy = 0.5f * (dR[2] - dR[6]) / dt;
                                const float wz = 0.5f * (dR[3] - dR[1]) / dt;
                                const float wristOmega = wx*pin[0] + wy*pin[1] + wz*pin[2];
                                const float orbitOmega = (radius >= 0.03f) ? (12.0f * angleErr) : 0.0f;
                                float ww = 0.5f;
                                if (radius <= 0.05f) ww = 1.0f;
                                else if (radius >= 0.14f) ww = 0.0f;
                                else ww = (0.14f - radius) / 0.09f;
                                float omega = orbitOmega * (1.0f - ww) + wristOmega * ww;
                                if (std::fabs(stickX) > 0.25f) omega += stickX * 2.5f;
                                omega = std::max(-4.0f, std::min(4.0f, omega));
                                pkt[0] = omega; pkt[1] = 0.0f; pkt[2] = 4.0f;
                                sendPkt = true;
                            }
                        }

                        std::memcpy(g_mech.prevHand, hPos, sizeof(hPos));
                        std::memcpy(g_mech.prevRotRM, hRot, sizeof(hRot));
                    }
                }
                if (sendPkt) {
                    p_BroadcastAnalog(*p_gpBase, 0 /* eAnalogType_Look */, pkt);
                }
            }
        }

        // Dispatch world-space 3D hand pull delta packet to PlayerState_Interact_Tear (state 7)
        if (pState == 7) {
            float td[3] = {};
            bool have = false;
            {
                std::lock_guard<std::mutex> lk(g_tearPullMutex);
                if (g_tearPullValid) {
                    std::memcpy(td, g_tearPullDelta, sizeof(td));
                    g_tearPullDelta[0] = g_tearPullDelta[1] = g_tearPullDelta[2] = 0.0f;
                    g_tearPullValid = false;
                    have = true;
                }
            }
            if (have && (td[0]*td[0] + td[1]*td[1] + td[2]*td[2]) > 1e-8f) {
                const float p1[3] = { td[0], td[1],  5756.0f };
                const float p2[3] = { td[2], 0.0f,  -5756.0f };
                p_BroadcastAnalog(*p_gpBase, 0 /* eAnalogType_Look */, p1);
                p_BroadcastAnalog(*p_gpBase, 0 /* eAnalogType_Look */, p2);
            }
        }
    }
}

static void d_CamUpdateMatrices(void* camera) {
    o_CamUpdateMatrices(camera);
    // Provide the live 6DOF HMD camera->world matrix (cCamera + 0xb0) to gameplay scripts
    // outside eye render passes so Player.hps::UpdateFlashlightRotation() and
    // UpdateFlashLightLOS() track full HMD pitch, yaw, and roll.
    if (camera && camera == g_cameraObj && !g_inEyePass &&
        g_xrOk && g_xr.Ready() && g_gameplayMode.load() && g_hmdCamMatrixValid) {
        std::memcpy((uint8_t*)camera + 0xb0, g_hmdCamMatrix, sizeof(g_hmdCamMatrix));
    }
}

static void d_CamAddYaw(void* camera, float delta) {
    if (camera && camera == g_cameraObj && g_xrOk && g_xr.Ready() && g_gameplayMode.load()) {
        if (g_baseYawInit) g_baseYaw += delta;
    }
    if (o_CamAddYaw) o_CamAddYaw(camera, delta);
}

static void d_CamSetYaw(void* camera, float val) {
    if (camera && camera == g_cameraObj && g_xrOk && g_xr.Ready() && g_gameplayMode.load()) {
        g_baseYaw = val;
        g_baseYawInit = true;
    }
    if (o_CamSetYaw) o_CamSetYaw(camera, val);
}

static void d_RenderScene(void* self, float frameTime, void* frustum, void* world,
                          void* settings, void* target, bool toPost, void* callbacks) {
    const int d = ++g_iRenderDepth;
    o_RenderScene(self, frameTime, frustum, world, settings, target, toPost, callbacks);
    // Draw tracked skinned VR hands + 3D aim laser into the 3D scene FBO
    // (while scene depth buffer is active, before post-processing runs).
    // Auto-hide VR hands while SOMA's scripted first-person arms are visibly animating.
    const bool scriptedArmsActive =
        (g_inputMode.load(std::memory_order_acquire) != 0) ||
        g_scriptHideHands.load(std::memory_order_acquire) ||
        (NowSec() - g_scriptedHandsSeenTime.load(std::memory_order_acquire)) < 0.08;
    if (d == 1 && g_inEyePass && frustum && g_xrOk && g_xr.Ready() && g_xrOriginSet && !scriptedArmsActive) {
        const xrs::InputState& in = g_xr.Input();
        if (in.handValid[0] || in.handValid[1]) {
            const float* viewMtx = (const float*)((const char*)frustum + off::kFrustumView);
            const float* projMtx = (const float*)((const char*)frustum + off::kFrustumProj);

            vrhands::HandFrameInput hfi{};
            for (int h = 0; h < 2; ++h) {
                hfi.handValid[h]   = in.handValid[h];
                hfi.handPose[h]    = in.handPose[h];
                hfi.fingerValid[h] = g_fingerTrackingEnabled && in.fingerValid[h];
                hfi.handLight[h]   = g_handLightSmooth[h];
                for (int f = 0; f < 5; ++f) hfi.fingerCurl[h][f] = in.fingerCurl[h][f];
            }
            hfi.trigger[0] = in.triggerL; hfi.trigger[1] = in.triggerR;
            hfi.grip[0]    = in.gripL;    hfi.grip[1]    = in.gripR;
            ApplyGrabSwap(hfi.trigger[0], hfi.grip[0], hfi.trigger[1], hfi.grip[1]);
            for (int h = 0; h < 2; ++h) {
                if (vrphys::GetHeldFingerCurl(h, hfi.curlOverride[h])) {
                    hfi.curlOverrideValid[h] = true;
                }
            }

            vrhands::AimRayVisual ray{};
            int pState = g_playerState.load(std::memory_order_relaxed);
            bool inTerminalState = (pState == 8 || pState == 9);
            bool hideLaser = (pState >= 1 && pState <= 7) || pState == 10 || pState == 13 ||
                             (inTerminalState && !g_terminalLaserEnabled);
            if (inTerminalState && g_terminalLaserEnabled && vrinteract::IsTerminalSurfaceActive()) {
                float orig[3], dir[3], dist = 0.0f;
                if (vrinteract::GetTerminalLaserVisual(nullptr, orig, dir, &dist)) {
                    ray.active    = true;
                    ray.hasTarget = true;
                    ray.length    = dist;
                    std::memcpy(ray.origin, orig, sizeof(ray.origin));
                    std::memcpy(ray.dir,    dir,  sizeof(ray.dir));
                } else if (!vrinteract::GetTerminalTouchState(nullptr, nullptr) && !vrphys::IsHolding()) {
                    // Show a subtle aiming beam while in terminal mode when not physically touching glass.
                    std::lock_guard<std::mutex> lk(g_aimMutex);
                    if (g_handAimValid) {
                        ray.active    = true;
                        ray.hasTarget = false;
                        ray.length    = 2.0f;
                        std::memcpy(ray.origin, g_handAimOrigin, sizeof(ray.origin));
                        std::memcpy(ray.dir,    g_handAimDir,    sizeof(ray.dir));
                    }
                }
            } else if (g_handAimEnabled && !vrphys::IsHolding() && !hideLaser) {
                std::lock_guard<std::mutex> lk(g_aimMutex);
                if (g_handAimValid && !g_aimDirectTouch) {
                    ray.active    = true;
                    ray.hasTarget = inTerminalState ? false : g_aimHasTarget;
                    ray.length    = inTerminalState ? 2.0f : g_aimHitDist;
                    std::memcpy(ray.origin, g_handAimOrigin, sizeof(ray.origin));
                    std::memcpy(ray.dir,    g_handAimDir,    sizeof(ray.dir));
                }
            }

            vrhands::Draw(viewMtx, projMtx,
                          g_curCamBasePos, g_curPlayerYaw,
                          g_xrOrigin, g_worldScale,
                          hfi, &ray, Log);
        }
    }
    if (d == 1 && g_inEyePass && g_xrOk && g_xr.Ready() && g_gameplayMode.load()) {
        vrcomfort::DrawVignette(g_cfg.vignetteMode, Log);
    }
    --g_iRenderDepth;
}

static void AnchorMenuQuadInFrontOfHead() {
    if (!g_xrOk || !g_xr.Ready()) return;
    const xrs::EyeView& v0 = g_xr.View(0);
    const xrs::EyeView& v1 = g_xr.View(1);
    if (!v0.valid || !v1.valid) return;

    const float hx = 0.5f * (v0.pose.position.x + v1.pose.position.x);
    const float hy = 0.5f * (v0.pose.position.y + v1.pose.position.y);
    const float hz = 0.5f * (v0.pose.position.z + v1.pose.position.z);

    // Match source/s26n.c:7191-7203: rotate local forward (0,0,-1) by HMD orientation
    // and project onto the horizontal XZ plane so pitch/roll never twist or tilt the quad.
    float qx = v0.pose.orientation.x, qy = v0.pose.orientation.y;
    float qz = v0.pose.orientation.z, qw = v0.pose.orientation.w;
    float qn = std::sqrt(qx*qx + qy*qy + qz*qz + qw*qw);
    if (qn > 1e-6f) { qx /= qn; qy /= qn; qz /= qn; qw /= qn; }
    // q * (0, 0, -1) * q^-1
    float fx = -2.0f * (qx*qz + qw*qy);
    float fz = -(1.0f - 2.0f * (qx*qx + qy*qy));
    float fm = std::sqrt(fx*fx + fz*fz);
    if (fm > 1e-4f) { fx /= fm; fz /= fm; } else { fx = 0.0f; fz = -1.0f; }
    const float yaw = std::atan2(-fx, -fz);
    const float dist = g_menuQuadDist;

    g_menuQuadPose.position = { hx + fx * dist, hy, hz + fz * dist };
    g_menuQuadPose.orientation = { 0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f) };
    g_menuQuadAnchored = true;
    Log("Menu quad anchored at (%.2f, %.2f, %.2f) yaw=%.1f deg (paused=%d)",
        g_menuQuadPose.position.x, g_menuQuadPose.position.y, g_menuQuadPose.position.z,
        yaw * 57.2958f, g_pausedInGame ? 1 : 0);
}

static void SetGameplayMode(bool rel, const char* reason, bool resetOrigin) {
    bool prev = g_gameplayMode.exchange(rel);
    if (prev != rel) {
        Log("Mode transition: %s(%d) -> %s",
            reason, rel ? 1 : 0, rel ? "STEREO GAMEPLAY VR" : "HEAD-TRACKED MENU QUAD");
        vrphys::SetEnabled(rel);
        if (!rel) {
            g_menuQuadAnchored = false;
            g_outlineEntity = nullptr;
            vrhud::UpdateFrame(false, nullptr, g_worldScale, 0, g_recenterEpoch);
            if (!g_pausedInGame) vrhud::ResetWorldRefs();
            std::lock_guard<std::mutex> lk(g_aimMutex);
            g_handAimValid = false;
        } else if (resetOrigin) {
            g_xrOriginSet = false; // re-latch standing origin when entering gameplay
            ++g_recenterEpoch;
            g_baseYawInit = false;
            g_handFamilyRefreshPending = true;
        }
    } else if (!rel) {
        // Re-anchor in front of head if another menu transition fires while in menu mode
        g_menuQuadAnchored = false;
    }
}

static void d_SetRelMouse(void* self, bool rel) {
    if (!rel) g_pausedInGame = false;
    SetGameplayMode(rel, "cLuxInputHandler::SetRelativeMouseMode", true);
    if (o_SetRelMouse) o_SetRelMouse(self, rel);
}

static void d_SetGamePaused(bool paused) {
    if (paused) {
        if (g_gameplayMode.load()) g_pausedInGame = true;
        SetGameplayMode(false, "cGlobalScriptFuncs::SetGamePaused", false);
    } else if (g_pausedInGame) {
        g_pausedInGame = false;
        SetGameplayMode(true, "cGlobalScriptFuncs::SetGamePaused", false);
    }
    if (o_SetGamePaused) o_SetGamePaused(paused);
}

static bool d_GetWindowFocus(void* self) {
    // Keep SOMA rendering in VR even when the desktop window loses focus.
    if (g_xrOk || g_sbsFallback) return true;
    return o_GetWindowFocus ? o_GetWindowFocus(self) : true;
}

static bool StereoActive() {
    return (g_xrOk && g_xr.Ready()) || g_sbsFallback;
}

static void d_SetProj(void* self, const float* proj) {
    ++g_setProjCalls;
    if (g_inEyePass && proj && StereoActive()) {
        if (g_projLogCount < 8 &&
            (std::fabs(proj[0] - g_lastProj0) > 0.03f || std::fabs(proj[5] - g_lastProj5) > 0.03f)) {
            g_lastProj0 = proj[0];
            g_lastProj5 = proj[5];
            ++g_projLogCount;
            Log("d_SetProj #%d (eye=%d): m00=%.4f m11=%.4f m22=%.4f m23=%.4f",
                g_projLogCount, g_eye, proj[0], proj[5], proj[10], proj[11]);
        }
        // Copy to ring buffer so iRenderFunctions::SetProjectionMatrix's pointer
        // identity early-out (`cmp %rbx, 0x20(%r14)`) never skips an eye pass.
        float* slot = g_projPool[(g_projPoolIdx++) & 15];
        std::memcpy(slot, proj, 64);
        o_SetProj(self, slot);
        return;
    }
    o_SetProj(self, proj);
}

static void UpdateAudioHeadFrame(const float oPos[3], float baseYaw,
                                 const float* baseRotMtxRM,
                                 const xrs::EyeView& v0, const xrs::EyeView& v1);

static void d_RenderViewport(void* scene, void* viewport, float frameTime, uint32_t flags) {
    ++g_renderCalls;
    const int depth = ++g_renderDepth;
    const bool top = (depth == 1);

    void* camera = viewport ? *(void**)((char*)viewport + off::kViewportCamera) : nullptr;
    void* rtFbo  = viewport ? *(void**)((char*)viewport + off::kViewportFrameBuf) : nullptr;
    const bool isMainScreen3D = top && camera && (rtFbo == nullptr) && ((flags & 1u) != 0);

    // Acquire OpenXR frame BEFORE rendering so poses have minimum latency.
    if (isMainScreen3D && g_xrOk && !g_xrFrameBegun) {
        if (g_xr.BeginFrame()) {
            g_xrFrameBegun = true;
            g_xr.SyncInput();
        }
    }

    if (!isMainScreen3D || !StereoActive()) {
        o_RenderViewport(scene, viewport, frameTime, flags);
        --g_renderDepth;
        return;
    }

    g_rendered3DThisFrame = true;

    // In Menu / Pause / Cursor mode (OpenXR active), render a single crisp 16:9 frame
    // and present it on a head-tracked floating quad in LOCAL space.
    if (g_xrOk && g_xr.Ready() && !g_gameplayMode.load()) {
        g_capturedMask = 0;
        o_RenderViewport(scene, viewport, frameTime, flags);
        CaptureEye(0, false);
        --g_renderDepth;
        return;
    }

    g_cameraObj = camera;
    char* C = (char*)camera;
    float* pPos      = (float*)(C + off::kCamPos);
    float* pPitch    = (float*)(C + off::kCamPitch);
    float* pYaw      = (float*)(C + off::kCamYaw);
    float* pRoll     = (float*)(C + off::kCamRoll);
    float* pExtPitch = (float*)(C + off::kCamExtPitch);
    float* pExtYaw   = (float*)(C + off::kCamExtYaw);
    float* pExtRoll  = (float*)(C + off::kCamExtRoll);
    float* pFov      = (float*)(C + off::kCamFov);
    float* pAsp      = (float*)(C + off::kCamAspect);

    const float oPos[3] = { pPos[0], pPos[1], pPos[2] };
    const float oPitch = *pPitch, oYaw = *pYaw, oRoll = *pRoll;
    const float oExtP = *pExtPitch, oExtY = *pExtYaw, oExtR = *pExtRoll;
    const float oFov = *pFov, oAsp = *pAsp;
    const int   rotMode = *(int*)(C + off::kCamRotMode);
    float*      pRotMtx = (float*)(C + off::kCamRotMtx);
    float       oRotMtx[16];
    if (rotMode == 1) std::memcpy(oRotMtx, pRotMtx, sizeof(oRotMtx));

    g_oCamPos[0] = oPos[0];
    g_oCamPos[1] = oPos[1];
    g_oCamPos[2] = oPos[2];
    g_oCamPosValid = true;

    if (camera != g_lastCameraLogged) {
        g_lastCameraLogged = camera;
        g_baseYaw = oYaw;
        g_baseYawInit = true;
        int projType = *(int*)(C + 0x3c);
        Log("Camera %p: projType=%d rotMode=%d fov=%.4f(%.1fdeg) asp=%.4f pyr=(%.3f,%.3f,%.3f) ext=(%.3f,%.3f,%.3f)",
            camera, projType, rotMode, oFov, oFov * 57.2958f, oAsp, oPitch, oYaw, oRoll, oExtP, oExtY, oExtR);
    }
    if (!g_baseYawInit) {
        g_baseYaw = oYaw;
        g_baseYawInit = true;
    }

    const float baseYaw = g_baseYaw;

    // Smooth VR closeup pullback for terminals/keypads (state 8), ZoomAreas (state 18),
    // and readables (state 10) so screens and notes sit at a comfortable stereo distance.
    const int curState = g_playerState.load(std::memory_order_relaxed);
    float wantPull = 0.0f;
    if (curState == 8 || curState == 18) wantPull = g_terminalPullback;
    else if (curState == 10)             wantPull = g_readPullback;
    const float pullDt = std::max(0.001f, std::min(0.05f, frameTime > 0.0f ? frameTime : 0.011f));
    const float pullStep = 1.6f * pullDt;
    if (g_closeupPull < wantPull)      g_closeupPull = std::min(wantPull, g_closeupPull + pullStep);
    else if (g_closeupPull > wantPull) g_closeupPull = std::max(wantPull, g_closeupPull - pullStep);

    float viewBasePos[3] = { oPos[0], oPos[1], oPos[2] };
    if (g_closeupPull > 0.0005f) {
        if (curState == 8 || curState == 18) {
            // Pull straight back along the terminal's facing normal (baseYaw, excluding head tracking).
            viewBasePos[0] += std::sin(baseYaw) * g_closeupPull;
            viewBasePos[2] += std::cos(baseYaw) * g_closeupPull;
        } else if (g_closeupDirCaptured) {
            viewBasePos[0] += g_closeupBackDir[0] * g_closeupPull;
            viewBasePos[1] += g_closeupBackDir[1] * g_closeupPull;
            viewBasePos[2] += g_closeupBackDir[2] * g_closeupPull;
        }
    }

    g_curCamBasePos[0] = viewBasePos[0];
    g_curCamBasePos[1] = viewBasePos[1];
    g_curCamBasePos[2] = viewBasePos[2];
    g_curPlayerYaw = baseYaw;

    // Refresh right-hand world aim pose before eye passes so the 3D laser matches
    // the exact hand mesh pose rendered in d_RenderScene (zero 1-frame lag).
    if (g_xrOk && g_xr.Ready() && g_xrOriginSet) {
        const xrs::InputState& in = g_xr.Input();
        const bool haveAim = in.aimValid[1] || in.handValid[1];
        if (haveAim) {
            const XrPosef& ap = in.aimValid[1] ? in.aimPose[1] : in.handPose[1];
            float orig[3], fwd[3];
            vrhands::XrPoseToWorld(ap, viewBasePos, baseYaw, g_xrOrigin, g_worldScale, orig, fwd, nullptr);
            std::lock_guard<std::mutex> lk(g_aimMutex);
            std::memcpy(g_handAimOrigin, orig, sizeof(orig));
            std::memcpy(g_handAimDir, fwd, sizeof(fwd));
            g_handAimValid = true;
        }
    }

    float lastHeadPitch = oPitch;
    float lastHeadYaw   = 0.0f;
    bool  haveHeadPose  = false;

    g_capturedMask = 0;
    for (int eye = 0; eye < 2; ++eye) {
        g_eye = eye;
        g_lastPassFbo = 0;
        g_inEyePass = true;

        float addPitch = 0.0f, addYaw = 0.0f, addRoll = 0.0f;
        float localDisp[3] = { 0.0f, 0.0f, 0.0f };

        float qEye[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        if (g_xrOk && g_xr.Ready() && g_xr.View(eye).valid) {
            const xrs::EyeView& ev = g_xr.View(eye);
            const xrs::EyeView& v0 = g_xr.View(0);
            const xrs::EyeView& v1 = g_xr.View(1);

            if (!g_xrOriginSet && v0.valid && v1.valid) {
                g_xrOrigin[0] = 0.5f * (v0.pose.position.x + v1.pose.position.x);
                g_xrOrigin[1] = 0.5f * (v0.pose.position.y + v1.pose.position.y);
                g_xrOrigin[2] = 0.5f * (v0.pose.position.z + v1.pose.position.z);
                g_xrOriginSet = true;
                Log("XR origin latched at (%.3f, %.3f, %.3f)",
                    g_xrOrigin[0], g_xrOrigin[1], g_xrOrigin[2]);
            }

            // OpenXR orientation quaternion -> HPL3 Euler (Y-X-Z).
            const float qx = ev.pose.orientation.x;
            const float qy = ev.pose.orientation.y;
            const float qz = ev.pose.orientation.z;
            const float qw = ev.pose.orientation.w;
            qEye[0] = qx; qEye[1] = qy; qEye[2] = qz; qEye[3] = qw;
            addYaw   = std::atan2(2.0f * (qw * qy + qx * qz), 1.0f - 2.0f * (qy * qy + qx * qx));
            float sp = 2.0f * (qw * qx - qy * qz);
            addPitch = std::asin(std::max(-1.0f, std::min(1.0f, sp)));
            addRoll  = std::atan2(2.0f * (qw * qz + qx * qy), 1.0f - 2.0f * (qx * qx + qz * qz));
            lastHeadPitch = addPitch;
            lastHeadYaw   = addYaw;
            haveHeadPose  = true;

            localDisp[0] = (ev.pose.position.x - g_xrOrigin[0]) * g_worldScale;
            localDisp[1] = (ev.pose.position.y - g_xrOrigin[1]) * g_worldScale;
            localDisp[2] = (ev.pose.position.z - g_xrOrigin[2]) * g_worldScale;

            // Symmetric frustum covering the exact asymmetric eye tangents.
            const float tl = std::tan(ev.fov.angleLeft),  tr = std::tan(ev.fov.angleRight);
            const float tu = std::tan(ev.fov.angleUp),    td = std::tan(ev.fov.angleDown);
            const float th = std::max(-tl, tr);
            const float tv = std::max(tu, -td);
            *pFov = 2.0f * std::atan(tv);
            *pAsp = th / tv;
            g_xr.SetRenderAspect(eye, th / tv);
            g_xr.SetRenderedPose(eye, ev.pose);
        } else if (g_sbsFallback) {
            localDisp[0] = (eye == 0) ? -0.032f : +0.032f;
        }

        if (rotMode == 1) {
            // eCameraRotateMode_Matrix (used by WAU healing stations & scripted camera animations):
            // HPL3 ignores mfPitch/mfYaw/mfRoll and builds m_mtxView = m_mtxRotation * T(-pos).
            // Compose HMD inverse rotation in front of oRotMtx and transform eye offset by oRotMtx^T.
            const float wx = oRotMtx[0]*localDisp[0] + oRotMtx[4]*localDisp[1] + oRotMtx[8]*localDisp[2];
            const float wy = oRotMtx[1]*localDisp[0] + oRotMtx[5]*localDisp[1] + oRotMtx[9]*localDisp[2];
            const float wz = oRotMtx[2]*localDisp[0] + oRotMtx[6]*localDisp[1] + oRotMtx[10]*localDisp[2];
            pPos[0] = viewBasePos[0] + wx;
            pPos[1] = viewBasePos[1] + wy;
            pPos[2] = viewBasePos[2] + wz;

            const float qx = qEye[0], qy = qEye[1], qz = qEye[2], qw = qEye[3];
            const float xx = qx*qx, yy = qy*qy, zz = qz*qz;
            const float xy = qx*qy, xz = qx*qz, yz = qy*qz;
            const float wqx = qw*qx, wqy = qw*qy, wqz = qw*qz;
            // R_hmd^T (row-major inverse of OpenXR HMD orientation quaternion)
            const float hi[9] = {
                1.0f - 2.0f*(yy + zz), 2.0f*(xy + wqz),       2.0f*(xz - wqy),
                2.0f*(xy - wqz),       1.0f - 2.0f*(xx + zz), 2.0f*(yz + wqx),
                2.0f*(xz + wqy),       2.0f*(yz - wqx),       1.0f - 2.0f*(xx + yy)
            };
            float mEye[16] = {
                0,0,0,0,  0,0,0,0,  0,0,0,0,  0,0,0,1
            };
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c) {
                    mEye[r*4 + c] = hi[r*3 + 0]*oRotMtx[0*4 + c]
                                  + hi[r*3 + 1]*oRotMtx[1*4 + c]
                                  + hi[r*3 + 2]*oRotMtx[2*4 + c];
                }
            }
            std::memcpy(pRotMtx, mEye, sizeof(mEye));
        } else {
            const float cy = std::cos(baseYaw), sy = std::sin(baseYaw);
            const float wx =  cy * localDisp[0] + sy * localDisp[2];
            const float wy =  localDisp[1];
            const float wz = -sy * localDisp[0] + cy * localDisp[2];

            pPos[0] = viewBasePos[0] + wx;
            pPos[1] = viewBasePos[1] + wy;
            pPos[2] = viewBasePos[2] + wz;
            // Keep VR horizon strictly level (don't add mouse pitch or head-bob roll/pitch).
            *pPitch    = addPitch;
            *pYaw      = baseYaw + addYaw;
            *pRoll     = addRoll;
            *pExtPitch = 0.0f;
            *pExtYaw   = 0.0f;
            *pExtRoll  = 0.0f;
        }

        *(uint8_t*)(C + off::kCamViewDirty)       = 1;
        *(uint8_t*)(C + off::kCamProjDirty)       = 1;
        *(uint8_t*)(C + off::kCamFrustumDirty)    = 1;
        *(uint8_t*)(C + off::kCamExtFrustumDirty) = 1;

        o_RenderViewport(scene, viewport, frameTime, flags);

        g_inEyePass = false;
        CaptureEye(eye, true);
    }

    // Update live 6DOF HMD audio frame, right-hand aim pose, comfort vignette, and 6DOF Newton physics grab.
    if (g_xrOk && g_xr.Ready()) {
        const xrs::InputState& vin = g_xr.Input();
        const float vmx = g_swapMoveHand ? vin.turnX : vin.moveX;
        const float vmy = g_swapMoveHand ? vin.turnY : vin.moveY;
        const float vtx = g_swapMoveHand ? vin.moveX : vin.turnX;
        const bool moving = (std::fabs(vmx) > 0.18f) || (std::fabs(vmy) > 0.18f);
        const bool smoothTurn = (g_turnMode == 0) && (std::fabs(vtx) > 0.18f);
        vrcomfort::TickVignette(g_cfg.vignetteMode, moving, smoothTurn, NowSec());

        UpdateAudioHeadFrame(viewBasePos, baseYaw, rotMode == 1 ? oRotMtx : nullptr,
                             g_xr.View(0), g_xr.View(1));
        if (g_hmdCamMatrixValid) {
            vrhud::UpdateFrame(g_gameplayMode.load(), g_hmdCamMatrix, g_worldScale,
                               (uint32_t)g_stereoFrames.load(std::memory_order_relaxed), g_recenterEpoch);
        }
        if (g_xrOriginSet) {
            const xrs::InputState& in = g_xr.Input();
            const bool haveAim = in.aimValid[1] || in.handValid[1];
            if (haveAim) {
                const XrPosef& ap = in.aimValid[1] ? in.aimPose[1] : in.handPose[1];
                float orig[3], fwd[3];
                vrhands::XrPoseToWorld(ap, viewBasePos, baseYaw, g_xrOrigin, g_worldScale, orig, fwd, nullptr);
                std::lock_guard<std::mutex> lk(g_aimMutex);
                std::memcpy(g_handAimOrigin, orig, sizeof(orig));
                std::memcpy(g_handAimDir, fwd, sizeof(fwd));
                g_handAimValid = true;
            } else {
                std::lock_guard<std::mutex> lk(g_aimMutex);
                g_handAimValid = false;
            }

            bool  gripValid[2] = { false, false };
            float gripPos[2][3] = {};
            float gripRot[2][9] = {};
            for (int h = 0; h < 2; ++h) {
                gripValid[h] = in.handValid[h] &&
                               vrhands::GetHandGripWorld(h, in.handPose[h], viewBasePos, baseYaw,
                                                         g_xrOrigin, g_worldScale, gripPos[h], gripRot[h]);
            }
            {
                std::lock_guard<std::mutex> lk(g_aimMutex);
                g_handPalmValid = gripValid[1];
                if (gripValid[1]) std::memcpy(g_handPalmPos, gripPos[1], sizeof(g_handPalmPos));
            }
            {
                std::lock_guard<std::mutex> lk(g_liveHandMutex);
                for (int h = 0; h < 2; ++h) {
                    g_liveHandValid[h] = gripValid[h];
                    if (gripValid[h]) {
                        std::memcpy(g_liveHandPos[h], gripPos[h], sizeof(g_liveHandPos[h]));
                        std::memcpy(g_liveHandRot[h], gripRot[h], sizeof(g_liveHandRot[h]));
                    }
                }
            }
            float effTrigL = in.triggerL, effGripL = in.gripL;
            float effTrigR = in.triggerR, effGripR = in.gripR;
            ApplyGrabSwap(effTrigL, effGripL, effTrigR, effGripR);
            const bool grabHeld[2] = {
                (effGripL > 0.45f) || (effTrigL > 0.45f),
                (effTrigR > 0.35f) || (effGripR > 0.45f)
            };
            vrphys::SetEnabled(g_inputMode.load(std::memory_order_acquire) == 0);

            // Tick physical Omni-Tool / key-item shoulder holsters BEFORE vrphys::Tick so
            // releasing Trigger/Grip inside a shoulder slot sees the held body before vrphys releases it!
            const float headW[3] = { g_hmdCamMatrix[3], g_hmdCamMatrix[7], g_hmdCamMatrix[11] };
            {
                vrinv::HandFrame ih[2]{};
                for (int h = 0; h < 2; ++h) {
                    if (!gripValid[h]) continue;
                    ih[h].valid = true;
                    ih[h].localPos[0] = in.handPose[h].position.x;
                    ih[h].localPos[1] = in.handPose[h].position.y;
                    ih[h].localPos[2] = in.handPose[h].position.z;
                    std::memcpy(ih[h].worldPos, gripPos[h], sizeof(ih[h].worldPos));
                    std::memcpy(ih[h].worldRotRM, gripRot[h], sizeof(ih[h].worldRotRM));
                    ih[h].grip    = (h == 0) ? effGripL : effGripR;
                    ih[h].trigger = (h == 0) ? effTrigL : effTrigR;
                }
                float headLocal[3] = {
                    0.5f * (g_xr.View(0).pose.position.x + g_xr.View(1).pose.position.x),
                    0.5f * (g_xr.View(0).pose.position.y + g_xr.View(1).pose.position.y),
                    0.5f * (g_xr.View(0).pose.position.z + g_xr.View(1).pose.position.z)
                };
                const auto& hq = g_xr.View(0).pose.orientation;
                float torsoYaw = std::atan2(2.0f * (hq.w * hq.y + hq.x * hq.z),
                                            1.0f - 2.0f * (hq.y * hq.y + hq.x * hq.x));
                vrcomfort::GetTorsoYaw(&torsoYaw);
                int recallSrc = g_bindMap[6];
                bool recallBtn = (recallSrc >= 0 && recallSrc < 14) ? in.rawBtn[recallSrc] : false;
                vrinv::Tick(ih, headLocal, torsoYaw, headW, recallBtn, NowSec());
            }

            int latchedMask = vrphys::Tick(gripValid, gripPos, gripRot, grabHeld);

            // Feed live world-space hand palm + index-tip poses to vrinteract (rocker/button touch, etc.)
            {
                vrinteract::HandSample hs[2]{};
                for (int h = 0; h < 2; ++h) {
                    if (!gripValid[h]) continue;
                    hs[h].valid = true;
                    std::memcpy(hs[h].palmPos, gripPos[h], sizeof(hs[h].palmPos));
                    std::memcpy(hs[h].palmRotRM, gripRot[h], sizeof(hs[h].palmRotRM));
                    // Forward vector = -Z column of row-major gripRot
                    hs[h].palmFwd[0] = -gripRot[h][2];
                    hs[h].palmFwd[1] = -gripRot[h][5];
                    hs[h].palmFwd[2] = -gripRot[h][8];
                    if (!vrhands::GetIndexTipWorld(h, in.handPose[h], viewBasePos, baseYaw,
                                                   g_xrOrigin, g_worldScale, hs[h].tipPos)) {
                        const float tipOff = 0.085f * g_worldScale;
                        hs[h].tipPos[0] = gripPos[h][0] + hs[h].palmFwd[0] * tipOff;
                        hs[h].tipPos[1] = gripPos[h][1] + hs[h].palmFwd[1] * tipOff;
                        hs[h].tipPos[2] = gripPos[h][2] + hs[h].palmFwd[2] * tipOff;
                    }
                    std::memcpy(hs[h].tipDir, hs[h].palmFwd, sizeof(hs[h].tipDir));
                    if (in.aimValid[h] || in.handValid[h]) {
                        const XrPosef& ap = in.aimValid[h] ? in.aimPose[h] : in.handPose[h];
                        vrhands::XrPoseToWorld(ap, viewBasePos, baseYaw, g_xrOrigin, g_worldScale,
                                               hs[h].aimPos, hs[h].aimDir, nullptr);
                        hs[h].aimValid = true;
                    }
                    hs[h].trigger   = (h == 0) ? in.triggerL : in.triggerR;
                    hs[h].grip      = (h == 0) ? in.gripL    : in.gripR;
                    hs[h].indexCurl = in.fingerValid[h] ? in.fingerCurl[h][1] : hs[h].trigger;
                    hs[h].fistSum   = in.fingerValid[h]
                                          ? (in.fingerCurl[h][1] + in.fingerCurl[h][2] + in.fingerCurl[h][3] + in.fingerCurl[h][4])
                                          : (hs[h].grip * 4.0f);
                    hs[h].holding   = (vrphys::GetHeldBody(h) != nullptr);
                }
                vrinteract::Tick(hs, headW, pullDt);
            }

            // Sample real SOMA scene lighting at each tracked hand for natural shading.
            if (p_GetLightLevel) {
                for (int h = 0; h < 2; ++h) {
                    if (!in.handValid[h]) continue;
                    float hp[3];
                    vrhands::XrPoseToWorld(in.handPose[h], viewBasePos, baseYaw,
                                           g_xrOrigin, g_worldScale, hp, nullptr, nullptr);
                    float ll = p_GetLightLevel(hp, nullptr, 0.25f);
                    if (std::isfinite(ll)) {
                        ll = std::max(0.0f, std::min(1.5f, ll));
                        g_handLightSmooth[h] += (ll - g_handLightSmooth[h]) * 0.15f;
                    }
                }
            }

            // Controller haptics on rising interactable hover and primary/secondary grab latch.
            bool curHover = false;
            {
                std::lock_guard<std::mutex> lk(g_aimMutex);
                curHover = g_aimHasTarget && g_handAimValid;
            }
            const bool curHold = vrphys::IsHolding();
            if (curHover && !g_prevAimHover && !curHold) {
                g_xr.PulseHaptic(1, 0.18f, 0.018f);
            }
            if (latchedMask & 1) g_xr.PulseHaptic(0, 0.40f, 0.035f);
            if (latchedMask & 2) g_xr.PulseHaptic(1, 0.45f, 0.040f);
            g_prevAimHover = curHover;
            g_prevPhysHold = curHold;
        }
    }

    // Restore body position, FOV/aspect, and ext angles, while leaving VR gaze
    // pitch/yaw on cCamera so SOMA's interact raycast and WASD locomotion follow
    // where the player is actually looking in VR!
    pPos[0] = oPos[0]; pPos[1] = oPos[1]; pPos[2] = oPos[2];
    if (rotMode == 1) {
        std::memcpy(pRotMtx, oRotMtx, sizeof(oRotMtx));
    }
    if (haveHeadPose && rotMode != 1) {
        *pPitch = lastHeadPitch;
        *pYaw   = baseYaw + lastHeadYaw;
        *pRoll  = 0.0f;
        g_lastCamPitch = lastHeadPitch;
        g_lastCamYaw   = baseYaw + lastHeadYaw;
    } else {
        *pPitch = oPitch; *pYaw = oYaw; *pRoll = oRoll;
        g_lastCamPitch = oPitch;
        g_lastCamYaw   = oYaw;
    }
    *pExtPitch = oExtP; *pExtYaw = oExtY; *pExtRoll = oExtR;
    *pFov   = oFov;   *pAsp = oAsp;
    *(uint8_t*)(C + off::kCamViewDirty)       = 1;
    *(uint8_t*)(C + off::kCamProjDirty)       = 1;
    *(uint8_t*)(C + off::kCamFrustumDirty)    = 1;
    *(uint8_t*)(C + off::kCamExtFrustumDirty) = 1;

    g_eye = 0;
    if (!g_firstStereoLogged) {
        g_firstStereoLogged = true;
        Log("First stereo RenderViewport complete! flags=0x%x capturedMask=%d",
            flags, g_capturedMask);
    }
    ++g_stereoFrames;
    --g_renderDepth;
}

extern "C" {
    int  S26AudioTick(void* system, const float head[12], int enabled);
    void S26AudioEnd(void* system);
}

using PFN_AudioUpdate   = void (*)(void* self, float frameTime);
using PFN_AudioDestroy  = void (*)(void* self);
using PFN_EventListener = int  (*)(void* eventSys, int listener, const float* pos,
                                   const float* vel, const float* fwd, const float* up);
using PFN_EventUpdate   = int  (*)(void* eventSys);

static PFN_AudioUpdate   o_AudioUpdate    = nullptr;
static PFN_AudioDestroy  o_AudioDestroy   = nullptr;
static PFN_EventListener p_EventListener  = nullptr;
static PFN_EventUpdate   p_EventUpdate    = nullptr;

static std::mutex g_audioHeadMutex;
static float g_audioHead[12] = {};
static std::atomic<bool> g_audioHeadValid{false};
static int g_audioLogs = 0;

static void UpdateAudioHeadFrame(const float oPos[3], float baseYaw,
                                 const float* baseRotMtxRM,
                                 const xrs::EyeView& v0, const xrs::EyeView& v1) {
    if (!v0.valid || !v1.valid || !g_xrOriginSet) return;
    float mx = (0.5f * (v0.pose.position.x + v1.pose.position.x) - g_xrOrigin[0]) * g_worldScale;
    float my = (0.5f * (v0.pose.position.y + v1.pose.position.y) - g_xrOrigin[1]) * g_worldScale;
    float mz = (0.5f * (v0.pose.position.z + v1.pose.position.z) - g_xrOrigin[2]) * g_worldScale;

    // Quaternion -> row-major 3x3 rotation matrix Rq.
    const float qx = v0.pose.orientation.x, qy = v0.pose.orientation.y;
    const float qz = v0.pose.orientation.z, qw = v0.pose.orientation.w;
    const float xx = qx * qx, yy = qy * qy, zz = qz * qz;
    const float xy = qx * qy, xz = qx * qz, yz = qy * qz;
    const float wx = qw * qx, wy = qw * qy, wz = qw * qz;
    const float r00 = 1.0f - 2.0f * (yy + zz), r01 = 2.0f * (xy - wz),        r02 = 2.0f * (xz + wy);
    const float r10 = 2.0f * (xy + wz),        r11 = 1.0f - 2.0f * (xx + zz), r12 = 2.0f * (yz - wx);
    const float r20 = 2.0f * (xz - wy),        r21 = 2.0f * (yz + wx),        r22 = 1.0f - 2.0f * (xx + yy);

    float head[12];
    if (baseRotMtxRM) {
        const float* B = baseRotMtxRM;
        // B^T maps scripted-camera-local -> world
        head[0] = oPos[0] + B[0]*mx + B[4]*my + B[8]*mz;
        head[1] = oPos[1] + B[1]*mx + B[5]*my + B[9]*mz;
        head[2] = oPos[2] + B[2]*mx + B[6]*my + B[10]*mz;
        const float rq[9] = { r00, r01, r02, r10, r11, r12, r20, r21, r22 };
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                head[3 + r*3 + c] = B[0*4 + r]*rq[0*3 + c]
                                  + B[1*4 + r]*rq[1*3 + c]
                                  + B[2*4 + r]*rq[2*3 + c];
            }
        }
    } else {
        const float cy = std::cos(baseYaw), sy = std::sin(baseYaw);
        head[0] = oPos[0] + cy * mx + sy * mz;
        head[1] = oPos[1] + my;
        head[2] = oPos[2] - sy * mx + cy * mz;

        // Ry(baseYaw) = [ cy 0 sy ; 0 1 0 ; -sy 0 cy ]
        head[3]  =  cy * r00 + sy * r20; head[4]  =  cy * r01 + sy * r21; head[5]  =  cy * r02 + sy * r22;
        head[6]  =  r10;                 head[7]  =  r11;                 head[8]  =  r12;
        head[9]  = -sy * r00 + cy * r20; head[10] = -sy * r01 + cy * r21; head[11] = -sy * r02 + cy * r22;
    }

    g_hmdCamMatrix[0]  = head[3];  g_hmdCamMatrix[1]  = head[4];  g_hmdCamMatrix[2]  = head[5];  g_hmdCamMatrix[3]  = head[0];
    g_hmdCamMatrix[4]  = head[6];  g_hmdCamMatrix[5]  = head[7];  g_hmdCamMatrix[6]  = head[8];  g_hmdCamMatrix[7]  = head[1];
    g_hmdCamMatrix[8]  = head[9];  g_hmdCamMatrix[9]  = head[10]; g_hmdCamMatrix[10] = head[11]; g_hmdCamMatrix[11] = head[2];
    g_hmdCamMatrix[12] = 0.0f;     g_hmdCamMatrix[13] = 0.0f;     g_hmdCamMatrix[14] = 0.0f;     g_hmdCamMatrix[15] = 1.0f;
    g_hmdCamMatrixValid = true;

    {
        std::lock_guard<std::mutex> lk(g_audioHeadMutex);
        std::memcpy(g_audioHead, head, sizeof(head));
    }
    g_audioHeadValid.store(true, std::memory_order_release);
}

static void d_AudioUpdate(void* self, float frameTime) {
    if (!self || g_audioMode <= 0 || !g_xrOk || !g_audioHeadValid.load(std::memory_order_acquire) ||
        !p_EventListener || !p_EventUpdate) {
        if (self) {
            void* sys = *(void**)((uint8_t*)self + off::kAudioFmodSystem);
            if (sys) S26AudioTick(sys, nullptr, 0);
        }
        if (o_AudioUpdate) o_AudioUpdate(self, frameTime);
        return;
    }

    float head[12];
    {
        std::lock_guard<std::mutex> lk(g_audioHeadMutex);
        std::memcpy(head, g_audioHead, sizeof(head));
    }

    void* eventSys = *(void**)((uint8_t*)self + off::kAudioEventSystem);
    void* fmodSys  = *(void**)((uint8_t*)self + off::kAudioFmodSystem);
    if (!eventSys || !fmodSys) {
        if (fmodSys) S26AudioTick(fmodSys, nullptr, 0);
        if (o_AudioUpdate) o_AudioUpdate(self, frameTime);
        return;
    }

    float forward[3], up[3];
    for (int k = 0; k < 3; ++k) {
        forward[k] = -head[3 + k * 3 + 2];
        up[k]      = -head[3 + k * 3 + 1];
    }
    const float* vel = (const float*)((uint8_t*)self + off::kAudioVelocity);
    float safeVel[3] = { 0.0f, 0.0f, 0.0f };
    for (int k = 0; k < 3; ++k) {
        if (std::isfinite(vel[k]) && vel[k] > -100.0f && vel[k] < 100.0f) safeVel[k] = vel[k];
    }

    if (p_EventListener(eventSys, 0, head, safeVel, forward, up) != 0) {
        S26AudioTick(fmodSys, nullptr, 0);
        if (o_AudioUpdate) o_AudioUpdate(self, frameTime);
        return;
    }

    int voices = S26AudioTick(fmodSys, head, g_audioMode == 2 ? 1 : 0);
    if (g_audioLogs < 12 && (g_audioLogs == 0 || voices != 0)) {
        ++g_audioLogs;
        Log("VR audio: mode=%d binaural_voices=%d (HMD listener active)", g_audioMode, voices);
    }
    p_EventUpdate(eventSys);
}

static void d_AudioDestroy(void* self) {
    if (self) {
        void* fmodSys = *(void**)((uint8_t*)self + off::kAudioFmodSystem);
        if (fmodSys) S26AudioEnd(fmodSys);
    }
    if (o_AudioDestroy) o_AudioDestroy(self);
}

static void InstallEngineHooks() {
    auto install = [](const char* name, void* detour, void** outOrig) -> bool {
        void* sym = dlsym(RTLD_DEFAULT, name);
        if (!sym) {
            Log("HOOK FAIL: symbol not found: %s", name);
            return false;
        }
        if (!hook::Install(sym, detour, outOrig)) {
            Log("HOOK FAIL: inline hook failed for %s @ %p", name, sym);
            return false;
        }
        Log("HOOK OK: %s @ %p -> tramp %p", name, sym, *outOrig);
        return true;
    };

    install("_ZN3hpl6cScene14RenderViewportEPNS_9cViewportEfj",
            (void*)d_RenderViewport, (void**)&o_RenderViewport);
    install("_ZN3hpl9iRenderer6RenderEfPNS_8cFrustumEPNS_6cWorldEPNS_15cRenderSettingsEPNS_13cRenderTargetEbPSt4listIPNS_17iRendererCallbackESaISB_EE",
            (void*)d_RenderScene, (void**)&o_RenderScene);
    install("_ZN3hpl16iRenderFunctions19SetProjectionMatrixEPKNS_7cMatrixIfEE",
            (void*)d_SetProj, (void**)&o_SetProj);
    install("_ZN3hpl17cLowLevelInputSDL22GetWindowHasInputFocusEv",
            (void*)d_GetWindowFocus, (void**)&o_GetWindowFocus);
    install("_ZN16cLuxInputHandler20SetRelativeMouseModeEb",
            (void*)d_SetRelMouse, (void**)&o_SetRelMouse);
    install("_ZN18cGlobalScriptFuncs13SetGamePausedEb",
            (void*)d_SetGamePaused, (void**)&o_SetGamePaused);
    install("_ZN3hpl7cCamera6AddYawEf",
            (void*)d_CamAddYaw, (void**)&o_CamAddYaw);
    install("_ZN3hpl7cCamera6SetYawEf",
            (void*)d_CamSetYaw, (void**)&o_CamSetYaw);
    install("_ZN3hpl7cCamera14UpdateMatricesEv",
            (void*)d_CamUpdateMatrices, (void**)&o_CamUpdateMatrices);
    p_BroadcastAnalog = (PFN_BroadcastAnalog)dlsym(
        RTLD_DEFAULT, "_ZN8cLuxBase20BroadcastInputAnalogEiRKN3hpl8cVector3IfEE");
    install("_ZN16cLuxInputHandler6UpdateEf",
            (void*)d_InputHandlerUpdate, (void**)&o_InputHandlerUpdate);

    if (const char* ha = getenv("HPL3VR_HAND_AIM")) {
        g_handAimEnabled = (std::atoi(ha) != 0);
    }
    p_MapHelperClosest = (PFN_MapHelperClosest)dlsym(
        RTLD_DEFAULT,
        "_ZN13cLuxMapHelper16GetClosestEntityERKN3hpl8cVector3IfEES4_fibPfPPNS0_12iPhysicsBodyEPP10iLuxEntity");
    p_EntCanInteract = (PFN_EntCanInteract)dlsym(
        RTLD_DEFAULT, "_ZN10iLuxEntity11CanInteractEiPN3hpl12iPhysicsBodyE");
    p_EntInteractDis = (PFN_EntInteractDis)dlsym(
        RTLD_DEFAULT, "_ZN10iLuxEntity22GetInteractionDisabledEv");
    install("_ZN18cGlobalScriptFuncs16GetClosestEntityERKN3hpl8cVector3IfEES4_fibP21cLuxClosestEntityData",
            (void*)d_GetClosestEntity, (void**)&o_GetClosestEntity);
    install("_ZN10cLuxPlayer11ChangeStateEi",
            (void*)d_PlayerChangeState, (void**)&o_PlayerChangeState);
    install("_ZN3hpl13cGuiSetEntity19GetLocalGuiPositionENS_8cVector3IfEES2_RNS_8cVector2IfEE",
            (void*)d_GetLocalGuiPos, (void**)&o_GetLocalGuiPos);
    install("_ZN3hpl6cImGui5BeginEf",
            (void*)d_ImGuiBegin, (void**)&o_ImGuiBegin);
    install("_ZN3hpl6cImGui3EndEv",
            (void*)d_ImGuiEnd, (void**)&o_ImGuiEnd);
    install("_ZN3hpl6cImGui24SendMouseVirtualPositionERKNS_8cVector2IfEES4_",
            (void*)d_ImGuiSendVirtPos, (void**)&o_ImGuiSendVirtPos);
    install("_ZN3hpl6cImGui10SendActionENS_12eImGuiActionEbb",
            (void*)d_ImGuiSendAction, (void**)&o_ImGuiSendAction);
    install("_ZN3hpl6cImGuiD2Ev",
            (void*)d_ImGuiDestroy, (void**)&o_ImGuiDestroy);
    install("_ZN10iLuxEntity15SetMeshScaleMulERKN3hpl8cVector3IfEE",
            (void*)d_EntitySetScaleMul, (void**)&o_EntitySetScaleMul);
    install("_ZN10iLuxEntity9SetMatrixERKN3hpl7cMatrixIfEE",
            (void*)d_EntitySetMatrix, (void**)&o_EntitySetMatrix);
    install("_ZN7cLuxMap12CreateEntityERKSsS1_RKN3hpl7cMatrixIfEERKNS2_8cVector3IfEE",
            (void*)d_MapCreateEntity, (void**)&o_MapCreateEntity);
    install("_ZN10cLuxPlayer15SetCameraPosAddEiRKN3hpl8cVector3IfEE",
            (void*)d_SetCameraPosAdd, (void**)&o_SetCameraPosAdd);
    p_StaticRunGlobal = (PFN_StaticRunGlobal)dlsym(RTLD_DEFAULT, "_ZN18cGlobalScriptFuncs13RunGlobalFuncERKSsS1_S1_");
    install("_ZN3hpl7cScript13RunGlobalFuncERKSsS2_S2_",
            (void*)d_RunGlobalFunc, (void**)&o_RunGlobalFunc);
    install("_ZN3hpl31cPostEffect_ChromaticAberration11OnSetActiveEb",
            (void*)d_PostChromAb, (void**)&o_PostChromAb);
    install("_ZN3hpl27cPostEffect_VideoDistortion11OnSetActiveEb",
            (void*)d_PostVideoDist, (void**)&o_PostVideoDist);
    install("_ZN3hpl22cPostEffect_ImageTrail12RenderEffectEPNS_8iTextureEPNS_12iFrameBufferE",
            (void*)d_PostImageTrail, (void**)&o_PostImageTrail);
    if (g_cfg.simRate == 120) {
        install("_ZN3hpl7cSystem16CreateLogicTimerEj",
                (void*)d_CreateLogicTimer, (void**)&o_CreateLogicTimer);
        install("NewtonBodySetLinearDamping",
                (void*)d_NewtonSetLinDamp, (void**)&o_NewtonSetLinDamp);
        install("NewtonBodySetAngularDamping",
                (void*)d_NewtonSetAngDamp, (void**)&o_NewtonSetAngDamp);
    }

    if (const char* mo = getenv("HPL3VR_MENU_OVERLAY")) {
        g_menuOverlayEnabled = (std::atoi(mo) != 0);
    }
    p_GetFileSearcher = (PFN_GetFileSearcher)dlsym(RTLD_DEFAULT, "_ZN3hpl10cResources15GetFileSearcherEv");
    p_FileSearcherAdd = (PFN_FileSearcherAdd)dlsym(RTLD_DEFAULT, "_ZN3hpl13cFileSearcher7AddFileERKSbIwSt11char_traitsIwESaIwEEbb");
    if (g_menuOverlayEnabled && p_GetFileSearcher && p_FileSearcherAdd) {
        install("_ZN3hpl10cResources20LoadResourceDirsFileERKSsbb",
                (void*)d_LoadResDirs, (void**)&o_LoadResDirs);
    }
    p_gpBase            = (void**)dlsym(RTLD_DEFAULT, "gpBase");
    p_PlayerGetCharBody = (PFN_PlayerGetCharBody)dlsym(RTLD_DEFAULT, "_ZN10cLuxPlayer16GetCharacterBodyEv");
    p_CharBodyAddYaw    = (PFN_CharBodyAddYaw)dlsym(RTLD_DEFAULT, "_ZN3hpl14iCharacterBody6AddYawEf");
    p_CharBodySetPos    = (PFN_CharBodySetPos)dlsym(RTLD_DEFAULT, "_ZN3hpl14iCharacterBody11SetPositionERKNS_8cVector3IfEEb");
    p_CamSetPos         = (PFN_CamSetPos)dlsym(RTLD_DEFAULT, "_ZN3hpl7cCamera11SetPositionERKNS_8cVector3IfEE");
    p_ScriptSetGlobalRet = (PFN_ScriptSetGlobalRet)dlsym(RTLD_DEFAULT, "_ZN3hpl7cScript19SetGlobalFuncReturnERKSs");
    p_MeshIsVisible     = (PFN_MeshIsVisible)dlsym(RTLD_DEFAULT, "_ZN3hpl11cMeshEntity9IsVisibleEv");
    p_GetLightLevel     = (PFN_GetLightLevel)dlsym(RTLD_DEFAULT, "_ZN18cGlobalScriptFuncs18GetLightLevelAtPosERKN3hpl8cVector3IfEEPNS0_6iLightEf");
    p_AddEdgeGlow       = (PFN_AddEdgeGlow)dlsym(RTLD_DEFAULT, "_ZN17cLuxEffectHandler17AddEdgeGlowObjectEP10iLuxEntityRKN3hpl6cColorEfff");
    p_BodyGetJointNum   = (PFN_BodyGetJointNum)dlsym(RTLD_DEFAULT, "_ZN3hpl12iPhysicsBody11GetJointNumEv");
    p_BodyGetJoint      = (PFN_BodyGetJoint)dlsym(RTLD_DEFAULT, "_ZN3hpl12iPhysicsBody8GetJointEi");
    p_NewtonGetMatrix   = (PFN_NewtonGetMatrix)dlsym(RTLD_DEFAULT, "NewtonBodyGetMatrix");
    p_NewtonGetMass     = (PFN_NewtonGetMass)dlsym(RTLD_DEFAULT, "NewtonBodyGetMassMatrix");
    vrphys::InstallHooks(Log);
    vrhud::InstallHooks(Log);
    {
        vrinteract::HostCallbacks cb{};
        cb.setFlatMode = [](bool flat, const char* reason) {
            SetGameplayMode(!flat, reason ? reason : "vrinteract", !flat);
        };
        cb.pulseHaptic = [](int hand, float amp, float durSec) {
            if (g_xrOk && g_xr.Ready()) g_xr.PulseHaptic(hand, amp, durSec);
        };
        cb.releasePhysicsHold = []() {
            vrphys::SetGrabStateActive(false);
        };
        cb.setScriptReturnVec3 = [](void* script, const float v[3]) {
            SetScriptReturnVec3(script, v);
        };
        cb.onMapTransition = [](bool entering) {
            if (!entering) {
                g_outlineEntity = nullptr;
                StopMechTrack();
                {
                    std::lock_guard<std::mutex> flk(g_focusMutex);
                    g_lastFocusBody = nullptr;
                    g_lastFocusEnt  = nullptr;
                    g_lastFocusName[0] = '\0';
                }
                vrhud::ResetWorldRefs();
                vrinv::ResetMapState("MapDestroy");
            } else {
                g_handFamilyRefreshPending = true;
            }
        };
        cb.runGlobalFunc = [](const char* obj, const char* cls, const char* fn) -> bool {
            if (!p_StaticRunGlobal || !obj || !fn) return false;
            CowStringBuf<char, 96> sObj(obj);
            CowStringBuf<char, 96> sCls(cls ? cls : "");
            CowStringBuf<char, 96> sFn(fn);
            return p_StaticRunGlobal(sObj.stdStrPtr(), sCls.stdStrPtr(), sFn.stdStrPtr());
        };
        cb.markHintNear = [](int hintId) {
            vrhud::MarkHintNear(hintId, (uint32_t)g_stereoFrames.load(std::memory_order_relaxed));
        };
        cb.forceLatchBody = [](int hand, const void* rawNewton, const float handPos[3],
                               const float handRotRM[9], const char* itemName) -> bool {
            return vrphys::ForceLatchBody(hand, rawNewton, handPos, handRotRM, itemName);
        };
        cb.releaseBody = [](const void* rawNewton) { vrphys::ReleaseBody(rawNewton); };
        cb.getHeldBody = [](int hand) -> const void* { return vrphys::GetHeldBody(hand); };
        cb.isGameplayVR     = []() -> bool { return g_xrOk && g_xr.Ready() && g_gameplayMode.load(); };
        cb.isPaused         = []() -> bool { return g_pausedInGame; };
        cb.isCutsceneHidden = []() -> bool { return g_scriptHideHands.load(std::memory_order_acquire); };
        cb.isTerminalLaserEnabled = []() -> bool { return g_terminalLaserEnabled; };
        cb.getPlayerState   = []() -> int  { return g_playerState.load(std::memory_order_relaxed); };
        cb.getWorldScale    = []() -> float { return g_worldScale; };
        vrinteract::InstallHooks(cb, Log);

        vrinv::HostCallbacks icb{};
        icb.runGlobalFunc       = cb.runGlobalFunc;
        icb.pulseHaptic         = cb.pulseHaptic;
        icb.markHintNear        = cb.markHintNear;
        icb.forceLatchBody      = cb.forceLatchBody;
        icb.releaseBody         = cb.releaseBody;
        icb.getHeldBody         = cb.getHeldBody;
        icb.registerGripProfile = [](const void* raw, void* owner, const char* prof) {
            vrphys::RegisterGripProfile(raw, owner, prof);
        };
        icb.clearGripProfiles   = []() { vrphys::ClearGripProfiles(); };
        icb.inShoulderSlot      = [](int slot, const float hp[3], float yaw, const float handP[3], float sc, bool deposit) -> bool {
            return vrcomfort::InShoulderSlot(slot, hp, yaw, handP, sc, deposit);
        };
        icb.isGameplayVR        = cb.isGameplayVR;
        icb.isPaused            = cb.isPaused;
        icb.isCutsceneHidden    = cb.isCutsceneHidden;
        icb.getPlayerState      = cb.getPlayerState;
        icb.getWorldScale       = cb.getWorldScale;
        vrinv::Init(icb, Log);
    }

    if (const char* am = getenv("HPL3VR_AUDIO_MODE")) {
        g_audioMode = std::atoi(am);
    }
    p_EventListener = (PFN_EventListener)dlsym(
        RTLD_DEFAULT, "_ZN4FMOD11EventSystem23set3DListenerAttributesEiPK11FMOD_VECTORS3_S3_S3_");
    p_EventUpdate = (PFN_EventUpdate)dlsym(
        RTLD_DEFAULT, "_ZN4FMOD11EventSystem6updateEv");
    if (p_EventListener && p_EventUpdate) {
        install("_ZN3hpl18cLowLevelSoundFmod11UpdateSoundEf",
                (void*)d_AudioUpdate, (void**)&o_AudioUpdate);
        install("_ZN3hpl18cLowLevelSoundFmodD2Ev",
                (void*)d_AudioDestroy, (void**)&o_AudioDestroy);
        Log("VR audio hooks ready (mode=%d, 0=off 1=HMD-listener 2=binaural-HRTF)", g_audioMode);
    } else {
        Log("VR audio skipped: FMOD EventSystem symbols not resolved (%p, %p)",
            (void*)p_EventListener, (void*)p_EventUpdate);
    }
}

// ----------------------------------------- OpenXR controller -> SDL2 bridge
static Uint32 GetSomaWindowID() {
    if (!g_sdlWindow) return 0;
    using Fn = Uint32 (*)(SDL_Window*);
    static Fn real_fn = (Fn)dlsym(RTLD_NEXT, "SDL_GetWindowID");
    return real_fn ? real_fn(g_sdlWindow) : 1;
}

static void QueueKey(SDL_Scancode sc, SDL_Keycode sym, bool down) {
    SDL_Event ev{};
    ev.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    ev.key.timestamp = (Uint32)(NowSec() * 1000.0);
    ev.key.windowID = GetSomaWindowID();
    ev.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    ev.key.repeat = 0;
    ev.key.keysym.scancode = sc;
    ev.key.keysym.sym = sym;
    ev.key.keysym.mod = KMOD_NONE;
    std::lock_guard<std::mutex> lk(g_sdlEventMutex);
    g_sdlEvents.push_back(ev);
}

static void QueueMouseButton(Uint8 button, bool down) {
    SDL_Event ev{};
    ev.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
    ev.button.timestamp = (Uint32)(NowSec() * 1000.0);
    ev.button.windowID = GetSomaWindowID();
    ev.button.which = 0;
    ev.button.button = button;
    ev.button.state = down ? SDL_PRESSED : SDL_RELEASED;
    ev.button.clicks = 1;
    ev.button.x = (Sint32)g_menuCursorX;
    ev.button.y = (Sint32)g_menuCursorY;
    std::lock_guard<std::mutex> lk(g_sdlEventMutex);
    g_sdlEvents.push_back(ev);
}

static void QueueMouseMotion(int x, int y, int xrel, int yrel) {
    SDL_Event ev{};
    ev.type = SDL_MOUSEMOTION;
    ev.motion.timestamp = (Uint32)(NowSec() * 1000.0);
    ev.motion.windowID = GetSomaWindowID();
    ev.motion.which = 0;
    ev.motion.state = 0;
    ev.motion.x = x;
    ev.motion.y = y;
    ev.motion.xrel = xrel;
    ev.motion.yrel = yrel;
    std::lock_guard<std::mutex> lk(g_sdlEventMutex);
    g_sdlEvents.push_back(ev);
}

static void UpdateControllerInput() {
    if (!g_xrOk || !g_xr.Ready()) return;
    g_xr.SyncInput();
    if (g_inputMode.load(std::memory_order_acquire) != 0) return;

    const xrs::InputState& rawIn = g_xr.Input();
    if (!rawIn.active) return;
    xrs::InputState in = rawIn;
    ApplyGrabSwap(in.triggerL, in.gripL, in.triggerR, in.gripR);

    static bool loggedFirstCtrl = false;
    if (!loggedFirstCtrl &&
        (std::fabs(in.moveX) > 0.1f || std::fabs(in.moveY) > 0.1f ||
         std::fabs(in.turnX) > 0.1f || std::fabs(in.turnY) > 0.1f ||
         in.triggerL > 0.1f || in.triggerR > 0.1f ||
         in.btnA || in.btnB || in.btnX || in.btnY || in.menu)) {
        loggedFirstCtrl = true;
        Log("First VR controller input received! move=(%.2f,%.2f) turn=(%.2f,%.2f) trig=(%.2f,%.2f) A=%d B=%d X=%d Y=%d M=%d",
            in.moveX, in.moveY, in.turnX, in.turnY, in.triggerL, in.triggerR,
            in.btnA, in.btnB, in.btnX, in.btnY, in.menu);
    }

    auto syncKey = [](bool& prev, bool cur, SDL_Scancode sc, SDL_Keycode sym) {
        if (cur != prev) {
            prev = cur;
            QueueKey(sc, sym, cur);
        }
    };
    auto syncBtn = [](bool& prev, bool cur, Uint8 btn) {
        if (cur != prev) {
            prev = cur;
            QueueMouseButton(btn, cur);
        }
    };

    // Live VRBIND button capture listener (matching source/s26n.c:4953-4977 s26n_buttons_update):
    // requires a single button press and suppresses all role/extra actions while listening
    // or until all 14 buttons are released after applying/cancelling a binding.
    int pressedCount = 0, pressedIdx = -1;
    for (int k = 0; k < 14; ++k) {
        if (in.rawBtn[k]) { ++pressedCount; pressedIdx = k; }
    }
    if (g_bindListenRole >= 0 && g_bindPropRole < 0) {
        if (g_bindWaitRelease) {
            if (pressedCount == 0) g_bindWaitRelease = false;
        } else if (pressedCount == 1 && pressedIdx >= 0) {
            g_bindPropRole = g_bindListenRole;
            g_bindPropSrc  = pressedIdx;
            g_bindListenRole = -1;
            g_bindSuppress = true;
        }
    } else if (g_bindSuppress && pressedCount == 0) {
        g_bindSuppress = false;
    }
    const bool bindBlocked = (g_bindListenRole >= 0) || g_bindSuppress;

    // On Steam Frame controllers, default Role 6 (Recall Omni-Tool) to D-Pad Down (src 8)
    // unless the user explicitly changed or cleared Role 6 in VR Settings -> Controls.
    const bool isSteamFrame = (g_xr.ProfileIndex(0) == 5) || (g_xr.ProfileIndex(1) == 5);
    if (isSteamFrame && !g_bindRole6Touched && g_bindMap[6] == 14) {
        bool used = false;
        for (int r = 0; r < 6; ++r) if (g_bindMap[r] == 8) used = true;
        if (!used) {
            g_bindMap[6] = 8;
            Log("Steam Frame detected: default Recall Omni-Tool bound to D-Pad Down (src 8)");
        }
    }

    auto roleDown = [&](int role) -> bool {
        if (bindBlocked || role < 0 || role >= 7) return false;
        int src = g_bindMap[role];
        return (src >= 0 && src < 14) ? in.rawBtn[src] : false;
    };
    auto extraUnmapped = [&](int src) -> bool {
        if (bindBlocked || src < 6 || src >= 14 || !in.rawBtn[src]) return false;
        for (int r = 0; r < 7; ++r) if (g_bindMap[r] == src) return false;
        return true;
    };

    // Role 3 (Center Camera: D-Pad Up on Frame / Left Y on Touch / Left B on Index)
    // or L3+R3 recenters XR origin & re-anchors the floating menu quad in front of your face.
    bool recenter = (in.stickL && in.stickR) || roleDown(3);
    if (recenter && !g_ctrlPrev.recenter) {
        g_xrOriginSet = false;
        ++g_recenterEpoch;
        g_waistCalibrated = false;
        g_menuQuadAnchored = false;
        Log("Recentering VR origin + menu quad (%s)", (in.stickL && in.stickR) ? "L3+R3" : "CenterCamera");
    }
    g_ctrlPrev.recenter = recenter;

    // Role 5 (Hand Rebase: default R3, hold 1.0s) rebases VR origin/hand alignment with haptic confirmation.
    {
        static double s_rebaseHoldStart = 0.0;
        static bool   s_rebaseFired     = false;
        const bool rebaseHeld = roleDown(5) && !(in.stickL && in.stickR);
        if (!rebaseHeld) {
            s_rebaseHoldStart = 0.0;
            s_rebaseFired = false;
        } else {
            const double now = NowSec();
            if (s_rebaseHoldStart == 0.0) s_rebaseHoldStart = now;
            if (!s_rebaseFired && (now - s_rebaseHoldStart) >= 1.0) {
                s_rebaseFired = true;
                g_xrOriginSet = false;
                ++g_recenterEpoch;
                g_waistCalibrated = false;
                g_xr.PulseHaptic(0, 0.35f, 0.04f);
                g_xr.PulseHaptic(1, 0.35f, 0.04f);
                Log("Hand/origin rebased (Role 5 hold 1s)");
            }
        }
    }

    // Death retry prompt: require neutral release then any fresh controller press (source/s26n.c:4857-4862).
    if (g_deathReady.load(std::memory_order_acquire)) {
        const bool anyBtn = in.btnA || in.btnB || in.btnX || in.btnY ||
                            in.stickL || in.stickR ||
                            in.triggerL > 0.55f || in.triggerR > 0.55f ||
                            in.gripL > 0.55f || in.gripR > 0.55f;
        if (!anyBtn) {
            g_deathNeutral = true;
        } else if (g_deathNeutral) {
            g_deathNeutral = false;
            g_deathRetry.store(true, std::memory_order_release);
        }
    } else {
        g_deathNeutral = false;
    }

    const bool gameplay = g_gameplayMode.load();
    if (!gameplay) {
        g_moveAnalogX.store(0.0f, std::memory_order_relaxed);
        g_moveAnalogY.store(0.0f, std::memory_order_relaxed);
        // Release movement & terminal arrow keys if we just entered menu.
        syncKey(g_ctrlPrev.w, false, SDL_SCANCODE_W, SDLK_w);
        syncKey(g_ctrlPrev.s, false, SDL_SCANCODE_S, SDLK_s);
        syncKey(g_ctrlPrev.a, false, SDL_SCANCODE_A, SDLK_a);
        syncKey(g_ctrlPrev.d, false, SDL_SCANCODE_D, SDLK_d);
        syncKey(g_ctrlPrev.up,    false, SDL_SCANCODE_UP,    SDLK_UP);
        syncKey(g_ctrlPrev.down,  false, SDL_SCANCODE_DOWN,  SDLK_DOWN);
        syncKey(g_ctrlPrev.left,  false, SDL_SCANCODE_LEFT,  SDLK_LEFT);
        syncKey(g_ctrlPrev.right, false, SDL_SCANCODE_RIGHT, SDLK_RIGHT);

        // Move menu cursor with right-hand ray intersection on the floating quad (matching
        // source/s26n.c:7373-7378), with thumbstick movement always available as fallback.
        if (!g_menuCursorInit && g_fullW > 0 && g_fullH > 0) {
            g_menuCursorX = g_fullW * 0.5f;
            g_menuCursorY = g_fullH * 0.5f;
            g_menuCursorInit = true;
        }
        bool rayMenuHit = false;
        if (g_menuQuadAnchored && (in.aimValid[1] || in.handValid[1]) && g_fullW > 0 && g_fullH > 0) {
            const XrPosef& ap = in.aimValid[1] ? in.aimPose[1] : in.handPose[1];
            auto qRot = [](const XrQuaternionf& q, float vx, float vy, float vz, float out[3]) {
                float tx = 2.0f * (q.y * vz - q.z * vy);
                float ty = 2.0f * (q.z * vx - q.x * vz);
                float tz = 2.0f * (q.x * vy - q.y * vx);
                out[0] = vx + q.w * tx + (q.y * tz - q.z * ty);
                out[1] = vy + q.w * ty + (q.z * tx - q.x * tz);
                out[2] = vz + q.w * tz + (q.x * ty - q.y * tx);
            };
            float d[3];
            qRot(ap.orientation, 0.0f, 0.0f, -1.0f, d);
            XrQuaternionf qi = {
                -g_menuQuadPose.orientation.x, -g_menuQuadPose.orientation.y,
                -g_menuQuadPose.orientation.z,  g_menuQuadPose.orientation.w
            };
            float rel[3] = {
                ap.position.x - g_menuQuadPose.position.x,
                ap.position.y - g_menuQuadPose.position.y,
                ap.position.z - g_menuQuadPose.position.z
            };
            float ro[3], rd[3];
            qRot(qi, rel[0], rel[1], rel[2], ro);
            qRot(qi, d[0], d[1], d[2], rd);
            if (std::fabs(rd[2]) > 1e-5f) {
                float t = -ro[2] / rd[2];
                if (t > 0.0f) {
                    const float aspect = (float)g_fullW / (float)g_fullH;
                    const float quadW = 2.0f;
                    const float quadH = quadW / aspect;
                    float u = (ro[0] + rd[0] * t) / quadW + 0.5f;
                    float v = 0.5f - (ro[1] + rd[1] * t) / quadH;
                    if (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f) {
                        rayMenuHit = true;
                        float nx = u * (float)(g_fullW - 1);
                        float ny = v * (float)(g_fullH - 1);
                        int dx = (int)std::lround(nx - g_menuCursorX);
                        int dy = (int)std::lround(ny - g_menuCursorY);
                        g_menuCursorX = nx;
                        g_menuCursorY = ny;
                        if (dx != 0 || dy != 0) {
                            QueueMouseMotion((int)g_menuCursorX, (int)g_menuCursorY, dx, dy);
                        }
                    }
                }
            }
        }
        if (!rayMenuHit) {
            float sx = (std::fabs(in.turnX) > std::fabs(in.moveX)) ? in.turnX : in.moveX;
            float sy = (std::fabs(in.turnY) > std::fabs(in.moveY)) ? in.turnY : in.moveY;
            if (std::fabs(sx) < 0.15f) sx = 0.0f;
            if (std::fabs(sy) < 0.15f) sy = 0.0f;
            if ((sx != 0.0f || sy != 0.0f) && g_fullW > 0 && g_fullH > 0) {
                float speed = (float)g_fullH * 0.015f;
                float nx = std::max(0.0f, std::min((float)(g_fullW - 1), g_menuCursorX + sx * speed));
                float ny = std::max(0.0f, std::min((float)(g_fullH - 1), g_menuCursorY - sy * speed));
                int dx = (int)std::lround(nx - g_menuCursorX);
                int dy = (int)std::lround(ny - g_menuCursorY);
                g_menuCursorX = nx;
                g_menuCursorY = ny;
                if (dx != 0 || dy != 0) {
                    QueueMouseMotion((int)g_menuCursorX, (int)g_menuCursorY, dx, dy);
                }
            }
        }

        // Right trigger or Role 0 (Right A) clicks; Role 1 (Right B), Role 2 (Pause), or Menu presses Escape.
        syncBtn(g_ctrlPrev.lmb, (in.triggerR > 0.55f) || roleDown(0), SDL_BUTTON_LEFT);
        syncBtn(g_ctrlPrev.rmb, (in.triggerL > 0.55f), SDL_BUTTON_RIGHT);
        syncKey(g_ctrlPrev.esc, (!bindBlocked && in.menu) || roleDown(1) || roleDown(2) || extraUnmapped(13), SDL_SCANCODE_ESCAPE, SDLK_ESCAPE);
    } else {
        const int pState = g_playerState.load(std::memory_order_relaxed);
        const bool inTerminal = (pState == 8 || pState == 9);
        const bool inRead     = (pState == 10);
        const bool inZoom     = (pState == 18);
        const bool constrainedDrag = (pState >= 2 && pState <= 7) || (pState == 13);

        // Respect Movement Hand setting (VRCOMFORT/A: 0=Left stick moves, 1=Right stick moves).
        const float rawMoveX = g_swapMoveHand ? in.turnX : in.moveX;
        const float rawMoveY = g_swapMoveHand ? in.turnY : in.moveY;
        const float rawTurnX = g_swapMoveHand ? in.moveX : in.turnX;
        const float rawTurnY = g_swapMoveHand ? in.moveY : in.turnY;

        // Update optional waist tracker heading + continuous torso/shoulder heading
        // (shared source/shoulders_core_r.inc) for Body/Hip locomotion and shoulder holsters.
        g_waistValidCur = false;
        if (g_xrOriginSet && g_xr.View(0).valid && g_xr.View(1).valid) {
            float hp[3] = {
                0.5f * (g_xr.View(0).pose.position.x + g_xr.View(1).pose.position.x),
                0.5f * (g_xr.View(0).pose.position.y + g_xr.View(1).pose.position.y),
                0.5f * (g_xr.View(0).pose.position.z + g_xr.View(1).pose.position.z)
            };
            const auto& q = g_xr.View(0).pose.orientation;
            const float fx = -2.0f * (q.x * q.z + q.w * q.y);
            const float fz = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
            const float hLen = std::hypot(fx, fz);
            const float hYaw = (hLen > 1e-4f) ? std::atan2(-fx, -fz) : 0.0f;
            if (in.waistValid && hLen > 0.15f) {
                g_waistValidCur = ComputeWaistHeading(in.waistPose.orientation,
                                                      -fz / hLen, -fx / hLen,
                                                      g_waistC, g_waistS, g_waistYaw);
            }
            float handPos[2][3] = {};
            bool handOk[2] = { in.handValid[0], in.handValid[1] };
            for (int h = 0; h < 2; ++h) {
                handPos[h][0] = in.handPose[h].position.x;
                handPos[h][1] = in.handPose[h].position.y;
                handPos[h][2] = in.handPose[h].position.z;
            }
            vrcomfort::UpdateTorsoHeading(NowSec(), g_recenterEpoch, true,
                                          hp, hYaw, hLen, handOk, handPos,
                                          g_waistValidCur, g_waistYaw);
        }

        // Gameplay locomotion (matching source/s26n.c:4745-4810 & 19513-19524):
        // moveMode: 0=HMD, 1=left-hand, 2=right-hand, 3=body (torso), 4=hip tracker; raw Y on ladders.
        float locX = 0.0f, locY = 0.0f;
        if (!inTerminal) {
            float r = std::sqrt(rawMoveX * rawMoveX + rawMoveY * rawMoveY);
            if (r > 0.18f) {
                float scaled = std::min(1.0f, (r - 0.18f) / 0.82f) / r;
                float inX = rawMoveX * scaled;
                float inY = rawMoveY * scaled;
                float c = 1.0f, s = 0.0f;
                const bool onLadder = (pState == 11);
                if (!onLadder) {
                    if (g_cfg.moveMode == 4 && g_waistValidCur) {
                        c = g_waistC;
                        s = g_waistS;
                    } else if (g_cfg.moveMode == 3) {
                        float torsoYaw = 0.0f;
                        if (vrcomfort::GetTorsoYaw(&torsoYaw)) {
                            c = std::cos(torsoYaw);
                            s = std::sin(torsoYaw);
                        }
                    } else {
                        const bool useHandL = (g_cfg.moveMode == 1) && in.handValid[0];
                        const bool useHandR = (g_cfg.moveMode == 2) && in.handValid[1];
                        const bool haveHmd  = g_xr.View(0).valid;
                        if (useHandL || useHandR || haveHmd) {
                            const XrQuaternionf& q = useHandL ? in.handPose[0].orientation
                                                   : useHandR ? in.handPose[1].orientation
                                                              : g_xr.View(0).pose.orientation;
                            float fx = -2.0f * (q.x * q.z + q.w * q.y);
                            float fz = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
                            float n  = std::sqrt(fx * fx + fz * fz);
                            if (n > 0.15f) {
                                c = -fz / n;
                                s = -fx / n;
                            }
                        }
                    }
                }
                locX = c * inX - s * inY;
                locY = s * inX + c * inY;
            }
        }
        const bool analogReady = (o_InputHandlerUpdate != nullptr && p_BroadcastAnalog != nullptr);
        if (!inTerminal && analogReady) {
            g_moveAnalogX.store(locX, std::memory_order_relaxed);
            g_moveAnalogY.store(locY, std::memory_order_relaxed);
        } else {
            g_moveAnalogX.store(0.0f, std::memory_order_relaxed);
            g_moveAnalogY.store(0.0f, std::memory_order_relaxed);
        }
        syncKey(g_ctrlPrev.w, !inTerminal && !analogReady && locY >  0.30f, SDL_SCANCODE_W, SDLK_w);
        syncKey(g_ctrlPrev.s, !inTerminal && !analogReady && locY < -0.30f, SDL_SCANCODE_S, SDLK_s);
        syncKey(g_ctrlPrev.a, !inTerminal && !analogReady && locX < -0.30f, SDL_SCANCODE_A, SDLK_a);
        syncKey(g_ctrlPrev.d, !inTerminal && !analogReady && locX >  0.30f, SDL_SCANCODE_D, SDLK_d);
        syncKey(g_ctrlPrev.up,    inTerminal && rawMoveY >  0.35f, SDL_SCANCODE_UP,    SDLK_UP);
        syncKey(g_ctrlPrev.down,  inTerminal && rawMoveY < -0.35f, SDL_SCANCODE_DOWN,  SDLK_DOWN);
        syncKey(g_ctrlPrev.left,  inTerminal && rawMoveX < -0.35f, SDL_SCANCODE_LEFT,  SDLK_LEFT);
        syncKey(g_ctrlPrev.right, inTerminal && rawMoveX >  0.35f, SDL_SCANCODE_RIGHT, SDLK_RIGHT);

        // Double-tap forward sprint (exact port of source/s26n.c:5002-5018 s26db_sprint_tick).
        static double s_dtLast = 0.0, s_dtFirst = 0.0;
        static bool   s_dtReady = false, s_dtFwd = false, s_dtRun = false;
        {
            const double now = NowSec();
            const bool allowDt = g_doubleTapSprint && !inTerminal && !inRead && !inZoom && (pState == 0 || pState == 1);
            if (!allowDt) {
                s_dtLast = s_dtFirst = 0.0; s_dtReady = s_dtFwd = s_dtRun = false;
            } else {
                if (s_dtLast == 0.0 || (now - s_dtLast) > 0.25) {
                    s_dtFirst = 0.0; s_dtReady = s_dtFwd = s_dtRun = false;
                }
                s_dtLast = now;
                if (rawMoveX * rawMoveX + rawMoveY * rawMoveY <= 0.04f) {
                    s_dtRun = false; s_dtFwd = false; s_dtReady = true;
                }
                if (s_dtFirst > 0.0 && (now - s_dtFirst) > 0.35) s_dtFirst = 0.0;
                if (s_dtReady && !s_dtFwd && rawMoveY >= 0.70f && rawMoveX >= -0.50f && rawMoveX <= 0.50f) {
                    s_dtFwd = true; s_dtReady = false;
                    if (s_dtFirst > 0.0) { s_dtRun = true; s_dtFirst = 0.0; }
                    else s_dtFirst = now;
                }
            }
        }

        // Physical crouch: ducking HMD >34cm below standing origin toggles MoveState_Normal's
        // non-doubling physical crouch (hysteresis 24cm, respects ceiling checks), with
        // LeftControl fallback if the MoveState_Normal overlay isn't active.
        static bool s_physCrouched = false;
        static int  s_physCrouchPulse = 0;
        if (g_cfg.physicalCrouch && g_xrOriginSet && (pState == 0 || pState == 1) &&
            g_xr.View(0).valid && g_xr.View(1).valid) {
            float headY = 0.5f * (g_xr.View(0).pose.position.y + g_xr.View(1).pose.position.y);
            float dropY = (g_xrOrigin[1] - headY) * g_worldScale;
            bool want = s_physCrouched ? (dropY > 0.24f) : (dropY > 0.34f);
            if (want != s_physCrouched) {
                s_physCrouched = want;
                bool handledByScript = false;
                if (g_menuRuntimeActivated && p_StaticRunGlobal) {
                    CowStringBuf<char, 32> sObj("MoveState_Normal");
                    CowStringBuf<char, 32> sCls("cScrMoveState_Normal");
                    CowStringBuf<char, 32> sFn(want ? "HPL3VR_PhysicalCrouchDown" : "HPL3VR_PhysicalCrouchUp");
                    handledByScript = p_StaticRunGlobal(sObj.stdStrPtr(), sCls.stdStrPtr(), sFn.stdStrPtr());
                }
                if (!handledByScript) s_physCrouchPulse = 2;
                Log("Physical crouch -> %s (drop=%.2fm, script=%d)",
                    want ? "CROUCH" : "STAND", dropY, handledByScript ? 1 : 0);
            }
        } else if (!g_cfg.physicalCrouch) {
            if (s_physCrouched && g_menuRuntimeActivated && p_StaticRunGlobal) {
                CowStringBuf<char, 32> sObj("MoveState_Normal");
                CowStringBuf<char, 32> sCls("cScrMoveState_Normal");
                CowStringBuf<char, 32> sFn("HPL3VR_PhysicalCrouchUp");
                p_StaticRunGlobal(sObj.stdStrPtr(), sCls.stdStrPtr(), sFn.stdStrPtr());
            }
            s_physCrouched = false;
        }
        bool physCrouchKey = false;
        if (s_physCrouchPulse > 0) { --s_physCrouchPulse; physCrouchKey = true; }

        // Head-touch flashlight gesture: hand near side of headset + trigger/grip toggles flashlight (F).
        static bool   s_headFlashPrev[2] = {false, false};
        static double s_headFlashCooldown = 0.0;
        static int    s_headFlashPulse = 0;
        if (g_cfg.headFlashlight && !inTerminal && !inRead && !inZoom &&
            g_xr.View(0).valid && g_xr.View(1).valid) {
            float hx = 0.5f * (g_xr.View(0).pose.position.x + g_xr.View(1).pose.position.x);
            float hy = 0.5f * (g_xr.View(0).pose.position.y + g_xr.View(1).pose.position.y);
            float hz = 0.5f * (g_xr.View(0).pose.position.z + g_xr.View(1).pose.position.z);
            const float act[2] = { std::max(in.triggerL, in.gripL), std::max(in.triggerR, in.gripR) };
            for (int h = 0; h < 2; ++h) {
                bool nearHead = false;
                if (in.handValid[h]) {
                    float dx = in.handPose[h].position.x - hx;
                    float dy = in.handPose[h].position.y - hy;
                    float dz = in.handPose[h].position.z - hz;
                    nearHead = (dx*dx + dy*dy + dz*dz) < (0.18f * 0.18f);
                }
                bool cur = nearHead && (act[h] > 0.65f);
                if (cur && !s_headFlashPrev[h] && (NowSec() - s_headFlashCooldown) > 0.45) {
                    s_headFlashCooldown = NowSec();
                    s_headFlashPulse = 2;
                    g_xr.PulseHaptic(h, 0.35f, 0.03f);
                    Log("Head-touch flashlight toggle (hand %d)", h);
                }
                s_headFlashPrev[h] = cur;
            }
        }
        bool headFlashKey = false;
        if (s_headFlashPulse > 0) { --s_headFlashPulse; headFlashKey = true; }

        // Shoulder holster quick-inventory fallback (Tab) ONLY when no physical Omni-Tool/key-item
        // is actively managed by vrinv's physical shoulder stow/retrieve.
        static bool   s_inShoulderPrev[2] = {false, false};
        static bool   s_shoulderGripPrev[2] = {false, false};
        static double s_shoulderBuzzTime[2] = {0.0, 0.0};
        static double s_shoulderCooldown = 0.0;
        static int    s_shoulderTabPulse = 0;
        if (g_cfg.shoulderHolster && !vrinv::HasAnyHolsterItem() && !inTerminal && !inRead && !inZoom &&
            g_xr.View(0).valid && g_xr.View(1).valid) {
            float headPos[3] = {
                0.5f * (g_xr.View(0).pose.position.x + g_xr.View(1).pose.position.x),
                0.5f * (g_xr.View(0).pose.position.y + g_xr.View(1).pose.position.y),
                0.5f * (g_xr.View(0).pose.position.z + g_xr.View(1).pose.position.z)
            };
            const auto& q = g_xr.View(0).pose.orientation;
            float torsoYaw = std::atan2(2.0f * (q.w * q.y + q.x * q.z),
                                        1.0f - 2.0f * (q.y * q.y + q.x * q.x));
            vrcomfort::GetTorsoYaw(&torsoYaw);
            const float grips[2] = { in.gripL, in.gripR };
            const double now = NowSec();
            for (int h = 0; h < 2; ++h) {
                bool inSlot = false;
                if (in.handValid[h]) {
                    float hp[3] = { in.handPose[h].position.x, in.handPose[h].position.y, in.handPose[h].position.z };
                    inSlot = vrcomfort::InShoulderSlot(h, headPos, torsoYaw, hp, g_worldScale);
                }
                if (inSlot && (!s_inShoulderPrev[h] || (now - s_shoulderBuzzTime[h]) > 0.14)) {
                    g_xr.PulseHaptic(h, 0.07f, 0.025f);
                    s_shoulderBuzzTime[h] = now;
                }
                bool gripDown = inSlot && (grips[h] > 0.65f);
                if (gripDown && !s_shoulderGripPrev[h] && (now - s_shoulderCooldown) > 0.50) {
                    s_shoulderCooldown = now;
                    s_shoulderTabPulse = 2;
                    g_xr.PulseHaptic(h, 0.35f, 0.035f);
                    Log("Shoulder holster quick-inventory trigger (hand %d)", h);
                }
                s_inShoulderPrev[h] = inSlot;
                s_shoulderGripPrev[h] = gripDown;
            }
        }
        bool shoulderTabKey = false;
        if (s_shoulderTabPulse > 0) { --s_shoulderTabPulse; shoulderTabKey = true; }

        // Turning (snap 30/45 deg or smooth), constrained prop drag, terminal cursor fallback, readable rotation
        int rx = 0, ry = 0;

        static bool   s_prevDragValid = false;
        static float  s_prevDragPos[3] = {};
        static float  s_handDragAccumX = 0.0f, s_handDragAccumY = 0.0f;
        static int    s_snapLatchedDir = 0;
        static double s_snapLastTime   = 0.0;

        // Only use mouse-delta cursor fallback in terminals if 3D hand-laser aiming is disabled/untracked.
        const bool termStickFallback = inTerminal && (!g_handAimEnabled || !in.handValid[1]);
        const bool directMech = g_mechActive.load(std::memory_order_acquire) &&
                                (pState == 3 || pState == 4 || pState == 5 || pState == 6);
        g_mechStickX.store(directMech ? rawTurnX : 0.0f, std::memory_order_relaxed);
        g_mechStickY.store(directMech ? rawTurnY : 0.0f, std::memory_order_relaxed);
        if (constrainedDrag && in.handValid[1]) {
            const float hx = in.handPose[1].position.x;
            const float hy = in.handPose[1].position.y;
            const float hz = in.handPose[1].position.z;
            if (s_prevDragValid) {
                float dpx = hx - s_prevDragPos[0];
                float dpy = hy - s_prevDragPos[1];
                float dpz = hz - s_prevDragPos[2];
                // Feed exact world-space 3D hand pull delta for PlayerState_Interact_Tear (state 7)
                if (pState == 7) {
                    const float cby = std::cos(g_curPlayerYaw), sby = std::sin(g_curPlayerYaw);
                    float wdx = ( cby * dpx + sby * dpz) * g_worldScale;
                    float wdy = dpy * g_worldScale;
                    float wdz = (-sby * dpx + cby * dpz) * g_worldScale;
                    std::lock_guard<std::mutex> lk(g_tearPullMutex);
                    g_tearPullDelta[0] += wdx;
                    g_tearPullDelta[1] += wdy;
                    g_tearPullDelta[2] += wdz;
                    g_tearPullValid = true;
                } else if (!directMech) {
                    // Fallback mouse-delta drag only when no HPL3 joint frame is bound.
                    float hYaw = 0.0f;
                    const xrs::EyeView& ev0 = g_xr.View(0);
                    if (ev0.valid) {
                        const float qx = ev0.pose.orientation.x, qy = ev0.pose.orientation.y;
                        const float qz = ev0.pose.orientation.z, qw = ev0.pose.orientation.w;
                        hYaw = std::atan2(2.0f * (qw * qy + qx * qz),
                                          1.0f - 2.0f * (qy * qy + qx * qx));
                    }
                    const float cy = std::cos(hYaw), sy = std::sin(hYaw);
                    const float dRight =  cy * dpx - sy * dpz;
                    const float dFwd   = -sy * dpx - cy * dpz;
                    const float dUp    =  dpy;

                    constexpr float kPxPerMeter = 420.0f;
                    s_handDragAccumX += dRight * kPxPerMeter;
                    s_handDragAccumY += -(dFwd + dUp) * kPxPerMeter;
                    int hrx = std::max(-28, std::min(28, (int)s_handDragAccumX));
                    int hry = std::max(-28, std::min(28, (int)s_handDragAccumY));
                    s_handDragAccumX -= (float)hrx;
                    s_handDragAccumY -= (float)hry;
                    rx += hrx;
                    ry += hry;
                }
            }
            s_prevDragPos[0] = hx;
            s_prevDragPos[1] = hy;
            s_prevDragPos[2] = hz;
            s_prevDragValid = true;
        } else {
            s_prevDragValid = false;
            s_handDragAccumX = 0.0f;
            s_handDragAccumY = 0.0f;
        }

        // Thumbstick cursor/turn/rotate
        float stickX = rawTurnX;
        float stickY = rawTurnY;
        if (termStickFallback) {
            if (std::fabs(rawMoveX) > std::fabs(stickX)) stickX = rawMoveX;
            if (std::fabs(rawMoveY) > std::fabs(stickY)) stickY = rawMoveY;
        }
        const float xSpeed = termStickFallback ? 18.0f : g_turnSpeed;
        const float ySpeed = termStickFallback ? 18.0f : g_turnSpeed;

        // Free-walk yaw turning (mode 0=smooth, 1=snap 30deg, 2=snap 45deg, 3=off)
        const bool freeTurnState = !inTerminal && !inRead && !inZoom && !constrainedDrag;
        if (freeTurnState && (g_turnMode == 1 || g_turnMode == 2)) {
            int dir = 0;
            if (stickX > 0.65f)       dir = -1; // right stick right -> negative yaw in HPL3
            else if (stickX < -0.65f) dir =  1; // right stick left  -> positive yaw in HPL3
            if (std::fabs(stickX) < 0.30f) {
                s_snapLatchedDir = 0;
            } else if (dir != 0) {
                double now = NowSec();
                if (dir != s_snapLatchedDir || (now - s_snapLastTime) >= 0.38) {
                    s_snapLatchedDir = dir;
                    s_snapLastTime   = now;
                    const float deg = (g_turnMode == 1) ? 30.0f : 45.0f;
                    const float rad = (float)dir * deg * (3.1415926535f / 180.0f);
                    void* player = g_playerObj;
                    if (!player && p_gpBase && *p_gpBase) {
                        player = *(void**)((uint8_t*)(*p_gpBase) + 0x120);
                    }
                    void* cb = (player && p_PlayerGetCharBody) ? p_PlayerGetCharBody(player) : nullptr;
                    if (cb && p_CharBodyAddYaw) {
                        p_CharBodyAddYaw(cb, rad);
                        g_baseYaw += rad;
                        if (g_cameraObj && o_CamAddYaw) o_CamAddYaw(g_cameraObj, rad);
                    }
                }
            }
            g_turnAccumX = 0.0f;
        } else if (!directMech && (!inTerminal || termStickFallback) && !(freeTurnState && g_turnMode == 3)) {
            if (std::fabs(stickX) > 0.16f) {
                g_turnAccumX += stickX * xSpeed;
                int tx = (int)g_turnAccumX;
                g_turnAccumX -= (float)tx;
                rx += tx;
            } else {
                g_turnAccumX = 0.0f;
            }
            const bool allowStickY = termStickFallback || inRead || constrainedDrag || (in.triggerR > 0.50f);
            if (allowStickY && std::fabs(stickY) > 0.16f) {
                g_turnAccumY -= stickY * ySpeed;
                int ty = (int)g_turnAccumY;
                g_turnAccumY -= (float)ty;
                ry += ty;
            } else {
                g_turnAccumY = 0.0f;
            }
        }
        if (rx != 0 || ry != 0) {
            g_pendingRelX += rx;
            g_pendingRelY += ry;
            if (g_fullW > 0 && g_fullH > 0) {
                g_menuCursorX = std::max(0.0f, std::min((float)(g_fullW - 1), g_menuCursorX + (float)rx));
                g_menuCursorY = std::max(0.0f, std::min((float)(g_fullH - 1), g_menuCursorY + (float)ry));
            }
            QueueMouseMotion((int)g_menuCursorX, (int)g_menuCursorY, rx, ry);
        }

        // Triggers, grips, remappable VRBIND roles (0=Jump/Accept, 1=Run/Back, 2=Pause,
        // 3=CenterCamera, 4=Crouch, 5=HandRebase, 6=RecallOmni), and Steam Frame extra buttons
        // (Right X / LB = Flashlight, Right Y / View = Inventory, RB = Secondary E, Menu = Pause).
        const bool modalBack = inTerminal || inRead || inZoom;
        const bool jumpBtn   = roleDown(0);
        const bool runBack   = roleDown(1);
        const bool pauseBtn  = (!bindBlocked && in.menu) || roleDown(2) || extraUnmapped(13);
        const bool crouchBtn = roleDown(4);
        const bool flashBtn  = headFlashKey || extraUnmapped(10) || extraUnmapped(6);
        const bool invBtn    = shoulderTabKey || extraUnmapped(11) || extraUnmapped(12);
        bool termTouchDown = false;
        if (inTerminal) vrinteract::GetTerminalTouchState(nullptr, &termTouchDown);
        // Right Grip outside shoulder slots & terminals also drives eAction_Interact so both
        // Trigger and Grip grab props, doors, levers, and tools naturally.
        bool rightHandInShoulder = false;
        if (in.handValid[1] && g_xr.View(0).valid && g_xr.View(1).valid) {
            float hp[3] = {
                0.5f * (g_xr.View(0).pose.position.x + g_xr.View(1).pose.position.x),
                0.5f * (g_xr.View(0).pose.position.y + g_xr.View(1).pose.position.y),
                0.5f * (g_xr.View(0).pose.position.z + g_xr.View(1).pose.position.z)
            };
            float rh[3] = { in.handPose[1].position.x, in.handPose[1].position.y, in.handPose[1].position.z };
            const auto& hq = g_xr.View(0).pose.orientation;
            float ty = std::atan2(2.0f * (hq.w * hq.y + hq.x * hq.z),
                                  1.0f - 2.0f * (hq.y * hq.y + hq.x * hq.x));
            vrcomfort::GetTorsoYaw(&ty);
            const bool dep = vrphys::IsHolding();
            rightHandInShoulder = vrcomfort::InShoulderSlot(0, hp, ty, rh, g_worldScale, dep) ||
                                  vrcomfort::InShoulderSlot(1, hp, ty, rh, g_worldScale, dep);
        }
        // Right Grip outside shoulder slots & terminals also drives eAction_Interact so both
        // Trigger and Grip grab props, doors, levers, and tools naturally.
        // Require a fresh Grip press outside shoulder slots while not already carrying a
        // force-latched item (so drawing the Omni-Tool over your right shoulder never fires LMB
        // when your hand moves forward out of the shoulder zone).
        static bool s_prevGripR = false;
        static bool s_gripInteractLatched = false;
        const bool gripRDown = (in.gripR > 0.55f);
        const bool gripRHeld = (in.gripR > 0.45f);
        if (!gripRHeld || inTerminal) {
            s_gripInteractLatched = false;
        } else if (gripRDown && !s_prevGripR && !rightHandInShoulder && !vrphys::GetHeldBody(1)) {
            s_gripInteractLatched = true;
        }
        s_prevGripR = gripRDown;
        const bool gripInteract = s_gripInteractLatched;
        // Require a fresh trigger release after entering terminal mode so the entry pull
        // cannot immediately click a widget on the newly focused screen. When a VRTERM
        // surface is active, vrinteract injects laser + fingertip clicks directly into
        // cImGui::Begin/SendAction, so suppress SDL_BUTTON_LEFT completely while inside.
        static bool s_prevInTerminal = false;
        static bool s_termEntryWaitRelease = false;
        if (inTerminal && !s_prevInTerminal) {
            if (in.triggerR > 0.35f || in.gripR > 0.35f) s_termEntryWaitRelease = true;
        }
        if (!inTerminal) {
            s_termEntryWaitRelease = false;
        } else if (s_termEntryWaitRelease && in.triggerR < 0.30f && in.gripR < 0.30f) {
            s_termEntryWaitRelease = false;
        }
        s_prevInTerminal = inTerminal;
        const bool vrTermDirect = inTerminal && vrinteract::IsTerminalSurfaceActive();
        const bool lmbWanted = vrTermDirect
            ? false
            : (((in.triggerR > 0.50f) && !s_termEntryWaitRelease) ||
               gripInteract ||
               (inTerminal && (jumpBtn || termTouchDown)));
        syncBtn(g_ctrlPrev.lmb,   lmbWanted, SDL_BUTTON_LEFT);
        syncBtn(g_ctrlPrev.rmb,   (in.triggerL > 0.50f) || (modalBack && runBack), SDL_BUTTON_RIGHT);
        syncKey(g_ctrlPrev.shift, (in.gripL > 0.50f) || s_dtRun || (!modalBack && runBack), SDL_SCANCODE_LSHIFT, SDLK_LSHIFT);
        syncKey(g_ctrlPrev.keyE,  extraUnmapped(7), SDL_SCANCODE_E, SDLK_e);
        syncKey(g_ctrlPrev.space, !inTerminal && jumpBtn, SDL_SCANCODE_SPACE, SDLK_SPACE);
        syncKey(g_ctrlPrev.lctrl, physCrouchKey || (!modalBack && crouchBtn), SDL_SCANCODE_LCTRL, SDLK_LCTRL);
        syncKey(g_ctrlPrev.keyF,  flashBtn, SDL_SCANCODE_F, SDLK_f);
        syncKey(g_ctrlPrev.keyTab, invBtn, SDL_SCANCODE_TAB, SDLK_TAB);
        syncKey(g_ctrlPrev.esc,   pauseBtn, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE);
    }
}

// ------------------------------------------------------ lifecycle & exports
__attribute__((constructor))
static void OnLoad() {
    // Only activate inside SOMA binaries (avoid child processes like vrenv.sh).
    if (!dlsym(RTLD_DEFAULT, "_ZN3hpl7cCamera10GetFrustumEb")) {
        return;
    }
    g_isSomaProcess = true;
    unsetenv("LD_PRELOAD");

    const char* sbs = getenv("HPL3VR_SBS");
    g_sbsFallback = (sbs && sbs[0] == '1');
    const char* noxr = getenv("HPL3VR_NO_XR");
    g_noXr = (noxr && noxr[0] == '1');
    vrcomfort::LoadSettings(g_cfg, Log);
    g_turnMode         = g_cfg.turnMode;
    g_turnSpeed        = g_cfg.turnSpeed;
    g_worldScale       = g_cfg.worldScale;
    g_audioMode        = g_cfg.audioMode;
    g_handAimEnabled   = g_cfg.handAim;
    g_terminalPullback = g_cfg.terminalPullback;
    g_readPullback     = g_cfg.readPullback;

    Log("=== libhpl3vr.so loaded into SOMA (SBS=%d NO_XR=%d turnMode=%d vig=%d moveMode=%d scale=%.2f) ===",
        g_sbsFallback ? 1 : 0, g_noXr ? 1 : 0,
        g_turnMode, g_cfg.vignetteMode, g_cfg.moveMode, g_worldScale);
    const char* rt = getenv("XR_RUNTIME_JSON");
    Log("XR_RUNTIME_JSON=%s", rt ? rt : "(unset)");

    InstallEngineHooks();
    if (g_cfg.textureBudget) ApplyTextureBudgetPolicy(true);
}

__attribute__((destructor))
static void OnUnload() {
    if (!g_isSomaProcess) return;
    if (g_xrOk) {
        g_xr.Shutdown();
        g_xrOk = false;
    }
    Log("=== libhpl3vr.so unloaded (frames=%llu render=%llu stereo=%llu getFrustum=%llu setProj=%llu) ===",
        (unsigned long long)g_frame.load(),
        (unsigned long long)g_renderCalls.load(),
        (unsigned long long)g_stereoFrames.load(),
        (unsigned long long)g_getFrustumCalls.load(),
        (unsigned long long)g_setProjCalls.load());
    if (g_logFile) {
        fclose(g_logFile);
        g_logFile = nullptr;
    }
}

extern "C" {

__GLXextFuncPtr glXGetProcAddressARB(const GLubyte* procName) {
    using Fn = __GLXextFuncPtr (*)(const GLubyte*);
    static Fn real_fn = (Fn)dlsym(RTLD_NEXT, "glXGetProcAddressARB");
    __GLXextFuncPtr p = real_fn ? real_fn(procName) : nullptr;
    if (!g_isSomaProcess || !procName || !p) return p;

    const char* name = (const char*)procName;
    if (std::strcmp(name, "glBindFramebuffer") == 0) {
        p_glBindFramebuffer = (PFN_BindFramebuffer)p;
        return (__GLXextFuncPtr)Wrap_glBindFramebuffer;
    }
    if (std::strcmp(name, "glBindFramebufferEXT") == 0) {
        p_glBindFramebufferEXT = (PFN_BindFramebuffer)p;
        return (__GLXextFuncPtr)Wrap_glBindFramebufferEXT;
    }
    return p;
}

__GLXextFuncPtr glXGetProcAddress(const GLubyte* procName) {
    using Fn = __GLXextFuncPtr (*)(const GLubyte*);
    static Fn real_fn = (Fn)dlsym(RTLD_NEXT, "glXGetProcAddress");
    __GLXextFuncPtr p = real_fn ? real_fn(procName) : nullptr;
    if (!g_isSomaProcess || !procName || !p) return p;

    const char* name = (const char*)procName;
    if (std::strcmp(name, "glBindFramebuffer") == 0) {
        p_glBindFramebuffer = (PFN_BindFramebuffer)p;
        return (__GLXextFuncPtr)Wrap_glBindFramebuffer;
    }
    if (std::strcmp(name, "glBindFramebufferEXT") == 0) {
        p_glBindFramebufferEXT = (PFN_BindFramebuffer)p;
        return (__GLXextFuncPtr)Wrap_glBindFramebufferEXT;
    }
    return p;
}

SDL_Window* SDL_GetMouseFocus(void) {
    using Fn = SDL_Window* (*)(void);
    static Fn real_fn = (Fn)dlsym(RTLD_NEXT, "SDL_GetMouseFocus");
    if (g_isSomaProcess && (g_xrOk || g_sbsFallback) && g_sdlWindow) {
        return g_sdlWindow;
    }
    return real_fn ? real_fn() : nullptr;
}

SDL_Window* SDL_GetKeyboardFocus(void) {
    using Fn = SDL_Window* (*)(void);
    static Fn real_fn = (Fn)dlsym(RTLD_NEXT, "SDL_GetKeyboardFocus");
    if (g_isSomaProcess && (g_xrOk || g_sbsFallback) && g_sdlWindow) {
        return g_sdlWindow;
    }
    return real_fn ? real_fn() : nullptr;
}

int SDL_PollEvent(SDL_Event* event) {
    using Fn = int (*)(SDL_Event*);
    static Fn real_fn = (Fn)dlsym(RTLD_NEXT, "SDL_PollEvent");
    if (g_isSomaProcess && event) {
        std::lock_guard<std::mutex> lk(g_sdlEventMutex);
        if (!g_sdlEvents.empty()) {
            *event = g_sdlEvents.front();
            g_sdlEvents.pop_front();
            return 1;
        }
    }
    return real_fn ? real_fn(event) : 0;
}

Uint32 SDL_GetRelativeMouseState(int* x, int* y) {
    using Fn = Uint32 (*)(int*, int*);
    static Fn real_fn = (Fn)dlsym(RTLD_NEXT, "SDL_GetRelativeMouseState");
    int rx = 0, ry = 0;
    Uint32 buttons = real_fn ? real_fn(&rx, &ry) : 0;
    if (g_isSomaProcess) {
        if (g_pendingRelX != 0) { rx += g_pendingRelX; g_pendingRelX = 0; }
        if (g_pendingRelY != 0) { ry += g_pendingRelY; g_pendingRelY = 0; }
    }
    if (x) *x = rx;
    if (y) *y = ry;
    return buttons;
}

int SDL_GL_SetSwapInterval(int interval) {
    using Fn = int (*)(int);
    static Fn real_fn = (Fn)dlsym(RTLD_NEXT, "SDL_GL_SetSwapInterval");
    if (!g_isSomaProcess) return real_fn ? real_fn(interval) : 0;
    if (g_xrOk) {
        Log("SDL_GL_SetSwapInterval(%d) -> forcing 0 for OpenXR pacing", interval);
        return real_fn ? real_fn(0) : 0;
    }
    return real_fn ? real_fn(interval) : 0;
}

void SDL_GL_SwapWindow(SDL_Window* window) {
    using Fn = void (*)(SDL_Window*);
    static Fn real_swap = (Fn)dlsym(RTLD_NEXT, "SDL_GL_SwapWindow");
    if (!g_isSomaProcess) {
        if (real_swap) real_swap(window);
        return;
    }
    g_sdlWindow = window;

    uint64_t n = ++g_frame;

    GLint vp[4] = {0, 0, 0, 0};
    glGetIntegerv(GL_VIEWPORT, vp);
    if (vp[2] > 0 && vp[3] > 0) {
        g_fullW = vp[2];
        g_fullH = vp[3];
    }

    if (n == 1) {
        const char* ver = (const char*)glGetString(GL_VERSION);
        const char* ren = (const char*)glGetString(GL_RENDERER);
        Log("First SDL_GL_SwapWindow: viewport=%dx%d | GL=%s | %s",
            g_fullW, g_fullH, ver ? ver : "(null)", ren ? ren : "(null)");
    }

    if (!g_xrAttempted && !g_noXr) {
        g_xrAttempted = true;
        g_xrOk = g_xr.Init(Log);
        Log("OpenXR Init result: %s", g_xrOk ? "OK" : "FAILED");
        if (g_xrOk) {
            using SetSwapFn = int (*)(int);
            static SetSwapFn real_set_swap = (SetSwapFn)dlsym(RTLD_NEXT, "SDL_GL_SetSwapInterval");
            if (real_set_swap) real_set_swap(0);
        }
    }

    if (g_xrOk) {
        // Retry activating MenuHandler's VR Settings UI once SOMA finishes loading its script modules.
        if (!g_menuRuntimeActivated && g_menuOverlayEnabled && g_xr.Ready() && p_StaticRunGlobal &&
            (n == 10 || (n % 60) == 0)) {
            CowStringBuf<char, 32> sObj("MenuHandler");
            CowStringBuf<char, 32> sCls("cScrMenuHandler");
            CowStringBuf<char, 32> sFn("HPL3VR_RuntimeActiveOn");
            g_inMenuStartupPublish = true;
            bool ok = p_StaticRunGlobal(sObj.stdStrPtr(), sCls.stdStrPtr(), sFn.stdStrPtr());
            g_inMenuStartupPublish = false;
            if (ok) {
                g_menuRuntimeActivated = true;
                Log("MenuHandler::HPL3VR_RuntimeActiveOn() -> OK (in-game VR Settings active, frame=%llu)",
                    (unsigned long long)n);
            }
        }

        // PlayerHandsHandler msHandModel sync (matching source/s26n.c H57.55bl):
        // query on gameplay entry and periodically (every ~60 stereo frames, no-op when unchanged)
        // so late post-load save deserialization and map transitions always swap suit hands immediately.
        if (g_gameplayMode.load() && g_menuRuntimeActivated && g_xr.Ready() && p_StaticRunGlobal) {
            uint64_t sf = g_stereoFrames.load();
            if (g_handFamilyRefreshPending || (sf > 0 && (sf % 60) == 0)) {
                CowStringBuf<char, 32> sObj("PlayerHandsHandler");
                CowStringBuf<char, 32> sCls("cScrPlayerHandsHandler");
                CowStringBuf<char, 40> sFn("HPL3VR_PublishHandFamilyBootstrap");
                if (p_StaticRunGlobal(sObj.stdStrPtr(), sCls.stdStrPtr(), sFn.stdStrPtr())) {
                    g_handFamilyRefreshPending = false;
                }
            }
        }

        // Optional unattended test helper:
        //   HPL3VR_AUTO_START=newgame       -> calls cGlobalScriptFuncs::StartNewGame() on main menu
        //   HPL3VR_AUTO_START=newgame_save  -> starts new game and triggers AutoSave() once in-game
        //   HPL3VR_AUTO_START=continue      -> loads newest save from ~/.local/share/frictionalgames/Soma/Main/Default
        static int s_autoStartStage = 0;
        if (const char* autoStart = getenv("HPL3VR_AUTO_START")) {
            if (autoStart[0] && g_xr.Ready()) {
                if (s_autoStartStage == 0 && n >= 440 && !g_gameplayMode.load()) {
                    if (std::strcmp(autoStart, "newgame") == 0 || std::strcmp(autoStart, "newgame_save") == 0) {
                        using StartNewFn = void (*)();
                        auto fn = (StartNewFn)dlsym(RTLD_DEFAULT, "_ZN18cGlobalScriptFuncs12StartNewGameEv");
                        if (fn) {
                            Log("Auto-start (%s): calling cGlobalScriptFuncs::StartNewGame() at frame %llu",
                                autoStart, (unsigned long long)n);
                            fn();
                            s_autoStartStage = 1;
                        }
                    } else if (std::strcmp(autoStart, "continue") == 0 || std::strncmp(autoStart, "load:", 5) == 0) {
                        const char* saveFile = nullptr;
                        char foundPath[1024] = {};
                        if (std::strncmp(autoStart, "load:", 5) == 0) {
                            saveFile = autoStart + 5;
                        } else if (const char* home = getenv("HOME")) {
                            char cmd[1024];
                            std::snprintf(cmd, sizeof(cmd),
                                "ls -t \"%s/.local/share/frictionalgames/Soma/Main/Default\"/*.sav 2>/dev/null | head -n 1",
                                home);
                            if (FILE* pf = popen(cmd, "r")) {
                                if (fgets(foundPath, sizeof(foundPath), pf)) {
                                    size_t l = std::strlen(foundPath);
                                    while (l > 0 && (foundPath[l-1] == '\n' || foundPath[l-1] == '\r')) foundPath[--l] = '\0';
                                    if (l > 0) {
                                        const char* slash = std::strrchr(foundPath, '/');
                                        saveFile = slash ? (slash + 1) : foundPath;
                                    }
                                }
                                pclose(pf);
                            }
                        }
                        if (saveFile && p_gpBase && *p_gpBase) {
                            void* sh = *(void**)((uint8_t*)(*p_gpBase) + 0x108);
                            using LoadFn = void (*)(void*, const void*, const void*, const void*, bool, bool);
                            auto lfn = (LoadFn)dlsym(RTLD_DEFAULT,
                                "_ZN15cLuxSaveHandler23DelayedLoadGameFromFileERKSbIwSt11char_traitsIwESaIwEERKSsS7_bb");
                            if (sh && lfn) {
                                CowStringBuf<wchar_t, 1024> wf(saveFile);
                                CowStringBuf<char, 8> empty("");
                                Log("Auto-start (continue): loading save '%s' at frame %llu",
                                    saveFile, (unsigned long long)n);
                                lfn(sh, wf.stdStrPtr(), empty.stdStrPtr(), empty.stdStrPtr(), false, false);
                                s_autoStartStage = 2;
                            }
                        } else {
                            Log("Auto-start (continue): no .sav found");
                            s_autoStartStage = 2;
                        }
                    }
                } else if (s_autoStartStage == 1 && std::strcmp(autoStart, "newgame_save") == 0 &&
                           g_gameplayMode.load() && g_stereoFrames.load() >= 60 && p_gpBase && *p_gpBase) {
                    void* sh = *(void**)((uint8_t*)(*p_gpBase) + 0x108);
                    using AutoSaveFn = void (*)(void*, bool, bool);
                    auto sfn = (AutoSaveFn)dlsym(RTLD_DEFAULT, "_ZN15cLuxSaveHandler8AutoSaveEbb");
                    if (sh && sfn) {
                        Log("Auto-start (newgame_save): calling cLuxSaveHandler::AutoSave(true, false)");
                        sfn(sh, true, false);
                    }
                    s_autoStartStage = 2;
                }
            }
        }
        UpdateControllerInput();

        bool begun = g_xrFrameBegun;
        g_xrFrameBegun = false;
        if (!begun) begun = g_xr.BeginFrame();
        if (begun) {
            if (!g_firstInfoLogged) {
                g_firstInfoLogged = true;
                const xrs::EyeView& l = g_xr.View(0);
                const xrs::EyeView& r = g_xr.View(1);
                Log("First XR frame: viewport=%dx%d refresh=%.1fHz",
                    g_fullW, g_fullH, g_xr.DisplayRefreshHz());
                Log("  L valid=%d pos=(%.3f,%.3f,%.3f) fov=(%.3f,%.3f,%.3f,%.3f)",
                    l.valid, l.pose.position.x, l.pose.position.y, l.pose.position.z,
                    l.fov.angleLeft, l.fov.angleRight, l.fov.angleUp, l.fov.angleDown);
                Log("  R valid=%d pos=(%.3f,%.3f,%.3f) fov=(%.3f,%.3f,%.3f,%.3f)",
                    r.valid, r.pose.position.x, r.pose.position.y, r.pose.position.z,
                    r.fov.angleLeft, r.fov.angleRight, r.fov.angleUp, r.fov.angleDown);
            }

            const bool useStereo = g_gameplayMode.load() && g_capturedMask == 3 && g_eyeFbo[0] && g_eyeFbo[1];
            if (useStereo) {
                g_xr.SubmitEye(0, g_eyeFbo[0], g_eyeW, g_eyeH);
                g_xr.SubmitEye(1, g_eyeFbo[1], g_eyeW, g_eyeH);
                if (g_cfg.desktopMirror) {
                    CompositeMirror();
                } else if (ResolveGlFns()) {
                    p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER_, 0);
                    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                    glClear(GL_COLOR_BUFFER_BIT);
                    p_glBindFramebuffer(GL_FRAMEBUFFER_, 0);
                }
            } else {
                // Head-tracked 16:9 floating quad for intro screens, main menu, pause menu.
                // Always read FBO 0 (the final composited swapbuffer) so 2D pause/main ImGui
                // drawn on top of the 3D background is always visible on the quad.
                if (!g_menuQuadAnchored) AnchorMenuQuadInFrontOfHead();
                const float aspect = (g_fullW > 0 && g_fullH > 0) ? (float)g_fullW / (float)g_fullH : (16.0f / 9.0f);
                const float quadW = 2.0f;
                const float quadH = quadW / aspect;
                if (g_fullW > 0 && g_fullH > 0) {
                    g_xr.SubmitQuad(0, g_fullW, g_fullH, g_menuQuadPose, quadW, quadH);
                } else if ((g_capturedMask & 1) && g_eyeFbo[0]) {
                    g_xr.SubmitQuad(g_eyeFbo[0], g_eyeW, g_eyeH, g_menuQuadPose, quadW, quadH);
                }
            }
        }
        g_xr.EndFrame();
    } else if (g_sbsFallback && g_capturedMask == 3) {
        CompositeSideBySide();
    }

    g_capturedMask = 0;
    g_rendered3DThisFrame = false;

    if ((n % 120) == 0) {
        Log("heartbeat frame=%llu mode=%s render=%llu stereo=%llu setProj=%llu xrReady=%d",
            (unsigned long long)n,
            g_gameplayMode.load() ? "GAMEPLAY" : "MENU_QUAD",
            (unsigned long long)g_renderCalls.load(),
            (unsigned long long)g_stereoFrames.load(),
            (unsigned long long)g_setProjCalls.load(),
            g_xr.Ready() ? 1 : 0);
    }

    if (real_swap) real_swap(window);
}

} // extern "C"
