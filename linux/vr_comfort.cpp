#include "vr_comfort.h"

#include <GL/gl.h>
#include <GL/glx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// Direct reuse of Windows asymmetric shoulder holster geometry (source/shoulder_geometry_fy.inc)
// and continuous torso/shoulder heading solver (source/shoulders_core_r.inc).
namespace shoulder_geom {
using i32 = int32_t;
using i64 = int64_t;
using u32 = uint32_t;
using u8  = uint8_t;
static float g_h576apSlotDepthScale = 1.0f;
static float h9_abs(float x) { return std::fabs(x); }
static float h5755eb_wrap_pi(float a) {
    while (a >  3.14159265358979f) a -= 6.28318530717959f;
    while (a < -3.14159265358979f) a += 6.28318530717959f;
    return a;
}
#include "../source/shoulder_geometry_fy.inc"
#include "../source/shoulders_core_r.inc"
static S26RShoulders g_torso{};
} // namespace shoulder_geom

namespace vrcomfort {

#define GL_VERTEX_SHADER_       0x8B31
#define GL_FRAGMENT_SHADER_     0x8B30
#define GL_COMPILE_STATUS_      0x8B81
#define GL_LINK_STATUS_         0x8B82
#define GL_CURRENT_PROGRAM_     0x8B8D
#define GL_VERTEX_ARRAY_BINDING_ 0x85B5
#define GL_BLEND_SRC_RGB_       0x80C9
#define GL_BLEND_DST_RGB_       0x80C8
#define GL_BLEND_SRC_ALPHA_     0x80CB
#define GL_BLEND_DST_ALPHA_     0x80CA
#define GL_BLEND_EQUATION_RGB_  0x8009
#define GL_BLEND_EQUATION_ALPHA_ 0x883D
#define GL_FUNC_ADD_            0x8006

typedef GLuint (*PFN_CreateShader)(GLenum);
typedef void   (*PFN_ShaderSource)(GLuint, GLsizei, const char* const*, const GLint*);
typedef void   (*PFN_CompileShader)(GLuint);
typedef void   (*PFN_DeleteShader)(GLuint);
typedef void   (*PFN_GetShaderiv)(GLuint, GLenum, GLint*);
typedef GLuint (*PFN_CreateProgram)(void);
typedef void   (*PFN_AttachShader)(GLuint, GLuint);
typedef void   (*PFN_LinkProgram)(GLuint);
typedef void   (*PFN_DeleteProgram)(GLuint);
typedef void   (*PFN_GetProgramiv)(GLuint, GLenum, GLint*);
typedef void   (*PFN_UseProgram)(GLuint);
typedef GLint  (*PFN_GetUniformLocation)(GLuint, const char*);
typedef void   (*PFN_Uniform2f)(GLint, GLfloat, GLfloat);
typedef void   (*PFN_GenVertexArrays)(GLsizei, GLuint*);
typedef void   (*PFN_BindVertexArray)(GLuint);
typedef void   (*PFN_BlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum);
typedef void   (*PFN_BlendEquationSeparate)(GLenum, GLenum);

static PFN_CreateShader          p_CreateShader = nullptr;
static PFN_ShaderSource          p_ShaderSource = nullptr;
static PFN_CompileShader         p_CompileShader = nullptr;
static PFN_DeleteShader          p_DeleteShader = nullptr;
static PFN_GetShaderiv           p_GetShaderiv = nullptr;
static PFN_CreateProgram         p_CreateProgram = nullptr;
static PFN_AttachShader          p_AttachShader = nullptr;
static PFN_LinkProgram           p_LinkProgram = nullptr;
static PFN_DeleteProgram         p_DeleteProgram = nullptr;
static PFN_GetProgramiv          p_GetProgramiv = nullptr;
static PFN_UseProgram            p_UseProgram = nullptr;
static PFN_GetUniformLocation    p_GetUniformLocation = nullptr;
static PFN_Uniform2f             p_Uniform2f = nullptr;
static PFN_GenVertexArrays       p_GenVertexArrays = nullptr;
static PFN_BindVertexArray       p_BindVertexArray = nullptr;
static PFN_BlendFuncSeparate     p_BlendFuncSeparate = nullptr;
static PFN_BlendEquationSeparate p_BlendEquationSeparate = nullptr;

static bool   g_vigTried = false;
static GLuint g_vigProg = 0;
static GLuint g_vigVao = 0;
static GLint  g_vigLoc = -1;
static float  g_vigAmount = 0.0f;
static double g_vigLastTime = 0.0;

static void ParseIniFile(const char* path, Settings& s, void (*logFn)(const char*, ...)) {
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[256];
    int count = 0;
    while (fgets(line, sizeof(line), f)) {
        char* p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '#' || *p == ';' || *p == '[' || *p == '\n' || *p == '\r' || !*p) continue;
        char* eq = std::strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char* keyEnd = eq - 1;
        while (keyEnd >= p && (*keyEnd == ' ' || *keyEnd == '\t')) *keyEnd-- = '\0';
        char* val = eq + 1;
        while (*val == ' ' || *val == '\t') ++val;

        if (std::strcmp(p, "TurnMode") == 0) {
            int v = std::atoi(val);
            if (v >= 0 && v <= 3) { s.turnMode = v; ++count; }
        } else if (std::strcmp(p, "TurnSpeed") == 0) {
            float v = std::strtof(val, nullptr);
            if (v > 1.0f && v < 300.0f) { s.turnSpeed = v; ++count; }
        } else if (std::strcmp(p, "Vignette") == 0 || std::strcmp(p, "VignetteMode") == 0) {
            int v = std::atoi(val);
            if (v >= 0 && v <= 3) { s.vignetteMode = v; ++count; }
        } else if (std::strcmp(p, "MoveMode") == 0) {
            int v = std::atoi(val);
            if (v >= 0 && v <= 3) { s.moveMode = v; ++count; }
        } else if (std::strcmp(p, "WorldScale") == 0) {
            float v = std::strtof(val, nullptr);
            if (v >= 0.5f && v <= 2.0f) { s.worldScale = v; ++count; }
        } else if (std::strcmp(p, "PhysicalCrouch") == 0) {
            s.physicalCrouch = (std::atoi(val) != 0); ++count;
        } else if (std::strcmp(p, "HeadFlashlight") == 0) {
            s.headFlashlight = (std::atoi(val) != 0); ++count;
        } else if (std::strcmp(p, "ShoulderHolster") == 0) {
            s.shoulderHolster = (std::atoi(val) != 0); ++count;
        } else if (std::strcmp(p, "HideShake") == 0 || std::strcmp(p, "HideScreenShake") == 0) {
            s.hideShake = (std::atoi(val) != 0); ++count;
        } else if (std::strcmp(p, "HideDistortion") == 0) {
            s.hideDistortion = (std::atoi(val) != 0); ++count;
        } else if (std::strcmp(p, "SMAA") == 0) {
            s.smaa = (std::atoi(val) != 0); ++count;
        } else if (std::strcmp(p, "DesktopMirror") == 0) {
            s.desktopMirror = (std::atoi(val) != 0); ++count;
        } else if (std::strcmp(p, "TextureBudget") == 0 || std::strcmp(p, "TextureBudgetBoost") == 0) {
            s.textureBudget = (std::atoi(val) != 0); ++count;
        } else if (std::strcmp(p, "SimRate") == 0 || std::strcmp(p, "SimulationRate") == 0) {
            int v = std::atoi(val);
            if (v == 60 || v == 120) { s.simRate = v; ++count; }
        } else if (std::strcmp(p, "AudioMode") == 0) {
            int v = std::atoi(val);
            if (v >= 0 && v <= 2) { s.audioMode = v; ++count; }
        } else if (std::strcmp(p, "HandAim") == 0) {
            s.handAim = (std::atoi(val) != 0); ++count;
        } else if (std::strcmp(p, "TerminalPullback") == 0) {
            float v = std::strtof(val, nullptr);
            if (v >= 0.0f && v <= 1.5f) { s.terminalPullback = v; ++count; }
        } else if (std::strcmp(p, "ReadPullback") == 0) {
            float v = std::strtof(val, nullptr);
            if (v >= 0.0f && v <= 1.5f) { s.readPullback = v; ++count; }
        }
    }
    fclose(f);
    if (count > 0 && logFn) logFn("VR settings: loaded %d values from %s", count, path);
}

