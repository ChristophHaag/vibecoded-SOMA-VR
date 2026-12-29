#include "xr_session.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstring>
#include <dlfcn.h>

#define GL_FRAMEBUFFER_             0x8D40
#define GL_READ_FRAMEBUFFER_        0x8CA8
#define GL_DRAW_FRAMEBUFFER_        0x8CA9
#define GL_READ_FRAMEBUFFER_BINDING_ 0x8CAA
#define GL_DRAW_FRAMEBUFFER_BINDING_ 0x8CA6
#define GL_COLOR_ATTACHMENT0_       0x8CE0
#define GL_SRGB8_ALPHA8_            0x8C43
#define GL_RGBA8_                   0x8058

namespace xrs {

void Session::Say(const char* fmt, ...) {
    if (!mLog) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    mLog("%s", buf);
}

bool Session::Check(XrResult r, const char* what) {
    if (XR_SUCCEEDED(r)) return true;
    char name[XR_MAX_RESULT_STRING_SIZE] = {0};
    if (pResultToString && mInstance) pResultToString(mInstance, r, name);
    Say("  XR FAILED: %s -> %s (%d)", what, name[0] ? name : "?", (int)r);
    return false;
}

bool Session::LoadLoader() {
    const char* candidates[] = {
        "libopenxr_loader.so.1",
        "libopenxr_loader.so",
        "/usr/lib64/libopenxr_loader.so.1",
        "/usr/lib/libopenxr_loader.so.1",
    };
    for (const char* path : candidates) {
        mLoaderSo = dlopen(path, RTLD_LAZY | RTLD_LOCAL);
        if (mLoaderSo) {
            Say("  loaded OpenXR loader: %s", path);
            break;
        }
    }
    if (!mLoaderSo) {
        Say("  libopenxr_loader.so not found: %s", dlerror());
        return false;
    }
    xrGetInstanceProcAddr_ =
        (PFN_xrGetInstanceProcAddr)dlsym(mLoaderSo, "xrGetInstanceProcAddr");
    if (!xrGetInstanceProcAddr_) {
        Say("  loader has no xrGetInstanceProcAddr");
        return false;
    }
    xrGetInstanceProcAddr_(XR_NULL_HANDLE, "xrCreateInstance",
                           (PFN_xrVoidFunction*)&pCreateInstance);
    xrGetInstanceProcAddr_(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties",
                           (PFN_xrVoidFunction*)&pEnumInstanceExts);
    return pCreateInstance != nullptr;
}

bool Session::CreateInstanceAndSystem() {
    const char* exts[8] = { XR_KHR_OPENGL_ENABLE_EXTENSION_NAME };
    uint32_t extCount = 1;

    // Enable optional extensions advertised by the runtime (matching source/tracking_q.inc):
    // hand tracking, unobstructed finger motion range, Steam Frame controller, eye gaze, waist tracker.
    static const char* kOptExts[5] = {
        XR_EXT_HAND_TRACKING_EXTENSION_NAME,
        "XR_EXT_hand_joints_motion_range",
        "XR_VALVE_frame_controller_interaction",
        "XR_EXT_eye_gaze_interaction",
        "XR_HTCX_vive_tracker_interaction",
    };
    bool availOpt[5] = {};
    if (pEnumInstanceExts) {
        uint32_t avail = 0;
        if (XR_SUCCEEDED(pEnumInstanceExts(nullptr, 0, &avail, nullptr)) && avail > 0 && avail < 512) {
            XrExtensionProperties props[512]{};
            for (uint32_t i = 0; i < avail; ++i) props[i].type = XR_TYPE_EXTENSION_PROPERTIES;
            if (XR_SUCCEEDED(pEnumInstanceExts(nullptr, avail, &avail, props))) {
                for (uint32_t i = 0; i < avail; ++i) {
                    for (int j = 0; j < 5; ++j) {
                        if (std::strcmp(props[i].extensionName, kOptExts[j]) == 0) availOpt[j] = true;
                    }
                }
            }
        }
    }
    if (!availOpt[0]) availOpt[1] = false; // motion_range requires hand_tracking
    for (int j = 0; j < 5; ++j) {
        if (availOpt[j]) exts[extCount++] = kOptExts[j];
    }

    XrInstanceCreateInfo ici{};
    ici.type = XR_TYPE_INSTANCE_CREATE_INFO;
    ici.enabledExtensionCount = extCount;
    ici.enabledExtensionNames = exts;
    std::strcpy(ici.applicationInfo.applicationName, "hpl3vr");
    std::strcpy(ici.applicationInfo.engineName, "HPL3");
    ici.applicationInfo.applicationVersion = 1;
    ici.applicationInfo.engineVersion = 3;
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);

    XrResult cr = pCreateInstance(&ici, &mInstance);
    if (XR_FAILED(cr) && extCount > 1) {
        Say("  optional OpenXR extensions rejected (%d); retrying base GL extension only", (int)cr);
        for (int j = 0; j < 5; ++j) availOpt[j] = false;
        ici.enabledExtensionCount = 1;
        cr = pCreateInstance(&ici, &mInstance);
    }
    if (!Check(cr, "xrCreateInstance")) return false;
    mHandTrackingEnabled = availOpt[0];
    mMotionRangeEnabled  = availOpt[1];
    mFrameExtEnabled     = availOpt[2];
    mEyeExtEnabled       = availOpt[3];
    mWaistExtEnabled     = availOpt[4];
    Say("  OpenXR optional extensions: hands=%d motionRange=%d steamFrame=%d eyeGaze=%d waist=%d",
        mHandTrackingEnabled ? 1 : 0, mMotionRangeEnabled ? 1 : 0,
        mFrameExtEnabled ? 1 : 0, mEyeExtEnabled ? 1 : 0, mWaistExtEnabled ? 1 : 0);

    auto R = [&](const char* n, void** out) {
        xrGetInstanceProcAddr_(mInstance, n, (PFN_xrVoidFunction*)out);
    };
    R("xrResultToString",                    (void**)&pResultToString);
    R("xrDestroyInstance",                   (void**)&pDestroyInstance);
    R("xrGetSystem",                         (void**)&pGetSystem);
    R("xrCreateSession",                     (void**)&pCreateSession);
    R("xrDestroySession",                    (void**)&pDestroySession);
    R("xrCreateReferenceSpace",              (void**)&pCreateReferenceSpace);
    R("xrDestroySpace",                      (void**)&pDestroySpace);
    R("xrEnumerateViewConfigurationViews",   (void**)&pEnumViewConfigViews);
    R("xrEnumerateSwapchainFormats",         (void**)&pEnumSwapchainFormats);
    R("xrCreateSwapchain",                   (void**)&pCreateSwapchain);
    R("xrDestroySwapchain",                  (void**)&pDestroySwapchain);
    R("xrEnumerateSwapchainImages",          (void**)&pEnumSwapchainImages);
    R("xrAcquireSwapchainImage",             (void**)&pAcquireSwapchainImage);
    R("xrWaitSwapchainImage",                (void**)&pWaitSwapchainImage);
    R("xrReleaseSwapchainImage",             (void**)&pReleaseSwapchainImage);
    R("xrBeginSession",                      (void**)&pBeginSession);
    R("xrEndSession",                        (void**)&pEndSession);
    R("xrWaitFrame",                         (void**)&pWaitFrame);
    R("xrBeginFrame",                        (void**)&pBeginFrame);
    R("xrEndFrame",                          (void**)&pEndFrame);
    R("xrLocateViews",                       (void**)&pLocateViews);
    R("xrPollEvent",                         (void**)&pPollEvent);
    R("xrStringToPath",                      (void**)&pStringToPath);
    R("xrCreateActionSet",                   (void**)&pCreateActionSet);
    R("xrDestroyActionSet",                  (void**)&pDestroyActionSet);
    R("xrCreateAction",                      (void**)&pCreateAction);
    R("xrDestroyAction",                     (void**)&pDestroyAction);
    R("xrSuggestInteractionProfileBindings", (void**)&pSuggestBindings);
    R("xrAttachSessionActionSets",           (void**)&pAttachActionSets);
    R("xrSyncActions",                       (void**)&pSyncActions);
    R("xrGetActionStateBoolean",             (void**)&pGetActionStateBoolean);
    R("xrGetActionStateFloat",               (void**)&pGetActionStateFloat);
    R("xrGetActionStateVector2f",            (void**)&pGetActionStateVector2f);
    R("xrGetActionStatePose",                (void**)&pGetActionStatePose);
    R("xrGetCurrentInteractionProfile",      (void**)&pGetCurrentProfile);
    R("xrCreateActionSpace",                 (void**)&pCreateActionSpace);
    R("xrLocateSpace",                       (void**)&pLocateSpace);
    R("xrApplyHapticFeedback",               (void**)&pApplyHapticFeedback);
    if (mHandTrackingEnabled) {
        R("xrCreateHandTrackerEXT",          (void**)&pCreateHandTracker);
        R("xrDestroyHandTrackerEXT",         (void**)&pDestroyHandTracker);
        R("xrLocateHandJointsEXT",           (void**)&pLocateHandJoints);
        if (!pCreateHandTracker || !pDestroyHandTracker || !pLocateHandJoints) {
            mHandTrackingEnabled = false;
        }
    }

