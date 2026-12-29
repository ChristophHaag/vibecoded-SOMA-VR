#pragma once

#include <X11/Xlib.h>
#include <GL/gl.h>
#include <GL/glx.h>
#include <cstdint>
#include <cstdio>

#define XR_USE_PLATFORM_XLIB
#define XR_USE_GRAPHICS_API_OPENGL
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

namespace xrs {

struct EyeView {
    bool    valid = false;
    XrFovf  fov{};
    XrPosef pose{};
};

struct InputState {
    bool  active = false;
    float moveX = 0.0f, moveY = 0.0f;
    float turnX = 0.0f, turnY = 0.0f;
    float triggerL = 0.0f, triggerR = 0.0f;
    float gripL = 0.0f, gripR = 0.0f;
    bool  btnA = false, btnB = false, btnX = false, btnY = false;
    bool  menu = false, stickL = false, stickR = false;
    // Unified 14-button source array matching MenuHandler.hps VRBIND indices 0..13:
    // 0=RightA, 1=RightB, 2=LeftX/DpadLeft, 3=LeftY/DpadUp, 4=LeftStick, 5=RightStick,
    // 6=LeftShoulder, 7=RightShoulder, 8=DpadDown, 9=DpadRight, 10=RightX, 11=RightY, 12=View, 13=Menu
    bool    rawBtn[14] = {};
    bool    handValid[2] = {false, false};
    XrPosef handPose[2]{};
    bool    aimValid[2] = {false, false};
    XrPosef aimPose[2]{};
    bool    fingerValid[2] = {false, false};
    float   fingerCurl[2][5] = {};    // rest-adjusted 0..1 (thumb 0..0.55)
    float   rawFingerCurl[2][5] = {}; // unadjusted anatomical curl
    bool    eyeAvailable = false;
    bool    eyeValid = false;
    XrPosef eyePose{};
    XrPosef eyeHeadPose{};
    bool    waistValid = false;
    XrPosef waistPose{};
    int64_t displayTime = 0;
};

struct Swap {
    XrSwapchain handle = XR_NULL_HANDLE;
    int32_t     width = 0, height = 0;
    uint32_t    imageCount = 0;
    XrSwapchainImageOpenGLKHR* images = nullptr;
};

class Session {
public:
    typedef void (*LogFn)(const char*, ...);

    bool Init(LogFn log);
    void Shutdown();

    bool BeginFrame();
    const EyeView& View(int eye) const { return mViews[eye]; }

    void SyncInput();
    const InputState& Input() const { return mInput; }
    void PulseHaptic(int hand, float amplitude, float durationSec = 0.03f, float frequencyHz = 0.0f);

    // Query active controller profile index per hand (0=Touch, 1=Index, 2=Vive, 3=WMR, 4=Simple, 5=Frame, -1=unknown).
    void RefreshInteractionProfiles();
    int  ProfileIndex(int hand) const { return (hand >= 0 && hand < 2) ? mProfileIndex[hand] : -1; }

    // Explicit finger tracking rest-pose calibration (VRCOMFORT/FTRESET, matching source/finger_reset_ea.inc).
    bool BeginFingerReset();
    void CancelFingerReset();
    uint32_t FingerResetState() const { return mFtResetState; } // 0=idle, 1=wait, 2=sample, 3=done, 4=fail
    uint32_t FingerResetCountdown() const { return mFtResetCountdown; }

    void SubmitEye(int eye, GLuint srcFbo, int srcW, int srcH);
    void SubmitQuad(GLuint srcFbo, int srcW, int srcH,
                    const XrPosef& pose, float widthM, float heightM);
    void EndFrame();

    void  SetRenderSize(int w, int h)          { mRenderW = w; mRenderH = h; }
    void  SetRenderAspect(int eye, float a)    { if (eye >= 0 && eye < 2) mRenderAspect[eye] = a; }
    float RenderAspect(int eye) const          { return (eye >= 0 && eye < 2) ? mRenderAspect[eye] : 0.0f; }

    void SetRenderedPose(int eye, const XrPosef& p) {
        if (eye >= 0 && eye < 2) {
            mRenderedPose[eye] = p;
            mHaveRendered[eye] = true;
        }
    }

    float DisplayRefreshHz() const {
        int64_t p = mFrameState.predictedDisplayPeriod;
        return (p > 0) ? (float)(1.0e9 / (double)p) : 0.0f;
    }

    bool    Initialized() const { return mSession != XR_NULL_HANDLE; }
    bool    Ready()       const { return mSessionRunning; }
    int32_t Width(int eye)  const { return mSwap[eye].width; }
    int32_t Height(int eye) const { return mSwap[eye].height; }