void LoadSettings(Settings& out, void (*logFn)(const char*, ...)) {
    const char* assetDir = getenv("HPL3VR_ASSETS_DIR");
    if (assetDir && assetDir[0]) {
        char p[512];
        std::snprintf(p, sizeof(p), "%s/hpl3vr_vr_settings.ini", assetDir);
        ParseIniFile(p, out, logFn);
    }
    ParseIniFile("hpl3vr_vr_settings.ini", out, logFn);

    if (const char* v = getenv("HPL3VR_TURN_MODE")) {
        int m = std::atoi(v); if (m >= 0 && m <= 3) out.turnMode = m;
    }
    if (const char* v = getenv("HPL3VR_TURN_SPEED")) {
        float f = std::strtof(v, nullptr); if (f > 1.0f && f < 300.0f) out.turnSpeed = f;
    }
    if (const char* v = getenv("HPL3VR_VIGNETTE")) {
        int m = std::atoi(v); if (m >= 0 && m <= 3) out.vignetteMode = m;
    }
    if (const char* v = getenv("HPL3VR_MOVE_MODE")) {
        int m = std::atoi(v); if (m >= 0 && m <= 3) out.moveMode = m;
    }
    if (const char* v = getenv("HPL3VR_WORLD_SCALE")) {
        float f = std::strtof(v, nullptr); if (f >= 0.5f && f <= 2.0f) out.worldScale = f;
    }
    if (const char* v = getenv("HPL3VR_PHYSICAL_CROUCH")) {
        out.physicalCrouch = (std::atoi(v) != 0);
    }
    if (const char* v = getenv("HPL3VR_HEAD_FLASHLIGHT")) {
        out.headFlashlight = (std::atoi(v) != 0);
    }
    if (const char* v = getenv("HPL3VR_SHOULDER_HOLSTER")) {
        out.shoulderHolster = (std::atoi(v) != 0);
    }
    if (const char* v = getenv("HPL3VR_HIDE_SHAKE")) {
        out.hideShake = (std::atoi(v) != 0);
    }
    if (const char* v = getenv("HPL3VR_HIDE_DISTORTION")) {
        out.hideDistortion = (std::atoi(v) != 0);
    }
    if (const char* v = getenv("HPL3VR_SMAA")) {
        out.smaa = (std::atoi(v) != 0);
    }
    if (const char* v = getenv("HPL3VR_DESKTOP_MIRROR")) {
        out.desktopMirror = (std::atoi(v) != 0);
    }
    if (const char* v = getenv("HPL3VR_TEXTURE_BUDGET")) {
        out.textureBudget = (std::atoi(v) != 0);
    }
    // Check Windows-compatible hpl3vr_simulation_rate.txt opt-in before HPL3VR_SIM_RATE env override.
    if (FILE* sf = fopen("hpl3vr_simulation_rate.txt", "rb")) {
        char b[32] = {};
        size_t n = fread(b, 1, sizeof(b) - 1, sf);
        fclose(sf);
        if (n > 0 && std::atoi(b) == 120) out.simRate = 120;
    }
    if (const char* v = getenv("HPL3VR_SIM_RATE")) {
        int m = std::atoi(v); if (m == 60 || m == 120) out.simRate = m;
    }
    if (const char* v = getenv("HPL3VR_AUDIO_MODE")) {
        int m = std::atoi(v); if (m >= 0 && m <= 2) out.audioMode = m;
    }
    if (const char* v = getenv("HPL3VR_HAND_AIM")) {
        out.handAim = (std::atoi(v) != 0);
    }
    if (const char* v = getenv("HPL3VR_TERMINAL_PULLBACK")) {
        float f = std::strtof(v, nullptr); if (f >= 0.0f && f <= 1.5f) out.terminalPullback = f;
    }
    if (const char* v = getenv("HPL3VR_READ_PULLBACK")) {
        float f = std::strtof(v, nullptr); if (f >= 0.0f && f <= 1.5f) out.readPullback = f;
    }
}