    XrSystemGetInfo sgi{};
    sgi.type = XR_TYPE_SYSTEM_GET_INFO;
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!Check(pGetSystem(mInstance, &sgi, &mSystem), "xrGetSystem")) {
        return false;
    }
    Say("  system acquired (id=%llu)", (unsigned long long)mSystem);
    return true;
}

bool Session::LoadGL() {
    auto gpa = [](const char* name) -> void* {
        return (void*)glXGetProcAddressARB((const GLubyte*)name);
    };
    glGenFramebuffers_      = (PFN_GenFramebuffers)gpa("glGenFramebuffers");
    glBindFramebuffer_      = (PFN_BindFramebuffer)gpa("glBindFramebuffer");
    glFramebufferTexture2D_ = (PFN_FramebufferTexture2D)gpa("glFramebufferTexture2D");
    glBlitFramebuffer_      = (PFN_BlitFramebuffer)gpa("glBlitFramebuffer");
    return glGenFramebuffers_ && glBindFramebuffer_ &&
           glFramebufferTexture2D_ && glBlitFramebuffer_;
}

bool Session::CreateSession() {
    Display*    dpy      = glXGetCurrentDisplay();
    GLXDrawable drawable = glXGetCurrentDrawable();
    GLXContext  ctx      = glXGetCurrentContext();
    if (!dpy || !drawable || !ctx) {
        Say("  no current GLX context on this thread (dpy=%p drawable=0x%lx ctx=%p)",
            (void*)dpy, (unsigned long)drawable, (void*)ctx);
        return false;
    }

    // Mandatory before xrCreateSession.
    {
        PFN_xrVoidFunction fn = nullptr;
        XrResult gr = xrGetInstanceProcAddr_(
            mInstance, "xrGetOpenGLGraphicsRequirementsKHR", &fn);
        if (XR_FAILED(gr) || !fn) {
            Say("  could not resolve xrGetOpenGLGraphicsRequirementsKHR");
            return false;
        }
        typedef XrResult (*PFN_GetGLReq)(XrInstance, XrSystemId,
                                         XrGraphicsRequirementsOpenGLKHR*);
        XrGraphicsRequirementsOpenGLKHR req{};
        req.type = XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_KHR;
        gr = ((PFN_GetGLReq)fn)(mInstance, mSystem, &req);
        if (!Check(gr, "xrGetOpenGLGraphicsRequirementsKHR")) return false;
        Say("  runtime wants OpenGL %u.%u - %u.%u",
            (unsigned)XR_VERSION_MAJOR(req.minApiVersionSupported),
            (unsigned)XR_VERSION_MINOR(req.minApiVersionSupported),
            (unsigned)XR_VERSION_MAJOR(req.maxApiVersionSupported),
            (unsigned)XR_VERSION_MINOR(req.maxApiVersionSupported));
    }

    int screen = DefaultScreen(dpy);
    int fbconfigId = 0;
    glXQueryContext(dpy, ctx, GLX_SCREEN, &screen);
    glXQueryContext(dpy, ctx, GLX_FBCONFIG_ID, &fbconfigId);

    GLXFBConfig fbconfig = nullptr;
    uint32_t visualId = 0;
    if (fbconfigId != 0) {
        int attribs[] = { GLX_FBCONFIG_ID, fbconfigId, None };
        int n = 0;
        GLXFBConfig* cfgs = glXChooseFBConfig(dpy, screen, attribs, &n);
        if (cfgs && n > 0) {
            fbconfig = cfgs[0];
            int vid = 0;
            if (glXGetFBConfigAttrib(dpy, fbconfig, GLX_VISUAL_ID, &vid) == Success) {
                visualId = (uint32_t)vid;
            }
            XFree(cfgs);
        }
    }
    if (visualId == 0) {
        XWindowAttributes wattr{};
        if (XGetWindowAttributes(dpy, (Window)drawable, &wattr) && wattr.visual) {
            visualId = (uint32_t)XVisualIDFromVisual(wattr.visual);
        }
    }

    Say("  GLX binding: dpy=%p screen=%d drawable=0x%lx ctx=%p fbconfigId=0x%x fbconfig=%p visualId=0x%x",
        (void*)dpy, screen, (unsigned long)drawable, (void*)ctx,
        fbconfigId, (void*)fbconfig, visualId);

    XrGraphicsBindingOpenGLXlibKHR gb{};
    gb.type        = XR_TYPE_GRAPHICS_BINDING_OPENGL_XLIB_KHR;
    gb.xDisplay    = dpy;
    gb.visualid    = visualId;
    gb.glxFBConfig = fbconfig;
    gb.glxDrawable = drawable;
    gb.glxContext  = ctx;

    XrSessionCreateInfo sci{};
    sci.type     = XR_TYPE_SESSION_CREATE_INFO;
    sci.next     = &gb;
    sci.systemId = mSystem;
    if (!Check(pCreateSession(mInstance, &sci, &mSession), "xrCreateSession"))
        return false;

    XrReferenceSpaceCreateInfo rs{};
    rs.type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO;
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1.0f;
    if (!Check(pCreateReferenceSpace(mSession, &rs, &mSpace), "xrCreateReferenceSpace"))
        return false;

    Say("  session + LOCAL reference space created");
    return true;
}

bool Session::CreateSwapchains() {
    uint32_t count = 0;
    pEnumViewConfigViews(mInstance, mSystem,
                         XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &count, nullptr);
    if (count < 2) {
        Say("  runtime reported %u views, expected 2", count);
        return false;
    }

    XrViewConfigurationView views[2];
    for (int i = 0; i < 2; ++i) {
        views[i] = {};
        views[i].type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
    }
    pEnumViewConfigViews(mInstance, mSystem,
                         XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &count, views);

    uint32_t nfmt = 0;
    pEnumSwapchainFormats(mSession, 0, &nfmt, nullptr);
    int64_t fmts[64];
    if (nfmt > 64) nfmt = 64;
    pEnumSwapchainFormats(mSession, nfmt, &nfmt, fmts);
    int64_t chosen = (nfmt > 0) ? fmts[0] : GL_RGBA8_;
    for (uint32_t i = 0; i < nfmt; ++i) {
        if (fmts[i] == GL_SRGB8_ALPHA8_) { chosen = fmts[i]; break; }
    }
    Say("  swapchain format chosen: 0x%llx (from %u formats)",
        (unsigned long long)chosen, nfmt);

    for (int eye = 0; eye < 2; ++eye) {
        XrSwapchainCreateInfo sc{};
        sc.type        = XR_TYPE_SWAPCHAIN_CREATE_INFO;
        sc.usageFlags  = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                         XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        sc.format      = chosen;
        sc.sampleCount = 1;
        uint32_t rw = views[eye].recommendedImageRectWidth;
        uint32_t rh = views[eye].recommendedImageRectHeight;
        if (mRenderW > 0 && mRenderH > 0) {
            rw = (uint32_t)mRenderW;
            rh = (uint32_t)mRenderH;
        }
        sc.width     = rw;
        sc.height    = rh;
        sc.faceCount = 1;
        sc.arraySize = 1;
        sc.mipCount  = 1;
        if (!Check(pCreateSwapchain(mSession, &sc, &mSwap[eye].handle), "xrCreateSwapchain"))
            return false;
        mSwap[eye].width  = (int32_t)sc.width;
        mSwap[eye].height = (int32_t)sc.height;

        uint32_t n = 0;
        pEnumSwapchainImages(mSwap[eye].handle, 0, &n, nullptr);
        mSwap[eye].images = new XrSwapchainImageOpenGLKHR[n];
        for (uint32_t i = 0; i < n; ++i) {
            mSwap[eye].images[i] = {};
            mSwap[eye].images[i].type = XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR;
        }
        pEnumSwapchainImages(mSwap[eye].handle, n, &n,
                             (XrSwapchainImageBaseHeader*)mSwap[eye].images);
        mSwap[eye].imageCount = n;

        Say("  eye %d swapchain %dx%d (recommended %ux%u), %u images",
            eye, mSwap[eye].width, mSwap[eye].height,
            views[eye].recommendedImageRectWidth,
            views[eye].recommendedImageRectHeight, n);
    }
    return true;
}

