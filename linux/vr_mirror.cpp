#include "vr_mirror.h"

#include <GL/glx.h>
#include <cstdint>

namespace mirror_core {
using i32 = int32_t;
#include "../source/desktop_combine_core_hq.inc"
} // namespace mirror_core

namespace vrmirror {

#define GL_VERTEX_SHADER_       0x8B31
#define GL_FRAGMENT_SHADER_     0x8B30
#define GL_COMPILE_STATUS_      0x8B81
#define GL_LINK_STATUS_         0x8B82
#define GL_CURRENT_PROGRAM_     0x8B8D
#define GL_VERTEX_ARRAY_BINDING_ 0x85B5
#define GL_ACTIVE_TEXTURE_      0x84E0
#define GL_TEXTURE0_            0x84C0
#define GL_SAMPLER_BINDING_     0x8919
#define GL_CLAMP_TO_EDGE_       0x812F
#define GL_FRAMEBUFFER_SRGB_    0x8DB9
#define GL_RASTERIZER_DISCARD_  0x8C89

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
typedef void   (*PFN_Uniform1i)(GLint, GLint);
typedef void   (*PFN_Uniform4f)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
typedef void   (*PFN_GenVertexArrays)(GLsizei, GLuint*);
typedef void   (*PFN_BindVertexArray)(GLuint);
typedef void   (*PFN_GenSamplers)(GLsizei, GLuint*);
typedef void   (*PFN_BindSampler)(GLuint, GLuint);
typedef void   (*PFN_SamplerParameteri)(GLuint, GLenum, GLint);
typedef void   (*PFN_ActiveTexture)(GLenum);

struct State {
    GLXContext ctx = nullptr;
    bool   tried = false;
    GLuint prog = 0, vao = 0, sampler = 0;
    GLint  loc[6] = {-1,-1,-1,-1,-1,-1};