bool InShoulderSlot(int slot,
                    const float headPos[3], float torsoYawRad,
                    const float handPos[3], float worldScale,
                    bool deposit) {
    if (slot < 0 || slot > 1 || !headPos || !handPos || !(worldScale > 0.1f)) return false;
    // Transform hand delta from OpenXR LOCAL into torso-yaw frame (+X right, +Y up, +Z rear).
    const float dx = handPos[0] - headPos[0];
    const float dy = handPos[1] - headPos[1];
    const float dz = handPos[2] - headPos[2];
    const float c = std::cos(torsoYawRad), s = std::sin(torsoYawRad);
    const float localX =  c * dx - s * dz;
    const float localY =  dy;
    const float localZ =  s * dx + c * dz;

    // Exact Windows calibrated shoulder slot anchors (source/s26n.c:11706, 12050):
    // ±21.5cm lateral, 7.0cm below eyes, 8.5cm behind head, radius 14.5cm.
    const float slotX = (slot == 0) ? -0.215f : +0.215f;
    const float slotY = -0.070f;
    const float slotZ =  0.085f;
    const float radius = 0.145f;
    const float rx = localX - slotX;
    const float ry = localY - slotY;
    const float rz = localZ - slotZ;
    const float score = deposit
        ? shoulder_geom::s26fz_deposit_score(rx, ry, rz, radius)
        : shoulder_geom::s26fy_slot_score(rx, ry, rz, radius);
    return score <= 1.0f;
}