bool Session::CreateActions() {
    if (!pStringToPath || !pCreateActionSet || !pCreateAction ||
        !pSuggestBindings || !pAttachActionSets || !pSyncActions) {
        Say("  OpenXR action functions missing; controller input disabled");
        return false;
    }

    XrActionSetCreateInfo asci{};
    asci.type = XR_TYPE_ACTION_SET_CREATE_INFO;
    std::strcpy(asci.actionSetName, "soma_vr");
    std::strcpy(asci.localizedActionSetName, "SOMA VR");
    asci.priority = 0;
    if (!Check(pCreateActionSet(mInstance, &asci, &mActionSet), "xrCreateActionSet"))
        return false;

    auto mkAct = [&](const char* name, const char* loc, XrActionType type, XrAction* out) -> bool {
        XrActionCreateInfo aci{};
        aci.type = XR_TYPE_ACTION_CREATE_INFO;
        std::strcpy(aci.actionName, name);
        std::strcpy(aci.localizedActionName, loc);
        aci.actionType = type;
        return Check(pCreateAction(mActionSet, &aci, out), name);
    };

    if (!mkAct("move",      "Move",          XR_ACTION_TYPE_VECTOR2F_INPUT, &mActMove)) return false;
    if (!mkAct("turn",      "Turn",          XR_ACTION_TYPE_VECTOR2F_INPUT, &mActTurn)) return false;
    if (!mkAct("trigger_l", "Left Trigger",  XR_ACTION_TYPE_FLOAT_INPUT,    &mActTriggerL)) return false;
    if (!mkAct("trigger_r", "Right Trigger", XR_ACTION_TYPE_FLOAT_INPUT,    &mActTriggerR)) return false;
    if (!mkAct("grip_l",    "Left Grip",     XR_ACTION_TYPE_FLOAT_INPUT,    &mActGripL)) return false;
    if (!mkAct("grip_r",    "Right Grip",    XR_ACTION_TYPE_FLOAT_INPUT,    &mActGripR)) return false;
    if (!mkAct("btn_a",     "Button A",      XR_ACTION_TYPE_BOOLEAN_INPUT,  &mActA)) return false;
    if (!mkAct("btn_b",     "Button B",      XR_ACTION_TYPE_BOOLEAN_INPUT,  &mActB)) return false;
    if (!mkAct("btn_x",     "Button X",      XR_ACTION_TYPE_BOOLEAN_INPUT,  &mActX)) return false;
    if (!mkAct("btn_y",     "Button Y",      XR_ACTION_TYPE_BOOLEAN_INPUT,  &mActY)) return false;
    if (!mkAct("menu",      "Menu",          XR_ACTION_TYPE_BOOLEAN_INPUT,  &mActMenu)) return false;
    if (!mkAct("stick_l",   "Left Stick",    XR_ACTION_TYPE_BOOLEAN_INPUT,  &mActStickL)) return false;
    if (!mkAct("stick_r",   "Right Stick",   XR_ACTION_TYPE_BOOLEAN_INPUT,  &mActStickR)) return false;
    if (!mkAct("hand_l",    "Left Hand",     XR_ACTION_TYPE_POSE_INPUT,     &mActHandPose[0])) return false;
    if (!mkAct("hand_r",    "Right Hand",    XR_ACTION_TYPE_POSE_INPUT,     &mActHandPose[1])) return false;
    if (!mkAct("aim_l",     "Left Aim",      XR_ACTION_TYPE_POSE_INPUT,     &mActAimPose[0]))  return false;
    if (!mkAct("aim_r",     "Right Aim",     XR_ACTION_TYPE_POSE_INPUT,     &mActAimPose[1]))  return false;
    if (!mkAct("haptic_l",  "Left Haptic",   XR_ACTION_TYPE_VIBRATION_OUTPUT, &mActHaptic[0])) return false;
    if (!mkAct("haptic_r",  "Right Haptic",  XR_ACTION_TYPE_VIBRATION_OUTPUT, &mActHaptic[1])) return false;

    auto pathOf = [&](const char* s) -> XrPath {
        XrPath p = XR_NULL_PATH;
        pStringToPath(mInstance, s, &p);
        return p;
    };

    auto suggest = [&](const char* profile, const XrActionSuggestedBinding* binds, uint32_t count) {
        XrInteractionProfileSuggestedBinding sb{};
        sb.type = XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING;
        sb.interactionProfile = pathOf(profile);
        sb.suggestedBindings = binds;
        sb.countSuggestedBindings = count;
        XrResult r = pSuggestBindings(mInstance, &sb);
        Say("  suggest bindings %-46s -> %s (%d)",
            profile, XR_SUCCEEDED(r) ? "OK" : "skipped", (int)r);
    };

    // Oculus Touch layout — maps 1:1 to Valve Steam Frame, Quest, Pico, and most modern controllers.
    {
        const XrActionSuggestedBinding binds[] = {
            { mActMove,        pathOf("/user/hand/left/input/thumbstick") },
            { mActTurn,        pathOf("/user/hand/right/input/thumbstick") },
            { mActTriggerL,    pathOf("/user/hand/left/input/trigger/value") },
            { mActTriggerR,    pathOf("/user/hand/right/input/trigger/value") },
            { mActGripL,       pathOf("/user/hand/left/input/squeeze/value") },
            { mActGripR,       pathOf("/user/hand/right/input/squeeze/value") },
            { mActA,           pathOf("/user/hand/right/input/a/click") },
            { mActB,           pathOf("/user/hand/right/input/b/click") },
            { mActX,           pathOf("/user/hand/left/input/x/click") },
            { mActY,           pathOf("/user/hand/left/input/y/click") },
            { mActMenu,        pathOf("/user/hand/left/input/menu/click") },
            { mActStickL,      pathOf("/user/hand/left/input/thumbstick/click") },
            { mActStickR,      pathOf("/user/hand/right/input/thumbstick/click") },
            { mActHandPose[0], pathOf("/user/hand/left/input/grip/pose") },
            { mActHandPose[1], pathOf("/user/hand/right/input/grip/pose") },
            { mActAimPose[0],  pathOf("/user/hand/left/input/aim/pose") },
            { mActAimPose[1],  pathOf("/user/hand/right/input/aim/pose") },
            { mActHaptic[0],   pathOf("/user/hand/left/output/haptic") },
            { mActHaptic[1],   pathOf("/user/hand/right/output/haptic") },
        };
        suggest("/interaction_profiles/oculus/touch_controller",
                binds, (uint32_t)(sizeof(binds) / sizeof(binds[0])));
    }

    // Per-group capacitive rest-touch actions (matching source/frame_dg.inc + controller_rest_ee.inc)
    bool restActionsOk = true;
    {
        static const char* kRestNames[2][3] = {
            {"left_frame_thumb_touch",  "left_frame_index_touch",  "left_frame_grip_touch"},
            {"right_frame_thumb_touch", "right_frame_index_touch", "right_frame_grip_touch"}
        };
        for (int h = 0; h < 2 && restActionsOk; ++h) {
            for (int g = 0; g < 3 && restActionsOk; ++g) {
                if (!mkAct(kRestNames[h][g], kRestNames[h][g], XR_ACTION_TYPE_BOOLEAN_INPUT, &mActRestTouch[h][g])) {
                    restActionsOk = false;
                }
            }
        }
    }

    // Valve Index controllers (with optional S26EE capacitive rest contact bindings)
    {
        XrActionSuggestedBinding binds[28];
        uint32_t nb = 0;
        binds[nb++] = { mActMove,        pathOf("/user/hand/left/input/thumbstick") };
        binds[nb++] = { mActTurn,        pathOf("/user/hand/right/input/thumbstick") };
        binds[nb++] = { mActTriggerL,    pathOf("/user/hand/left/input/trigger/value") };
        binds[nb++] = { mActTriggerR,    pathOf("/user/hand/right/input/trigger/value") };
        binds[nb++] = { mActGripL,       pathOf("/user/hand/left/input/squeeze/value") };
        binds[nb++] = { mActGripR,       pathOf("/user/hand/right/input/squeeze/value") };
        binds[nb++] = { mActA,           pathOf("/user/hand/right/input/a/click") };
        binds[nb++] = { mActB,           pathOf("/user/hand/right/input/b/click") };
        binds[nb++] = { mActX,           pathOf("/user/hand/left/input/a/click") };
        binds[nb++] = { mActY,           pathOf("/user/hand/left/input/b/click") };
        binds[nb++] = { mActStickL,      pathOf("/user/hand/left/input/thumbstick/click") };
        binds[nb++] = { mActStickR,      pathOf("/user/hand/right/input/thumbstick/click") };
        binds[nb++] = { mActHandPose[0], pathOf("/user/hand/left/input/grip/pose") };
        binds[nb++] = { mActHandPose[1], pathOf("/user/hand/right/input/grip/pose") };
        binds[nb++] = { mActAimPose[0],  pathOf("/user/hand/left/input/aim/pose") };
        binds[nb++] = { mActAimPose[1],  pathOf("/user/hand/right/input/aim/pose") };
        binds[nb++] = { mActHaptic[0],   pathOf("/user/hand/left/output/haptic") };
        binds[nb++] = { mActHaptic[1],   pathOf("/user/hand/right/output/haptic") };
        const uint32_t baseCount = nb;
        bool indexRestAdded = false;
        if (restActionsOk) {
            static const char* kIdxTouch[2][5] = {
                {"/user/hand/left/input/thumbstick/touch", "/user/hand/left/input/trackpad/touch",
                 "/user/hand/left/input/a/touch", "/user/hand/left/input/b/touch", "/user/hand/left/input/trigger/touch"},
                {"/user/hand/right/input/thumbstick/touch", "/user/hand/right/input/trackpad/touch",
                 "/user/hand/right/input/a/touch", "/user/hand/right/input/b/touch", "/user/hand/right/input/trigger/touch"}
            };
            indexRestAdded = true;
            for (int h = 0; h < 2 && indexRestAdded; ++h) {
                for (int k = 0; k < 5; ++k) {
                    XrPath pt = pathOf(kIdxTouch[h][k]);
                    if (!pt) { indexRestAdded = false; nb = baseCount; break; }
                    binds[nb++] = { mActRestTouch[h][k == 4 ? 1 : 0], pt };
                }
            }
        }
        XrInteractionProfileSuggestedBinding sb{};
        sb.type = XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING;
        sb.interactionProfile = pathOf("/interaction_profiles/valve/index_controller");
        sb.suggestedBindings = binds;
        sb.countSuggestedBindings = nb;
        XrResult ir = pSuggestBindings(mInstance, &sb);
        if (XR_SUCCEEDED(ir) && indexRestAdded) {
            mRestBindings |= 2u;
        } else if (XR_FAILED(ir) && indexRestAdded) {
            sb.countSuggestedBindings = baseCount;
            ir = pSuggestBindings(mInstance, &sb);
        }
        Say("  suggest bindings %-46s -> %s (%d, restTouch=%d)",
            "/interaction_profiles/valve/index_controller",
            XR_SUCCEEDED(ir) ? "OK" : "skipped", (int)ir, (mRestBindings & 2u) ? 1 : 0);
    }

    // Fallback KHR simple controller
    {
        const XrActionSuggestedBinding binds[] = {
            { mActA,           pathOf("/user/hand/right/input/select/click") },
            { mActMenu,        pathOf("/user/hand/left/input/menu/click") },
            { mActHandPose[0], pathOf("/user/hand/left/input/grip/pose") },
            { mActHandPose[1], pathOf("/user/hand/right/input/grip/pose") },
            { mActAimPose[0],  pathOf("/user/hand/left/input/aim/pose") },
            { mActAimPose[1],  pathOf("/user/hand/right/input/aim/pose") },
            { mActHaptic[0],   pathOf("/user/hand/left/output/haptic") },
            { mActHaptic[1],   pathOf("/user/hand/right/output/haptic") },
        };
        suggest("/interaction_profiles/khr/simple_controller",
                binds, (uint32_t)(sizeof(binds) / sizeof(binds[0])));
    }

    // Explicit Valve Steam Frame controller profile (matching source/frame_dg.inc)
    if (mFrameExtEnabled) {
        static const char* kExtraNames[8] = {
            "left_shoulder", "right_shoulder", "dpad_down", "dpad_right",
            "right_x", "right_y", "view_button", "menu_button"
        };
        static const char* kExtraPaths[8] = {
            "/user/hand/left/input/bumper/click",  "/user/hand/right/input/bumper/click",
            "/user/hand/left/input/dpad_down/click", "/user/hand/left/input/dpad_right/click",
            "/user/hand/right/input/x/click",      "/user/hand/right/input/y/click",
            "/user/hand/left/input/view/click",    "/user/hand/right/input/menu/click"
        };
        bool okExtra = true;
        for (int k = 0; k < 8; ++k) {
            if (!mkAct(kExtraNames[k], kExtraNames[k], XR_ACTION_TYPE_BOOLEAN_INPUT, &mActExtra[k])) {
                okExtra = false;
                break;
            }
        }
        XrActionSuggestedBinding binds[48];
        uint32_t nb = 0;
        binds[nb++] = { mActMove,        pathOf("/user/hand/left/input/thumbstick") };
        binds[nb++] = { mActTurn,        pathOf("/user/hand/right/input/thumbstick") };
        binds[nb++] = { mActTriggerL,    pathOf("/user/hand/left/input/trigger/value") };
        binds[nb++] = { mActTriggerR,    pathOf("/user/hand/right/input/trigger/value") };
        binds[nb++] = { mActGripL,       pathOf("/user/hand/left/input/squeeze/value") };
        binds[nb++] = { mActGripR,       pathOf("/user/hand/right/input/squeeze/value") };
        binds[nb++] = { mActA,           pathOf("/user/hand/right/input/a/click") };
        binds[nb++] = { mActB,           pathOf("/user/hand/right/input/b/click") };
        binds[nb++] = { mActX,           pathOf("/user/hand/left/input/dpad_left/click") };
        binds[nb++] = { mActY,           pathOf("/user/hand/left/input/dpad_up/click") };
        binds[nb++] = { mActStickL,      pathOf("/user/hand/left/input/thumbstick/click") };
        binds[nb++] = { mActStickR,      pathOf("/user/hand/right/input/thumbstick/click") };
        binds[nb++] = { mActHandPose[0], pathOf("/user/hand/left/input/grip/pose") };
        binds[nb++] = { mActHandPose[1], pathOf("/user/hand/right/input/grip/pose") };
        binds[nb++] = { mActAimPose[0],  pathOf("/user/hand/left/input/aim/pose") };
        binds[nb++] = { mActAimPose[1],  pathOf("/user/hand/right/input/aim/pose") };
        binds[nb++] = { mActHaptic[0],   pathOf("/user/hand/left/output/haptic") };
        binds[nb++] = { mActHaptic[1],   pathOf("/user/hand/right/output/haptic") };
        const uint32_t baseCount = nb;
        if (okExtra) {
            for (int k = 0; k < 8; ++k) binds[nb++] = { mActExtra[k], pathOf(kExtraPaths[k]) };
        }
        const uint32_t extraCount = nb;
        // Per-group capacitive touch release (matching source/frame_dg.inc)
        bool frameRestAdded = false;
        if (restActionsOk) {
            static const char* kTouch[2][10] = {
                {"squeeze","trigger","bumper","thumbstick","dpad_up","dpad_down","dpad_left","dpad_right","view","system"},
                {"squeeze","trigger","bumper","thumbstick","a","b","x","y","menu","system"}
            };
            frameRestAdded = true;
            for (int h = 0; h < 2 && frameRestAdded; ++h) {
                for (int k = 0; k < 10; ++k) {
                    char path[96];
                    std::snprintf(path, sizeof(path), "/user/hand/%s/input/%s/touch",
                                  h ? "right" : "left", kTouch[h][k]);
                    XrPath pt = pathOf(path);
                    if (!pt) { frameRestAdded = false; nb = extraCount; break; }
                    binds[nb++] = { mActRestTouch[h][k == 0 ? 2 : (k <= 2 ? 1 : 0)], pt };
                }
            }
        }
        XrInteractionProfileSuggestedBinding sb{};
        sb.type = XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING;
        sb.interactionProfile = pathOf("/interaction_profiles/valve/frame_controller_valve");
        sb.suggestedBindings = binds;
        sb.countSuggestedBindings = nb;
        XrResult fr = pSuggestBindings(mInstance, &sb);
        if (XR_SUCCEEDED(fr) && frameRestAdded) {
            mRestBindings |= 1u;
        } else if (XR_FAILED(fr) && frameRestAdded) {
            sb.countSuggestedBindings = extraCount;
            fr = pSuggestBindings(mInstance, &sb);
        }
        if (XR_SUCCEEDED(fr) && okExtra) mExtraBound = true;
        if (XR_FAILED(fr) && okExtra) {
            sb.countSuggestedBindings = baseCount;
            fr = pSuggestBindings(mInstance, &sb);
        }
        Say("  suggest bindings %-46s -> %s (%d, extra=%d restTouch=%d)",
            "/interaction_profiles/valve/frame_controller_valve",
            XR_SUCCEEDED(fr) ? "OK" : "skipped", (int)fr,
            mExtraBound ? 1 : 0, (mRestBindings & 1u) ? 1 : 0);
    }

    // Optional OpenXR eye gaze (XR_EXT_eye_gaze_interaction, matching source/eyes_s.inc)
    if (mEyeExtEnabled) {
        if (mkAct("eye_gaze", "Eye Gaze", XR_ACTION_TYPE_POSE_INPUT, &mActEyeGaze)) {
            XrActionSuggestedBinding eb = { mActEyeGaze, pathOf("/user/eyes_ext/input/gaze_ext/pose") };
            suggest("/interaction_profiles/ext/eye_gaze_interaction", &eb, 1);
        }
    }

    // Optional HTC Vive Waist Tracker (XR_HTCX_vive_tracker_interaction, matching source/tracking_q.inc)
    if (mWaistExtEnabled) {
        if (mkAct("waist_pose", "Waist Tracker", XR_ACTION_TYPE_POSE_INPUT, &mActWaistPose)) {
            XrActionSuggestedBinding wb = { mActWaistPose, pathOf("/user/vive_tracker_htcx/role/waist/input/grip/pose") };
            suggest("/interaction_profiles/htc/vive_tracker_htcx", &wb, 1);
        }
    }

    // Cache interaction profile paths for VRBIND profile detection (0=Touch..5=Frame).
    mHandSubPath[0] = pathOf("/user/hand/left");
    mHandSubPath[1] = pathOf("/user/hand/right");
    mProfilePath[0] = pathOf("/interaction_profiles/oculus/touch_controller");
    mProfilePath[1] = pathOf("/interaction_profiles/valve/index_controller");
    mProfilePath[2] = pathOf("/interaction_profiles/htc/vive_controller");
    mProfilePath[3] = pathOf("/interaction_profiles/microsoft/motion_controller");
    mProfilePath[4] = pathOf("/interaction_profiles/khr/simple_controller");
    mProfilePath[5] = pathOf("/interaction_profiles/valve/frame_controller_valve");

    XrSessionActionSetsAttachInfo attach{};
    attach.type = XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO;
    attach.countActionSets = 1;
    attach.actionSets = &mActionSet;
    if (!Check(pAttachActionSets(mSession, &attach), "xrAttachSessionActionSets"))
        return false;

    if (pCreateActionSpace) {
        for (int i = 0; i < 2; ++i) {
            XrActionSpaceCreateInfo sp{};
            sp.type = XR_TYPE_ACTION_SPACE_CREATE_INFO;
            sp.action = mActHandPose[i];
            sp.subactionPath = XR_NULL_PATH;
            sp.poseInActionSpace.orientation.w = 1.0f;
            Check(pCreateActionSpace(mSession, &sp, &mHandSpace[i]), "xrCreateActionSpace(grip)");

            sp.action = mActAimPose[i];
            Check(pCreateActionSpace(mSession, &sp, &mAimSpace[i]), "xrCreateActionSpace(aim)");
        }
        if (mActEyeGaze) {
            XrActionSpaceCreateInfo sp{};
            sp.type = XR_TYPE_ACTION_SPACE_CREATE_INFO;
            sp.action = mActEyeGaze;
            sp.poseInActionSpace.orientation.w = 1.0f;
            if (XR_FAILED(pCreateActionSpace(mSession, &sp, &mEyeSpace))) mEyeSpace = XR_NULL_HANDLE;
            if (mEyeSpace && pCreateReferenceSpace) {
                XrReferenceSpaceCreateInfo vs{};
                vs.type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO;
                vs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
                vs.poseInReferenceSpace.orientation.w = 1.0f;
                if (XR_FAILED(pCreateReferenceSpace(mSession, &vs, &mViewSpace))) mViewSpace = XR_NULL_HANDLE;
            }
        }
        if (mActWaistPose) {
            XrActionSpaceCreateInfo sp{};
            sp.type = XR_TYPE_ACTION_SPACE_CREATE_INFO;
            sp.action = mActWaistPose;
            sp.poseInActionSpace.orientation.w = 1.0f;
            if (XR_FAILED(pCreateActionSpace(mSession, &sp, &mWaistSpace))) mWaistSpace = XR_NULL_HANDLE;
        }
    }

    if (mHandTrackingEnabled && pCreateHandTracker) {
        for (int i = 0; i < 2; ++i) {
            XrHandTrackerCreateInfoEXT ci{};
            ci.type = XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT;
            ci.hand = (i == 0) ? XR_HAND_LEFT_EXT : XR_HAND_RIGHT_EXT;
            ci.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;
            XrResult r = pCreateHandTracker(mSession, &ci, &mHandTracker[i]);
            Say("  XR_EXT_hand_tracking hand %d -> %s (%d)",
                i, XR_SUCCEEDED(r) ? "ready" : "unavailable", (int)r);
            if (XR_FAILED(r)) mHandTracker[i] = XR_NULL_HANDLE;
        }
    }

    mActionsAttached = true;
    Say("  OpenXR controller actions + grip/aim pose spaces attached");
    return true;
}