    bool SwapchainSize(int* w, int* h) const {
        if (!mSessionRunning || mSwap[0].width <= 0 || mSwap[0].height <= 0) return false;
        *w = (int)mSwap[0].width;
        *h = (int)mSwap[0].height;
        return true;
    }

    XrSessionState State() const { return mState; }

private:
    bool LoadLoader();
    bool CreateInstanceAndSystem();
    bool LoadGL();
    bool CreateSession();
    bool CreateActions();
    bool CreateSwapchains();
    void PollEvents();

    LogFn mLog = nullptr;
    void* mLoaderSo = nullptr;

    XrInstance     mInstance = XR_NULL_HANDLE;
    XrSystemId     mSystem   = XR_NULL_SYSTEM_ID;
    XrSession      mSession  = XR_NULL_HANDLE;
    XrSpace        mSpace    = XR_NULL_HANDLE;
    XrSessionState mState    = XR_SESSION_STATE_UNKNOWN;
    bool           mSessionRunning = false;

    Swap    mSwap[2];
    EyeView mViews[2];
    InputState mInput{};
    XrFrameState mFrameState{};
    XrCompositionLayerProjectionView mProjViews[2]{};
    XrCompositionLayerQuad mQuadLayer{};
    bool   mFrameBegun = false;
    bool   mSubmitted[2] = {false, false};
    bool   mQuadSubmitted = false;
    bool   mRectLogged = false;
    GLuint mBlitFbo = 0;