void UpdateTorsoHeading(double nowSec, unsigned int recenterEpoch, bool valid,
                        const float headPos[3], float headYawRad, float headHorizLen,
                        const bool handValid[2], const float handPos[2][3],
                        bool waistTracked, float waistYawRad) {
    const int64_t nowNs = (int64_t)(nowSec * 1e9);
    if (!valid || !headPos) {
        shoulder_geom::s26fg_shoulder_step(&shoulder_geom::g_torso, nowNs, recenterEpoch,
                                           0, 0.0f, 0, 0.0f, 0, 0, 0.0f);
        return;
    }
    if (!shoulder_geom::g_torso.valid || shoulder_geom::g_torso.epoch != recenterEpoch) {
        shoulder_geom::g_torso.headSeen = 0;
        shoulder_geom::g_torso.headVertical = 0;
    }
    const float headRef = shoulder_geom::s26fv_head_reference(
        &shoulder_geom::g_torso, headYawRad, headHorizLen);
    const float curYaw = shoulder_geom::g_torso.valid ? shoulder_geom::g_torso.yaw : headRef;
    const float c = std::cos(curYaw), s = std::sin(curYaw);

    float local[2][3] = {};
    bool good[2] = { false, false };
    int reach = 0;
    for (int h = 0; h < 2; ++h) {
        if (!handValid[h]) continue;
        float dx = handPos[h][0] - headPos[0];
        float dy = handPos[h][1] - headPos[1];
        float dz = handPos[h][2] - headPos[2];
        if (!(std::fabs(dx) < 3.0f && std::fabs(dy) < 3.0f && std::fabs(dz) < 3.0f)) continue;
        local[h][0] =  c * dx - s * dz;
        local[h][1] =  dy;
        local[h][2] =  s * dx + c * dz;
        good[h] = true;
        const float pad = shoulder_geom::g_torso.reach ? 0.18f : 0.12f;
        for (int slot = 0; slot < 2; ++slot) {
            const float sx = slot ? +0.22f : -0.22f;
            const float sy = -0.14f, sz = 0.10f;
            const float r = 0.15f + pad;
            const float ex = (local[h][0] - sx) / 1.5f;
            const float ey = dy - sy;
            const float ez = local[h][2] - sz;
            if (ex*ex + ey*ey + ez*ez < r*r) reach = 1;
        }
    }
    int hands = (good[0] && good[1] && !reach) ? 1 : 0;
    float handYaw = headRef;
    if (hands) {
        for (int h = 0; h < 2; ++h) {
            if (local[h][2] > -0.10f || local[h][1] > -0.15f) hands = 0;
        }
        const float dx = handPos[1][0] - handPos[0][0];
        const float dz = handPos[1][2] - handPos[0][2];
        if (local[1][0] - local[0][0] < 0.15f || dx*dx + dz*dz > 1.44f) hands = 0;
        if (hands) handYaw = std::atan2(-dz, dx);
    }
    shoulder_geom::s26fg_shoulder_step(&shoulder_geom::g_torso, nowNs, recenterEpoch, 1,
                                       headRef, reach, handYaw, hands,
                                       waistTracked ? 1 : 0, waistYawRad);
}