// Anatomical flexion-plane curl retargeting matching source/frame_curl_di.inc.
static bool ComputeFrameCurl(const XrHandJointLocationEXT joints[26], int hand, int finger, float& outCurl) {
    auto posOf = [&](int j, float p[3]) -> bool {
        if ((joints[j].locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) == 0) return false;
        p[0] = joints[j].pose.position.x;
        p[1] = joints[j].pose.position.y;
        p[2] = joints[j].pose.position.z;
        for (int k = 0; k < 3; ++k) if (!std::isfinite(p[k]) || std::fabs(p[k]) >= 1000.0f) return false;
        return true;
    };
    auto dot3 = [](const float a[3], const float b[3]) { return a[0]*b[0] + a[1]*b[1] + a[2]*b[2]; };
    auto cross3 = [](const float a[3], const float b[3], float o[3]) {
        o[0] = a[1]*b[2] - a[2]*b[1];
        o[1] = a[2]*b[0] - a[0]*b[2];
        o[2] = a[0]*b[1] - a[1]*b[0];
    };
    auto unit3 = [&](float v[3]) -> bool {
        float l = std::sqrt(dot3(v, v));
        if (!(l > 1e-6f)) return false;
        v[0] /= l; v[1] /= l; v[2] /= l;
        return true;
    };
    auto clamp01 = [](float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); };

    if (finger == 0) {
        auto bend = [&](int a, int b, int c, float& ang) -> bool {
            float pa[3], pb[3], pc[3];
            if (!posOf(a, pa) || !posOf(b, pb) || !posOf(c, pc)) return false;
            float u[3] = {pb[0]-pa[0], pb[1]-pa[1], pb[2]-pa[2]};
            float v[3] = {pc[0]-pb[0], pc[1]-pb[1], pc[2]-pb[2]};
            float nu = dot3(u, u), nv = dot3(v, v);
            if (!(nu > 1e-6f && nu < 0.04f && nv > 1e-6f && nv < 0.04f)) return false;
            float cs = std::max(-1.0f, std::min(1.0f, dot3(u, v) / std::sqrt(nu * nv)));
            ang = std::atan2(std::sqrt(std::max(0.0f, 1.0f - cs * cs)), cs);
            return ang >= 0.0f && ang < 3.15f;
        };
        float a = 0.0f, b = 0.0f;
        if (!bend(2, 3, 4, a) || !bend(3, 4, 5, b)) return false;
        outCurl = 0.55f * clamp01((a + b - 0.566961826f) / (2.065302268f - 0.566961826f));
        return true;
    }

    static const float kOpen[4]   = {0.12683541f, 0.11057418f, 0.23616299f, 0.20579153f};
    static const float kClosed[4] = {4.82845678f, 4.96191741f, 4.85911875f, 4.38118567f};
    float wrist[3], idx[3], mid[3], lit[3], lat[3], fwd[3], nrm[3], axis[3];
    if (!posOf(1, wrist) || !posOf(7, idx) || !posOf(12, mid) || !posOf(22, lit)) return false;
    for (int k = 0; k < 3; ++k) { lat[k] = idx[k] - lit[k]; fwd[k] = mid[k] - wrist[k]; }
    cross3(fwd, lat, nrm);
    if (!unit3(nrm)) return false;

    float p[5][3];
    int start = 6 + (finger - 1) * 5;
    for (int d = 0; d < 5; ++d) if (!posOf(start + d, p[d])) return false;
    for (int k = 0; k < 3; ++k) fwd[k] = p[1][k] - p[0][k];
    if (!unit3(fwd)) return false;
    cross3(fwd, nrm, axis);
    if (!unit3(axis)) return false;

    float sum = 0.0f;
    for (int d = 1; d < 4; ++d) {
        float u[3], v[3], cr[3];
        for (int k = 0; k < 3; ++k) { u[k] = p[d][k] - p[d-1][k]; v[k] = p[d+1][k] - p[d][k]; }
        float nu = dot3(u, u), nv = dot3(v, v);
        if (!(nu > 1e-6f && nu < 0.04f && nv > 1e-6f && nv < 0.04f)) return false;
        float du = dot3(u, axis), dv = dot3(v, axis);
        for (int k = 0; k < 3; ++k) { u[k] -= du * axis[k]; v[k] -= dv * axis[k]; }
        if (dot3(u, u) < nu * 0.01f || dot3(v, v) < nv * 0.01f) return false;
        if (!unit3(u) || !unit3(v)) return false;
        cross3(u, v, cr);
        float a = std::atan2(dot3(cr, axis), dot3(u, v));
        if (!(a >= -3.142f && a <= 3.142f)) return false;
        sum += hand ? -a : a;
    }
    outCurl = clamp01((sum - kOpen[finger - 1]) / (kClosed[finger - 1] - kOpen[finger - 1]));
    return true;
}