    // Action handles for VR controllers
    XrActionSet mActionSet = XR_NULL_HANDLE;
    XrAction    mActMove = XR_NULL_HANDLE;
    XrAction    mActTurn = XR_NULL_HANDLE;
    XrAction    mActTriggerL = XR_NULL_HANDLE, mActTriggerR = XR_NULL_HANDLE;
    XrAction    mActGripL = XR_NULL_HANDLE, mActGripR = XR_NULL_HANDLE;
    XrAction    mActA = XR_NULL_HANDLE, mActB = XR_NULL_HANDLE;
    XrAction    mActX = XR_NULL_HANDLE, mActY = XR_NULL_HANDLE;
    XrAction    mActMenu = XR_NULL_HANDLE;
    XrAction    mActStickL = XR_NULL_HANDLE, mActStickR = XR_NULL_HANDLE;
    XrAction    mActHandPose[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    XrSpace     mHandSpace[2]   = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    XrAction    mActAimPose[2]  = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    XrSpace     mAimSpace[2]    = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    XrAction    mActHaptic[2]   = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    XrAction    mActExtra[8]    = {}; // Steam Frame extra buttons (indices 6..13)
    bool        mExtraBound     = false;
    XrAction    mActRestTouch[2][3] = {}; // Per-group capacitive touch: [hand][0=thumb,1=index,2=grip]
    uint32_t    mRestBindings   = 0;      // bit0=Steam Frame, bit1=Valve Index
    bool        mActionsAttached = false;

    // Optional extensions & trackers
    bool        mHandTrackingEnabled = false;
    bool        mMotionRangeEnabled  = false;
    bool        mFrameExtEnabled     = false;
    bool        mEyeExtEnabled       = false;
    bool        mWaistExtEnabled     = false;

    XrHandTrackerEXT           mHandTracker[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    PFN_xrCreateHandTrackerEXT pCreateHandTracker = nullptr;
    PFN_xrDestroyHandTrackerEXT pDestroyHandTracker = nullptr;
    PFN_xrLocateHandJointsEXT  pLocateHandJoints = nullptr;

    XrAction mActEyeGaze   = XR_NULL_HANDLE;
    XrSpace  mEyeSpace     = XR_NULL_HANDLE;
    XrSpace  mViewSpace    = XR_NULL_HANDLE;
    XrAction mActWaistPose = XR_NULL_HANDLE;
    XrSpace  mWaistSpace   = XR_NULL_HANDLE;

    XrPath mProfilePath[6] = {};
    XrPath mHandSubPath[2] = {};
    int    mProfileIndex[2] = {0, 0};

    // Finger rest calibration: manual FTRESET (source/finger_reset_ea.inc) +
    // automatic per-group capacitive rest learning (source/frame_rest_dl.inc + frame_rest_dz.inc).
    uint32_t mFtResetState = 0;
    uint32_t mFtResetCountdown = 5;
    int64_t  mFtResetStart = 0, mFtStableStart = 0, mFtResetLast = 0;
    float    mFtRestMin[2][5] = {}, mFtRestMax[2][5] = {}, mFtRestSum[2][5] = {};
    uint32_t mFtRestCount = 0;
    bool     mFtRestLearned[2][5] = {};
    bool     mFtRestManual[2][5]  = {};
    float    mFtRestRef[2][5] = {};
    float    mFtAutoCand[2][5] = {};
    int64_t  mFtAutoSince[2][5] = {};
    int64_t  mFtAutoLast[2][5]  = {};

    PFN_xrGetInstanceProcAddr             xrGetInstanceProcAddr_ = nullptr;
    PFN_xrEnumerateInstanceExtensionProperties pEnumInstanceExts = nullptr;
    PFN_xrCreateInstance                  pCreateInstance = nullptr;
    PFN_xrDestroyInstance                 pDestroyInstance = nullptr;
    PFN_xrGetSystem                       pGetSystem = nullptr;
    PFN_xrCreateSession                   pCreateSession = nullptr;
    PFN_xrDestroySession                  pDestroySession = nullptr;
    PFN_xrCreateReferenceSpace            pCreateReferenceSpace = nullptr;
    PFN_xrDestroySpace                    pDestroySpace = nullptr;
    PFN_xrEnumerateViewConfigurationViews pEnumViewConfigViews = nullptr;
    PFN_xrEnumerateSwapchainFormats       pEnumSwapchainFormats = nullptr;
    PFN_xrCreateSwapchain                 pCreateSwapchain = nullptr;
    PFN_xrDestroySwapchain                pDestroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages        pEnumSwapchainImages = nullptr;
    PFN_xrAcquireSwapchainImage           pAcquireSwapchainImage = nullptr;
    PFN_xrWaitSwapchainImage              pWaitSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage           pReleaseSwapchainImage = nullptr;
    PFN_xrBeginSession                    pBeginSession = nullptr;
    PFN_xrEndSession                      pEndSession = nullptr;
    PFN_xrWaitFrame                       pWaitFrame = nullptr;
    PFN_xrBeginFrame                      pBeginFrame = nullptr;
    PFN_xrEndFrame                        pEndFrame = nullptr;
    PFN_xrLocateViews                     pLocateViews = nullptr;
    PFN_xrPollEvent                       pPollEvent = nullptr;
    PFN_xrResultToString                  pResultToString = nullptr;
    PFN_xrStringToPath                    pStringToPath = nullptr;
    PFN_xrCreateActionSet                 pCreateActionSet = nullptr;
    PFN_xrDestroyActionSet                pDestroyActionSet = nullptr;
    PFN_xrCreateAction                    pCreateAction = nullptr;
    PFN_xrDestroyAction                   pDestroyAction = nullptr;
    PFN_xrSuggestInteractionProfileBindings pSuggestBindings = nullptr;
    PFN_xrAttachSessionActionSets         pAttachActionSets = nullptr;
    PFN_xrSyncActions                     pSyncActions = nullptr;
    PFN_xrGetActionStateBoolean           pGetActionStateBoolean = nullptr;
    PFN_xrGetActionStateFloat             pGetActionStateFloat = nullptr;
    PFN_xrGetActionStateVector2f          pGetActionStateVector2f = nullptr;
    PFN_xrGetActionStatePose              pGetActionStatePose = nullptr;
    PFN_xrGetCurrentInteractionProfile    pGetCurrentProfile = nullptr;
    PFN_xrCreateActionSpace               pCreateActionSpace = nullptr;
    PFN_xrLocateSpace                     pLocateSpace = nullptr;
    PFN_xrApplyHapticFeedback             pApplyHapticFeedback = nullptr;

    typedef void (*PFN_GenFramebuffers)(GLsizei, GLuint*);
    typedef void (*PFN_BindFramebuffer)(GLenum, GLuint);
    typedef void (*PFN_FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
    typedef void (*PFN_BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
    PFN_GenFramebuffers      glGenFramebuffers_ = nullptr;
    PFN_BindFramebuffer      glBindFramebuffer_ = nullptr;
    PFN_FramebufferTexture2D glFramebufferTexture2D_ = nullptr;
    PFN_BlitFramebuffer      glBlitFramebuffer_ = nullptr;

    void Say(const char* fmt, ...);
    bool Check(XrResult r, const char* what);

    float   mRenderAspect[2] = {0.0f, 0.0f};
    int     mRenderW = 0, mRenderH = 0;
    XrPosef mRenderedPose[2]{};
    bool    mHaveRendered[2] = {false, false};
};

} // namespace xrs