bool GetTorsoYaw(float* outYawRad) {
    if (!shoulder_geom::g_torso.valid) return false;
    if (outYawRad) *outYawRad = shoulder_geom::g_torso.yaw;
    return true;
}

static bool InitVignetteGL(void (*logFn)(const char*, ...)) {
    if (g_vigTried) return g_vigProg != 0;
    g_vigTried = true;

    auto gpa = [](const char* n) -> void* { return (void*)glXGetProcAddressARB((const GLubyte*)n); };
    #define R(v, n) v = (decltype(v))gpa(n); if (!v) return false;
    R(p_CreateShader, "glCreateShader")
    R(p_ShaderSource, "glShaderSource")
    R(p_CompileShader, "glCompileShader")
    R(p_DeleteShader, "glDeleteShader")
    R(p_GetShaderiv, "glGetShaderiv")
    R(p_CreateProgram, "glCreateProgram")
    R(p_AttachShader, "glAttachShader")
    R(p_LinkProgram, "glLinkProgram")
    R(p_DeleteProgram, "glDeleteProgram")
    R(p_GetProgramiv, "glGetProgramiv")
    R(p_UseProgram, "glUseProgram")
    R(p_GetUniformLocation, "glGetUniformLocation")
    R(p_Uniform2f, "glUniform2f")
    R(p_GenVertexArrays, "glGenVertexArrays")
    R(p_BindVertexArray, "glBindVertexArray")
    R(p_BlendFuncSeparate, "glBlendFuncSeparate")
    R(p_BlendEquationSeparate, "glBlendEquationSeparate")
    #undef R

    // Exact fullscreen comfort vignette shader from source/vignette.c.inc
    const char* vsSrc =
        "#version 330 core\n"
        "out vec2 uv;\n"
        "void main(){\n"
        "  const vec2 p[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
        "  uv = p[gl_VertexID];\n"
        "  gl_Position = vec4(uv, 0.0, 1.0);\n"
        "}\n";
    const char* fsSrc =
        "#version 330 core\n"
        "in vec2 uv;\n"
        "uniform vec2 comfort;\n"
        "out vec4 color;\n"
        "void main(){\n"
        "  color = vec4(0.0, 0.0, 0.0, smoothstep(comfort.x, 1.0, length(uv)) * comfort.y);\n"
        "}\n";

    GLuint vs = p_CreateShader(GL_VERTEX_SHADER_);
    GLuint fs = p_CreateShader(GL_FRAGMENT_SHADER_);
    if (!vs || !fs) { if (vs) p_DeleteShader(vs); if (fs) p_DeleteShader(fs); return false; }
    p_ShaderSource(vs, 1, &vsSrc, nullptr);
    p_ShaderSource(fs, 1, &fsSrc, nullptr);
    p_CompileShader(vs);
    p_CompileShader(fs);
    GLint okV = 0, okF = 0;
    p_GetShaderiv(vs, GL_COMPILE_STATUS_, &okV);
    p_GetShaderiv(fs, GL_COMPILE_STATUS_, &okF);
    if (!okV || !okF) { p_DeleteShader(vs); p_DeleteShader(fs); return false; }

    g_vigProg = p_CreateProgram();
    p_AttachShader(g_vigProg, vs);
    p_AttachShader(g_vigProg, fs);
    p_LinkProgram(g_vigProg);
    p_DeleteShader(vs);
    p_DeleteShader(fs);
    GLint okL = 0;
    p_GetProgramiv(g_vigProg, GL_LINK_STATUS_, &okL);
    if (!okL) { p_DeleteProgram(g_vigProg); g_vigProg = 0; return false; }

    g_vigLoc = p_GetUniformLocation(g_vigProg, "comfort");
    p_GenVertexArrays(1, &g_vigVao);
    if (logFn) logFn("VR comfort vignette ready (per-eye radial mask)");
    return g_vigProg != 0 && g_vigVao != 0 && g_vigLoc >= 0;
}