void Session::SyncInput() {
    mInput = {};
    if (!mSessionRunning || !mActionsAttached || !pSyncActions) return;

    XrActiveActionSet aas{};
    aas.actionSet = mActionSet;
    aas.subactionPath = XR_NULL_PATH;
    XrActionsSyncInfo asi{};
    asi.type = XR_TYPE_ACTIONS_SYNC_INFO;
    asi.countActiveActionSets = 1;
    asi.activeActionSets = &aas;
    XrResult sr = pSyncActions(mSession, &asi);
    if (sr == XR_SESSION_NOT_FOCUSED || XR_FAILED(sr)) return;

    mInput.active = true;
    auto getBool = [&](XrAction act) -> bool {
        if (!act || !pGetActionStateBoolean) return false;
        XrActionStateGetInfo gi{};
        gi.type = XR_TYPE_ACTION_STATE_GET_INFO;
        gi.action = act;
        XrActionStateBoolean st{};
        st.type = XR_TYPE_ACTION_STATE_BOOLEAN;
        if (XR_SUCCEEDED(pGetActionStateBoolean(mSession, &gi, &st)) && st.isActive)
            return st.currentState != XR_FALSE;
        return false;
    };
    auto getFloat = [&](XrAction act) -> float {
        if (!act || !pGetActionStateFloat) return 0.0f;
        XrActionStateGetInfo gi{};
        gi.type = XR_TYPE_ACTION_STATE_GET_INFO;
        gi.action = act;
        XrActionStateFloat st{};
        st.type = XR_TYPE_ACTION_STATE_FLOAT;
        if (XR_SUCCEEDED(pGetActionStateFloat(mSession, &gi, &st)) && st.isActive)
            return st.currentState;
        return 0.0f;
    };
    auto getVec2 = [&](XrAction act, float& ox, float& oy) {
        if (!act || !pGetActionStateVector2f) return;
        XrActionStateGetInfo gi{};
        gi.type = XR_TYPE_ACTION_STATE_GET_INFO;
        gi.action = act;
        XrActionStateVector2f st{};
        st.type = XR_TYPE_ACTION_STATE_VECTOR2F;
        if (XR_SUCCEEDED(pGetActionStateVector2f(mSession, &gi, &st)) && st.isActive) {
            ox = st.currentState.x;
            oy = st.currentState.y;
        }
    };

    getVec2(mActMove, mInput.moveX, mInput.moveY);
    getVec2(mActTurn, mInput.turnX, mInput.turnY);
    mInput.triggerL = getFloat(mActTriggerL);
    mInput.triggerR = getFloat(mActTriggerR);
    mInput.gripL    = getFloat(mActGripL);
    mInput.gripR    = getFloat(mActGripR);
    mInput.btnA     = getBool(mActA);
    mInput.btnB     = getBool(mActB);
    mInput.btnX     = getBool(mActX);
    mInput.btnY     = getBool(mActY);
    mInput.menu     = getBool(mActMenu);
    mInput.stickL   = getBool(mActStickL);
    mInput.stickR   = getBool(mActStickR);
    mInput.displayTime = mFrameState.predictedDisplayTime;
    mInput.eyeAvailable = (mEyeSpace != XR_NULL_HANDLE && mViewSpace != XR_NULL_HANDLE);

    mInput.rawBtn[0] = mInput.btnA;
    mInput.rawBtn[1] = mInput.btnB;
    mInput.rawBtn[2] = mInput.btnX;
    mInput.rawBtn[3] = mInput.btnY;
    mInput.rawBtn[4] = mInput.stickL;
    mInput.rawBtn[5] = mInput.stickR;
    if (mExtraBound) {
        for (int k = 0; k < 8; ++k) mInput.rawBtn[6 + k] = getBool(mActExtra[k]);
    }

    // Per-group capacitive rest-release evaluation (exact port of source/frame_rest_dl.inc + frame_rest_dz.inc)
    bool handAllReleased[2] = { false, false };
    if (mRestBindings && pGetActionStateBoolean && pGetActionStateFloat) {
        const XrAction trigActs[2] = { mActTriggerL, mActTriggerR };
        const XrAction gripActs[2] = { mActGripL,    mActGripR };
        for (int h = 0; h < 2; ++h) {
            const uint32_t profBit = (mProfileIndex[h] == 5) ? 1u : ((mProfileIndex[h] == 1) ? 2u : 0u);
            if (!(profBit & mRestBindings)) continue;
            XrActionStateFloat gs{}, ts{};
            gs.type = XR_TYPE_ACTION_STATE_FLOAT; ts.type = XR_TYPE_ACTION_STATE_FLOAT;
            XrActionStateGetInfo gi{};
            gi.type = XR_TYPE_ACTION_STATE_GET_INFO;
            gi.action = gripActs[h];
            bool gOk = XR_SUCCEEDED(pGetActionStateFloat(mSession, &gi, &gs)) && gs.isActive;
            gi.action = trigActs[h];
            bool tOk = XR_SUCCEEDED(pGetActionStateFloat(mSession, &gi, &ts)) && ts.isActive;

            uint32_t knownMask = 0, touchedMask = 0, releasedMask = 0;
            for (int group = 0; group < 3; ++group) {
                XrActionStateBoolean bs{};
                bs.type = XR_TYPE_ACTION_STATE_BOOLEAN;
                gi.action = mActRestTouch[h][group];
                bool known = mActRestTouch[h][group] &&
                             XR_SUCCEEDED(pGetActionStateBoolean(mSession, &gi, &bs)) && bs.isActive;
                bool touched = known && (bs.currentState != XR_FALSE);
                if (profBit == 2u && group == 2) {
                    known = gOk && gs.currentState >= 0.0f && gs.currentState <= 1.0f;
                    touched = known && gs.currentState > 0.02f;
                }
                const uint32_t mask = (group == 0) ? 1u : ((group == 1) ? 2u : 28u);
                if (known) knownMask |= mask;
                if (touched) touchedMask |= mask;
                const bool ak = (group == 0) ? true : ((group == 1) ? tOk : gOk);
                const float av = (group == 0) ? 0.0f : ((group == 1) ? ts.currentState : gs.currentState);
                if (known && !touched && ak && av >= 0.0f && av <= 0.02f) releasedMask |= mask;
            }
            handAllReleased[h] = (knownMask == 31u && touchedMask == 0u && releasedMask == 31u);
        }
    }

    if (pLocateSpace && mFrameState.predictedDisplayTime > 0) {
        const XrSpaceLocationFlags need =
            XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
        for (int i = 0; i < 2; ++i) {
            if (mHandSpace[i]) {
                XrSpaceLocation loc{};
                loc.type = XR_TYPE_SPACE_LOCATION;
                if (XR_SUCCEEDED(pLocateSpace(mHandSpace[i], mSpace, mFrameState.predictedDisplayTime, &loc)) &&
                    (loc.locationFlags & need) == need) {
                    mInput.handValid[i] = true;
                    mInput.handPose[i]  = loc.pose;
                }
            }
            if (mAimSpace[i]) {
                XrSpaceLocation loc{};
                loc.type = XR_TYPE_SPACE_LOCATION;
                if (XR_SUCCEEDED(pLocateSpace(mAimSpace[i], mSpace, mFrameState.predictedDisplayTime, &loc)) &&
                    (loc.locationFlags & need) == need) {
                    mInput.aimValid[i] = true;
                    mInput.aimPose[i]  = loc.pose;
                }
            }
            if (mHandTracker[i] && pLocateHandJoints) {
                XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT]{};
                XrHandJointLocationsEXT out{};
                out.type = XR_TYPE_HAND_JOINT_LOCATIONS_EXT;
                out.jointCount = XR_HAND_JOINT_COUNT_EXT;
                out.jointLocations = joints;
                XrHandJointsMotionRangeInfoEXT mr{};
                mr.type = XR_TYPE_HAND_JOINTS_MOTION_RANGE_INFO_EXT;
                mr.handJointsMotionRange = XR_HAND_JOINTS_MOTION_RANGE_UNOBSTRUCTED_EXT;
                XrHandJointsLocateInfoEXT li{};
                li.type = XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT;
                li.next = mMotionRangeEnabled ? &mr : nullptr;
                li.baseSpace = mSpace;
                li.time = mFrameState.predictedDisplayTime;
                if (XR_SUCCEEDED(pLocateHandJoints(mHandTracker[i], &li, &out)) &&
                    out.isActive && out.jointCount == XR_HAND_JOINT_COUNT_EXT) {
                    int okCount = 0;
                    const int64_t nowT = mFrameState.predictedDisplayTime;
                    for (int f = 0; f < 5; ++f) {
                        float c = 0.0f;
                        if (ComputeFrameCurl(joints, i, f, c)) {
                            mInput.rawFingerCurl[i][f] = c;
                            const float fMax = (f == 0) ? 0.55f : 1.0f;
                            const float v = std::max(0.0f, std::min(1.0f, c / fMax));
                            if (!mFtRestManual[i][f]) {
                                // Automatic stable released-pose learning (source/frame_rest_dz.inc)
                                if (!handAllReleased[i] || v > 0.45f) {
                                    mFtAutoSince[i][f] = 0;
                                } else {
                                    const float delta = std::fabs(v - mFtAutoCand[i][f]);
                                    if (!mFtAutoSince[i][f] || nowT <= mFtAutoLast[i][f] ||
                                        (nowT - mFtAutoLast[i][f]) > 100000000LL || delta > 0.015f) {
                                        mFtAutoCand[i][f] = v;
                                        mFtAutoSince[i][f] = nowT;
                                    } else if ((nowT - mFtAutoSince[i][f]) >= 400000000LL) {
                                        if (!mFtRestLearned[i][f] || mFtAutoCand[i][f] < mFtRestRef[i][f]) {
                                            mFtRestRef[i][f] = mFtAutoCand[i][f];
                                            mFtRestLearned[i][f] = true;
                                        }
                                    }
                                }
                                mFtAutoLast[i][f] = nowT;
                            }
                            if (mFtRestLearned[i][f] && mFtRestRef[i][f] < 0.92f) {
                                c = fMax * std::max(0.0f, std::min(1.0f, (v - mFtRestRef[i][f]) / (1.0f - mFtRestRef[i][f])));
                            }
                            mInput.fingerCurl[i][f] = c;
                            ++okCount;
                        }
                    }
                    if (okCount == 5) mInput.fingerValid[i] = true;
                }
            }
        }

        // Optional eye gaze pose (XR_EXT_eye_gaze_interaction, source/eyes_s.inc)
        if (mEyeSpace && mViewSpace && mActEyeGaze && pGetActionStatePose) {
            XrActionStateGetInfo gi{};
            gi.type = XR_TYPE_ACTION_STATE_GET_INFO;
            gi.action = mActEyeGaze;
            XrActionStatePose pst{};
            pst.type = XR_TYPE_ACTION_STATE_POSE;
            if (XR_SUCCEEDED(pGetActionStatePose(mSession, &gi, &pst)) && pst.isActive) {
                XrSpaceLocation eloc{}, hloc{};
                eloc.type = XR_TYPE_SPACE_LOCATION;
                hloc.type = XR_TYPE_SPACE_LOCATION;
                XrEyeGazeSampleTimeEXT stime{};
                stime.type = XR_TYPE_EYE_GAZE_SAMPLE_TIME_EXT;
                eloc.next = &stime;
                const XrSpaceLocationFlags tracked = need |
                    XR_SPACE_LOCATION_POSITION_TRACKED_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
                if (XR_SUCCEEDED(pLocateSpace(mEyeSpace, mSpace, mFrameState.predictedDisplayTime, &eloc)) &&
                    (eloc.locationFlags & tracked) == tracked) {
                    const XrTime ht = (stime.time > 0) ? stime.time : mFrameState.predictedDisplayTime;
                    if (XR_SUCCEEDED(pLocateSpace(mViewSpace, mSpace, ht, &hloc)) &&
                        (hloc.locationFlags & need) == need) {
                        mInput.eyeValid    = true;
                        mInput.eyePose     = eloc.pose;
                        mInput.eyeHeadPose = hloc.pose;
                    }
                }
            }
        }

        // Optional HTC Vive Waist Tracker pose (XR_HTCX_vive_tracker_interaction, source/tracking_q.inc)
        if (mWaistSpace) {
            XrSpaceLocation wloc{};
            wloc.type = XR_TYPE_SPACE_LOCATION;
            if (XR_SUCCEEDED(pLocateSpace(mWaistSpace, mSpace, mFrameState.predictedDisplayTime, &wloc)) &&
                (wloc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0) {
                mInput.waistValid = true;
                mInput.waistPose  = wloc.pose;
            }
        }
    }

    // Finger rest-pose reset state machine (matching source/finger_reset_ea.inc).
    if (mFtResetState == 1 || mFtResetState == 2) {
        const int64_t now = mFrameState.predictedDisplayTime;
        if (now <= 0 || now < mFtResetStart) {
            mFtResetState = 4;
        } else {
            const int64_t elapsed = now - mFtResetStart;
            if (elapsed < 5000000000LL) {
                mFtResetCountdown = (uint32_t)((5000000000LL - elapsed + 999999999LL) / 1000000000LL);
            } else {
                mFtResetState = 2;
                if (elapsed > 15000000000LL) {
                    mFtResetState = 4;
                    Say("Finger rest reset failed: no stable released pose");
                } else {
                    bool ok = mInput.fingerValid[0] && mInput.fingerValid[1] &&
                              mInput.gripL <= 0.05f && mInput.gripR <= 0.05f &&
                              mInput.triggerL <= 0.05f && mInput.triggerR <= 0.05f;
                    for (int h = 0; h < 2 && ok; ++h)
                        for (int f = 0; f < 5 && ok; ++f)
                            if (!(mInput.rawFingerCurl[h][f] >= 0.0f && mInput.rawFingerCurl[h][f] < 0.92f)) ok = false;
                    if (!ok) {
                        mFtStableStart = 0;
                        mFtRestCount = 0;
                    } else {
                        bool restart = (!mFtStableStart || now <= mFtResetLast || (now - mFtResetLast) > 100000000LL);
                        for (int h = 0; h < 2 && !restart; ++h) {
                            for (int f = 0; f < 5; ++f) {
                                float v = mInput.rawFingerCurl[h][f];
                                if (v < mFtRestMin[h][f] - 0.02f || v > mFtRestMax[h][f] + 0.02f ||
                                    (mFtRestMax[h][f] - mFtRestMin[h][f]) > 0.04f) {
                                    restart = true;
                                    break;
                                }
                            }
                        }
                        if (restart) {
                            mFtStableStart = now;
                            mFtRestCount = 0;
                            for (int h = 0; h < 2; ++h)
                                for (int f = 0; f < 5; ++f) {
                                    mFtRestMin[h][f] = mFtRestMax[h][f] = mInput.rawFingerCurl[h][f];
                                    mFtRestSum[h][f] = 0.0f;
                                }
                        }
                        ++mFtRestCount;
                        mFtResetLast = now;
                        for (int h = 0; h < 2; ++h)
                            for (int f = 0; f < 5; ++f) {
                                float v = mInput.rawFingerCurl[h][f];
                                if (v < mFtRestMin[h][f]) mFtRestMin[h][f] = v;
                                if (v > mFtRestMax[h][f]) mFtRestMax[h][f] = v;
                                mFtRestSum[h][f] += v;
                            }
                        if ((now - mFtStableStart) >= 750000000LL && mFtRestCount >= 8) {
                            for (int h = 0; h < 2; ++h)
                                for (int f = 0; f < 5; ++f) {
                                    const float fMax = (f == 0) ? 0.55f : 1.0f;
                                    mFtRestRef[h][f] = std::max(0.0f, std::min(0.90f, (mFtRestSum[h][f] / (float)mFtRestCount) / fMax));
                                    mFtRestLearned[h][f] = true;
                                    mFtRestManual[h][f] = true;
                                }
                            mFtResetState = 3;
                            Say("Finger rest reset complete (%u samples)", mFtRestCount);
                        }
                    }
                }
            }
        }
    }
}