    PFN_CreateShader       createShader = nullptr;
    PFN_ShaderSource       shaderSource = nullptr;
    PFN_CompileShader      compileShader = nullptr;
    PFN_DeleteShader       deleteShader = nullptr;
    PFN_GetShaderiv        getShaderiv = nullptr;
    PFN_CreateProgram      createProgram = nullptr;
    PFN_AttachShader       attachShader = nullptr;
    PFN_LinkProgram        linkProgram = nullptr;
    PFN_DeleteProgram      deleteProgram = nullptr;
    PFN_GetProgramiv       getProgramiv = nullptr;
    PFN_UseProgram         useProgram = nullptr;
    PFN_GetUniformLocation getUniformLocation = nullptr;
    PFN_Uniform1i          uniform1i = nullptr;
    PFN_Uniform4f          uniform4f = nullptr;
    PFN_GenVertexArrays    genVertexArrays = nullptr;
    PFN_BindVertexArray    bindVertexArray = nullptr;
    PFN_GenSamplers        genSamplers = nullptr;
    PFN_BindSampler        bindSampler = nullptr;
    PFN_SamplerParameteri  samplerParameteri = nullptr;
    PFN_ActiveTexture      activeTexture = nullptr;
};

static State g_st;

static bool Init(void (*logFn)(const char*, ...)) {
    GLXContext ctx = glXGetCurrentContext();
    if (!ctx) return false;
    if (g_st.ctx != ctx) {
        g_st = {};
        g_st.ctx = ctx;
    }
    if (g_st.tried) return g_st.prog != 0;
    g_st.tried = true;

    auto gpa = [](const char* n) -> void* { return (void*)glXGetProcAddressARB((const GLubyte*)n); };
    #define R(f, n) g_st.f = (decltype(g_st.f))gpa(n); if (!g_st.f) return false;
    R(createShader, "glCreateShader")
    R(shaderSource, "glShaderSource")
    R(compileShader, "glCompileShader")
    R(deleteShader, "glDeleteShader")
    R(getShaderiv, "glGetShaderiv")
    R(createProgram, "glCreateProgram")
    R(attachShader, "glAttachShader")
    R(linkProgram, "glLinkProgram")
    R(deleteProgram, "glDeleteProgram")
    R(getProgramiv, "glGetProgramiv")
    R(useProgram, "glUseProgram")
    R(getUniformLocation, "glGetUniformLocation")
    R(uniform1i, "glUniform1i")
    R(uniform4f, "glUniform4f")
    R(genVertexArrays, "glGenVertexArrays")
    R(bindVertexArray, "glBindVertexArray")
    R(genSamplers, "glGenSamplers")
    R(bindSampler, "glBindSampler")
    R(samplerParameteri, "glSamplerParameteri")
    R(activeTexture, "glActiveTexture")
    #undef R

    GLuint vs = g_st.createShader(GL_VERTEX_SHADER_);
    GLuint fs = g_st.createShader(GL_FRAGMENT_SHADER_);
    if (!vs || !fs) {
        if (vs) g_st.deleteShader(vs);
        if (fs) g_st.deleteShader(fs);
        return false;
    }
    const char* vsSrc = mirror_core::s26hq_vs;
    const char* fsSrc = mirror_core::s26hq_fs;
    g_st.shaderSource(vs, 1, &vsSrc, nullptr);
    g_st.shaderSource(fs, 1, &fsSrc, nullptr);
    g_st.compileShader(vs);
    g_st.compileShader(fs);
    GLint okV = 0, okF = 0;
    g_st.getShaderiv(vs, GL_COMPILE_STATUS_, &okV);
    g_st.getShaderiv(fs, GL_COMPILE_STATUS_, &okF);
    if (!okV || !okF) {
        g_st.deleteShader(vs);
        g_st.deleteShader(fs);
        return false;
    }

    g_st.prog = g_st.createProgram();
    g_st.attachShader(g_st.prog, vs);
    g_st.attachShader(g_st.prog, fs);
    g_st.linkProgram(g_st.prog);
    g_st.deleteShader(vs);
    g_st.deleteShader(fs);
    GLint okL = 0;
    g_st.getProgramiv(g_st.prog, GL_LINK_STATUS_, &okL);
    if (!okL) {
        g_st.deleteProgram(g_st.prog);
        g_st.prog = 0;
        return false;
    }

    g_st.loc[0] = g_st.getUniformLocation(g_st.prog, "eyeL");
    g_st.loc[1] = g_st.getUniformLocation(g_st.prog, "eyeR");
    g_st.loc[2] = g_st.getUniformLocation(g_st.prog, "boundsL");
    g_st.loc[3] = g_st.getUniformLocation(g_st.prog, "boundsR");
    g_st.loc[4] = g_st.getUniformLocation(g_st.prog, "viewBox");
    g_st.loc[5] = g_st.getUniformLocation(g_st.prog, "singleEye");
    for (int k = 0; k < 6; ++k) {
        if (g_st.loc[k] < 0) {
            g_st.deleteProgram(g_st.prog);
            g_st.prog = 0;
            return false;
        }
    }

    g_st.genVertexArrays(1, &g_st.vao);
    g_st.genSamplers(1, &g_st.sampler);
    if (!g_st.vao || !g_st.sampler) {
        g_st.deleteProgram(g_st.prog);
        g_st.prog = 0;
        return false;
    }
    g_st.samplerParameteri(g_st.sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    g_st.samplerParameteri(g_st.sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    g_st.samplerParameteri(g_st.sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE_);
    g_st.samplerParameteri(g_st.sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE_);

    if (logFn) logFn("VR desktop mirror: binocular projection-aligned blend ready (shared desktop_combine_core_hq.inc)");
    return true;
}

bool DrawCombined(GLuint texL, GLuint texR,
                  const float boundsL[4], const float boundsR[4],
                  int dstW, int dstH,
                  void (*logFn)(const char*, ...)) {
    if (!texL || !texR || !boundsL || !boundsR || dstW < 1 || dstH < 1) return false;
    float box[4];
    if (!mirror_core::s26hq_box(boundsL, boundsR, dstW, dstH, box)) return false;
    if (!Init(logFn)) return false;

    GLint prevProg = 0, prevVao = 0, prevActive = GL_TEXTURE0_;
    GLint prevTex[2] = {0, 0}, prevSamp[2] = {0, 0};
    GLint prevVp[4] = {0, 0, 0, 0};
    GLint prevPoly[2] = {GL_FILL, GL_FILL};
    GLboolean prevMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};

    glGetIntegerv(GL_CURRENT_PROGRAM_, &prevProg);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING_, &prevVao);
    glGetIntegerv(GL_ACTIVE_TEXTURE_, &prevActive);
    glGetIntegerv(GL_VIEWPORT, prevVp);
    glGetIntegerv(GL_POLYGON_MODE, prevPoly);
    glGetBooleanv(GL_COLOR_WRITEMASK, prevMask);

    const GLenum caps[] = {
        GL_DEPTH_TEST, GL_CULL_FACE, GL_SCISSOR_TEST, GL_STENCIL_TEST,
        GL_BLEND, GL_ALPHA_TEST, GL_FRAMEBUFFER_SRGB_, GL_RASTERIZER_DISCARD_
    };
    GLboolean prevCaps[sizeof(caps) / sizeof(caps[0])];
    for (size_t k = 0; k < sizeof(caps) / sizeof(caps[0]); ++k) {
        prevCaps[k] = glIsEnabled(caps[k]);
        glDisable(caps[k]);
    }

    const GLuint eyeTex[2] = { texL, texR };
    for (int k = 0; k < 2; ++k) {
        g_st.activeTexture((GLenum)(GL_TEXTURE0_ + k));
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex[k]);
        glGetIntegerv(GL_SAMPLER_BINDING_, &prevSamp[k]);
        glBindTexture(GL_TEXTURE_2D, eyeTex[k]);
        g_st.bindSampler((GLuint)k, g_st.sampler);
    }

    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glViewport(0, 0, dstW, dstH);

    g_st.useProgram(g_st.prog);
    g_st.bindVertexArray(g_st.vao);
    g_st.uniform1i(g_st.loc[0], 0);
    g_st.uniform1i(g_st.loc[1], 1);
    g_st.uniform1i(g_st.loc[5], 0);
    g_st.uniform4f(g_st.loc[2], boundsL[0], boundsL[1], boundsL[2], boundsL[3]);
    g_st.uniform4f(g_st.loc[3], boundsR[0], boundsR[1], boundsR[2], boundsR[3]);
    g_st.uniform4f(g_st.loc[4], box[0], box[1], box[2], box[3]);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    g_st.bindVertexArray((GLuint)prevVao);
    g_st.useProgram((GLuint)prevProg);
    for (int k = 0; k < 2; ++k) {
        g_st.activeTexture((GLenum)(GL_TEXTURE0_ + k));
        glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex[k]);
        g_st.bindSampler((GLuint)k, (GLuint)prevSamp[k]);
    }
    g_st.activeTexture((GLenum)prevActive);
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
    glPolygonMode(GL_FRONT_AND_BACK, (GLenum)prevPoly[0]);
    glColorMask(prevMask[0], prevMask[1], prevMask[2], prevMask[3]);
    for (size_t k = 0; k < sizeof(caps) / sizeof(caps[0]); ++k) {
        if (prevCaps[k]) glEnable(caps[k]); else glDisable(caps[k]);
    }
    return true;
}

} // namespace vrmirror