void TickVignette(int mode, bool moving, bool smoothTurning, double nowSec) {
    if (mode <= 0) {
        g_vigAmount = 0.0f;
        g_vigLastTime = nowSec;
        return;
    }
    float dt = (g_vigLastTime > 0.0 && nowSec > g_vigLastTime) ? (float)(nowSec - g_vigLastTime) : 0.01f;
    g_vigLastTime = nowSec;
    if (dt > 0.1f) dt = 0.1f;

    float goal = (mode == 3 || moving || smoothTurning) ? 1.0f : 0.0f;
    float step = dt * (goal > g_vigAmount ? 6.0f : 3.0f);
    if (goal > g_vigAmount) g_vigAmount = std::min(goal, g_vigAmount + step);
    else                    g_vigAmount = std::max(goal, g_vigAmount - step);
}

void DrawVignette(int mode, void (*logFn)(const char*, ...)) {
    if (mode <= 0 || g_vigAmount <= 0.001f) return;
    if (!InitVignetteGL(logFn)) return;

    GLint prevProg = 0, prevVao = 0;
    GLint srcRGB = 0, dstRGB = 0, srcA = 0, dstA = 0, eqRGB = 0, eqA = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM_, &prevProg);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING_, &prevVao);
    glGetIntegerv(GL_BLEND_SRC_RGB_, &srcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB_, &dstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA_, &srcA);
    glGetIntegerv(GL_BLEND_DST_ALPHA_, &dstA);
    glGetIntegerv(GL_BLEND_EQUATION_RGB_, &eqRGB);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA_, &eqA);

    GLboolean prevDepth   = glIsEnabled(GL_DEPTH_TEST);
    GLboolean prevCull    = glIsEnabled(GL_CULL_FACE);
    GLboolean prevScissor = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean prevStencil = glIsEnabled(GL_STENCIL_TEST);
    GLboolean prevBlend   = glIsEnabled(GL_BLEND);
    GLboolean mask[4]     = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_BLEND);
    p_BlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
    p_BlendEquationSeparate(GL_FUNC_ADD_, GL_FUNC_ADD_);

    p_UseProgram(g_vigProg);
    p_BindVertexArray(g_vigVao);
    p_Uniform2f(g_vigLoc, (mode == 1) ? 0.82f : 0.63f, g_vigAmount);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    p_BindVertexArray((GLuint)prevVao);
    p_UseProgram((GLuint)prevProg);
    p_BlendFuncSeparate((GLenum)srcRGB, (GLenum)dstRGB, (GLenum)srcA, (GLenum)dstA);
    p_BlendEquationSeparate((GLenum)eqRGB, (GLenum)eqA);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    if (prevDepth)   glEnable(GL_DEPTH_TEST);   else glDisable(GL_DEPTH_TEST);
    if (prevCull)    glEnable(GL_CULL_FACE);    else glDisable(GL_CULL_FACE);
    if (prevScissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (prevStencil) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST);
    if (prevBlend)   glEnable(GL_BLEND);        else glDisable(GL_BLEND);
}

} // namespace vrcomfort