void Session::RefreshInteractionProfiles() {
    if (!mSession || !mSessionRunning || !pGetCurrentProfile) return;
    static const char* kProfNames[6] = {
        "oculus_touch", "valve_index", "htc_vive", "wmr", "khr_simple", "valve_steam_frame"
    };
    int prev[2] = { mProfileIndex[0], mProfileIndex[1] };
    for (int h = 0; h < 2; ++h) {
        if (!mHandSubPath[h]) continue;
        XrInteractionProfileState st{};
        st.type = XR_TYPE_INTERACTION_PROFILE_STATE;
        if (XR_SUCCEEDED(pGetCurrentProfile(mSession, mHandSubPath[h], &st)) && st.interactionProfile != XR_NULL_PATH) {
            int idx = -1;
            for (int p = 0; p < 6; ++p) {
                if (mProfilePath[p] && st.interactionProfile == mProfilePath[p]) { idx = p; break; }
            }
            if (idx >= 0) mProfileIndex[h] = idx;
        }
    }
    if (mProfileIndex[0] != prev[0] || mProfileIndex[1] != prev[1]) {
        Say("OpenXR active interaction profiles: L=%s (%d) R=%s (%d)",
            (mProfileIndex[0] >= 0 && mProfileIndex[0] < 6) ? kProfNames[mProfileIndex[0]] : "unknown", mProfileIndex[0],
            (mProfileIndex[1] >= 0 && mProfileIndex[1] < 6) ? kProfNames[mProfileIndex[1]] : "unknown", mProfileIndex[1]);
    }
}

bool Session::BeginFingerReset() {
    if (!mSessionRunning || !mHandTrackingEnabled || !mHandTracker[0] || !mHandTracker[1]) {
        mFtResetState = 4;
        return false;
    }
    mFtResetStart = mFrameState.predictedDisplayTime;
    mFtStableStart = 0;
    mFtResetLast = 0;
    mFtRestCount = 0;
    mFtResetCountdown = 5;
    mFtResetState = 1;
    return true;
}

void Session::CancelFingerReset() {
    mFtResetState = 0;
}

void Session::PulseHaptic(int hand, float amplitude, float durationSec, float frequencyHz) {
    if (hand < 0 || hand > 1 || !mSessionRunning || !mActionsAttached || !pApplyHapticFeedback) return;
    if (!mActHaptic[hand]) return;
    XrHapticVibration vib{};
    vib.type      = XR_TYPE_HAPTIC_VIBRATION;
    vib.duration  = (XrDuration)(std::max(0.005f, std::min(1.0f, durationSec)) * 1e9f);
    vib.frequency = (frequencyHz > 0.0f) ? frequencyHz : XR_FREQUENCY_UNSPECIFIED;
    vib.amplitude = std::max(0.0f, std::min(1.0f, amplitude));

    XrHapticActionInfo hai{};
    hai.type          = XR_TYPE_HAPTIC_ACTION_INFO;
    hai.action        = mActHaptic[hand];
    hai.subactionPath = XR_NULL_PATH;
    pApplyHapticFeedback(mSession, &hai, (const XrHapticBaseHeader*)&vib);
}

bool Session::Init(LogFn log) {
    mLog = log;
    Say("OpenXR: initialising (Linux GLX)");
    if (!LoadLoader())              return false;
    if (!CreateInstanceAndSystem()) return false;
    if (!LoadGL())                  { Say("  required GL entry points missing"); return false; }
    if (!CreateSession())           return false;
    CreateActions(); // Non-fatal if controller actions fail
    if (!CreateSwapchains())        return false;
    glGenFramebuffers_(1, &mBlitFbo);
    Say("OpenXR: ready — waiting for session state READY");
    return true;
}

void Session::PollEvents() {
    XrEventDataBuffer ev{};
    ev.type = XR_TYPE_EVENT_DATA_BUFFER;
    while (pPollEvent && pPollEvent(mInstance, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            auto* s = (XrEventDataSessionStateChanged*)&ev;
            mState = s->state;
            Say("OpenXR: session state -> %d", (int)mState);
            if (mState == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{};
                bi.type = XR_TYPE_SESSION_BEGIN_INFO;
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                if (Check(pBeginSession(mSession, &bi), "xrBeginSession")) {
                    mSessionRunning = true;
                    Say("OpenXR: session RUNNING — frames are going to the headset");
                }
            } else if (mState == XR_SESSION_STATE_FOCUSED) {
                RefreshInteractionProfiles();
            } else if (mState == XR_SESSION_STATE_STOPPING) {
                pEndSession(mSession);
                mSessionRunning = false;
                Say("OpenXR: session stopped");
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
            RefreshInteractionProfiles();
        }
        ev = {};
        ev.type = XR_TYPE_EVENT_DATA_BUFFER;
    }
}

bool Session::BeginFrame() {
    if (!mSession) return false;
    PollEvents();
    if (!mSessionRunning) return false;

    XrFrameWaitInfo fwi{};
    fwi.type = XR_TYPE_FRAME_WAIT_INFO;
    mFrameState = {};
    mFrameState.type = XR_TYPE_FRAME_STATE;
    if (!Check(pWaitFrame(mSession, &fwi, &mFrameState), "xrWaitFrame")) return false;

    XrFrameBeginInfo fbi{};
    fbi.type = XR_TYPE_FRAME_BEGIN_INFO;
    if (!Check(pBeginFrame(mSession, &fbi), "xrBeginFrame")) return false;
    mFrameBegun = true;
    mSubmitted[0] = mSubmitted[1] = false;
    mQuadSubmitted = false;

    if (!mFrameState.shouldRender) return false;

    XrViewLocateInfo vli{};
    vli.type = XR_TYPE_VIEW_LOCATE_INFO;
    vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    vli.displayTime = mFrameState.predictedDisplayTime;
    vli.space = mSpace;

    XrViewState vs{};
    vs.type = XR_TYPE_VIEW_STATE;
    XrView v[2];
    for (int i = 0; i < 2; ++i) {
        v[i] = {};
        v[i].type = XR_TYPE_VIEW;
    }
    uint32_t got = 0;
    if (!Check(pLocateViews(mSession, &vli, &vs, 2, &got, v), "xrLocateViews")) return false;

    const bool ok = (vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) &&
                    (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);
    for (int i = 0; i < 2; ++i) {
        mViews[i].valid = ok;
        mViews[i].fov   = v[i].fov;
        mViews[i].pose  = v[i].pose;
    }
    return true;
}

void Session::SubmitEye(int eye, GLuint srcFbo, int srcW, int srcH) {
    if (!mSessionRunning || !mFrameBegun || eye < 0 || eye > 1) return;
    if (srcW <= 0 || srcH <= 0) return;
    Swap& s = mSwap[eye];

    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{};
    ai.type = XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO;
    if (!Check(pAcquireSwapchainImage(s.handle, &ai, &idx), "xrAcquireSwapchainImage")) return;
    XrSwapchainImageWaitInfo wi{};
    wi.type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO;
    wi.timeout = XR_INFINITE_DURATION;
    if (!Check(pWaitSwapchainImage(s.handle, &wi), "xrWaitSwapchainImage")) return;

    GLint prevRead = 0, prevDraw = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING_, &prevRead);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING_, &prevDraw);
    GLboolean wasSrgb = glIsEnabled(0x8DB9 /* GL_FRAMEBUFFER_SRGB */);
    if (wasSrgb) glDisable(0x8DB9);

    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER_, mBlitFbo);
    glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER_, GL_COLOR_ATTACHMENT0_,
                            GL_TEXTURE_2D, s.images[idx].image, 0);
    glBindFramebuffer_(GL_READ_FRAMEBUFFER_, srcFbo);
    if (srcFbo == 0) {
        glReadBuffer(GL_BACK);
    }
    glBlitFramebuffer_(0, 0, srcW, srcH, 0, 0, s.width, s.height,
                       GL_COLOR_BUFFER_BIT, GL_LINEAR);

    if (wasSrgb) glEnable(0x8DB9);
    glBindFramebuffer_(GL_READ_FRAMEBUFFER_, (GLuint)prevRead);
    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER_, (GLuint)prevDraw);

    XrSwapchainImageReleaseInfo ri{};
    ri.type = XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO;
    pReleaseSwapchainImage(s.handle, &ri);

    mProjViews[eye] = {};
    mProjViews[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
    mProjViews[eye].pose = mHaveRendered[eye] ? mRenderedPose[eye] : mViews[eye].pose;
    mProjViews[eye].fov  = mViews[eye].fov;
    mProjViews[eye].subImage.swapchain = s.handle;
    // Always submit the full swapchain image: asymmetric FOV cropping is performed
    // directly during CaptureEye's GL blit so SteamVR never needs partial imageRect.
    mProjViews[eye].subImage.imageRect.offset = {0, 0};
    mProjViews[eye].subImage.imageRect.extent = {s.width, s.height};

    mSubmitted[eye] = true;
}

void Session::SubmitQuad(GLuint srcFbo, int srcW, int srcH,
                         const XrPosef& pose, float widthM, float heightM) {
    if (!mSessionRunning || !mFrameBegun || srcW <= 0 || srcH <= 0) return;
    Swap& s = mSwap[0];
    if (!s.handle) return;

    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{};
    ai.type = XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO;
    if (!Check(pAcquireSwapchainImage(s.handle, &ai, &idx), "xrAcquireSwapchainImage(quad)")) return;
    XrSwapchainImageWaitInfo wi{};
    wi.type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO;
    wi.timeout = XR_INFINITE_DURATION;
    if (!Check(pWaitSwapchainImage(s.handle, &wi), "xrWaitSwapchainImage(quad)")) return;

    GLint prevRead = 0, prevDraw = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING_, &prevRead);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING_, &prevDraw);
    GLboolean wasSrgb = glIsEnabled(0x8DB9 /* GL_FRAMEBUFFER_SRGB */);
    if (wasSrgb) glDisable(0x8DB9);

    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER_, mBlitFbo);
    glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER_, GL_COLOR_ATTACHMENT0_,
                            GL_TEXTURE_2D, s.images[idx].image, 0);
    glBindFramebuffer_(GL_READ_FRAMEBUFFER_, srcFbo);
    if (srcFbo == 0) glReadBuffer(GL_BACK);
    glBlitFramebuffer_(0, 0, srcW, srcH, 0, 0, s.width, s.height,
                       GL_COLOR_BUFFER_BIT, GL_LINEAR);

    if (wasSrgb) glEnable(0x8DB9);
    glBindFramebuffer_(GL_READ_FRAMEBUFFER_, (GLuint)prevRead);
    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER_, (GLuint)prevDraw);

    XrSwapchainImageReleaseInfo ri{};
    ri.type = XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO;
    pReleaseSwapchainImage(s.handle, &ri);

    mQuadLayer = {};
    mQuadLayer.type = XR_TYPE_COMPOSITION_LAYER_QUAD;
    mQuadLayer.layerFlags = 0;
    mQuadLayer.space = mSpace;
    mQuadLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    mQuadLayer.subImage.swapchain = s.handle;
    mQuadLayer.subImage.imageRect.offset = {0, 0};
    mQuadLayer.subImage.imageRect.extent = {s.width, s.height};
    mQuadLayer.pose = pose;
    mQuadLayer.size = {widthM, heightM};
    mQuadSubmitted = true;
}

void Session::EndFrame() {
    if (!mFrameBegun) return;
    mFrameBegun = false;

    const XrCompositionLayerBaseHeader* layers[1] = { nullptr };
    uint32_t layerCount = 0;

    XrCompositionLayerProjection projLayer{};
    if (mFrameState.shouldRender) {
        if (mQuadSubmitted) {
            layers[0] = (const XrCompositionLayerBaseHeader*)&mQuadLayer;
            layerCount = 1;
        } else if (mSubmitted[0] && mSubmitted[1]) {
            projLayer.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
            projLayer.space = mSpace;
            projLayer.viewCount = 2;
            projLayer.views = mProjViews;
            layers[0] = (const XrCompositionLayerBaseHeader*)&projLayer;
            layerCount = 1;
        }
    }

    XrFrameEndInfo fei{};
    fei.type = XR_TYPE_FRAME_END_INFO;
    fei.displayTime = mFrameState.predictedDisplayTime;
    fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    fei.layerCount = layerCount;
    fei.layers     = layerCount ? layers : nullptr;
    Check(pEndFrame(mSession, &fei), "xrEndFrame");
}

void Session::Shutdown() {
    for (int i = 0; i < 2; ++i) {
        if (mSwap[i].handle && pDestroySwapchain) pDestroySwapchain(mSwap[i].handle);
        delete[] mSwap[i].images;
        mSwap[i].images = nullptr;
        mSwap[i].handle = XR_NULL_HANDLE;
    }
    for (int i = 0; i < 2; ++i) {
        if (mHandSpace[i] && pDestroySpace) pDestroySpace(mHandSpace[i]);
        mHandSpace[i] = XR_NULL_HANDLE;
        if (mAimSpace[i] && pDestroySpace) pDestroySpace(mAimSpace[i]);
        mAimSpace[i] = XR_NULL_HANDLE;
        if (mHandTracker[i] && pDestroyHandTracker) pDestroyHandTracker(mHandTracker[i]);
        mHandTracker[i] = XR_NULL_HANDLE;
    }
    if (mEyeSpace && pDestroySpace)   pDestroySpace(mEyeSpace);
    if (mViewSpace && pDestroySpace)  pDestroySpace(mViewSpace);
    if (mWaistSpace && pDestroySpace) pDestroySpace(mWaistSpace);
    mEyeSpace = mViewSpace = mWaistSpace = XR_NULL_HANDLE;
    if (mActionSet && pDestroyActionSet) pDestroyActionSet(mActionSet);
    mActionSet = XR_NULL_HANDLE;
    mActionsAttached = false;
    if (mSpace && pDestroySpace)       pDestroySpace(mSpace);
    if (mSession && pDestroySession)   pDestroySession(mSession);
    if (mInstance && pDestroyInstance) pDestroyInstance(mInstance);
    mSpace = XR_NULL_HANDLE;
    mSession = XR_NULL_HANDLE;
    mInstance = XR_NULL_HANDLE;
    mSessionRunning = false;
    if (mLoaderSo) {
        dlclose(mLoaderSo);
        mLoaderSo = nullptr;
    }
    Say("OpenXR: shut down");
}

} // namespace xrs
