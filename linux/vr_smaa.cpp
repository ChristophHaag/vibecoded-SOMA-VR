#include "vr_smaa.h"

#include <GL/glx.h>
#include <cstdint>
#include <cstring>

// Directly share Windows SMAA shader and lookup textures with zero modifications.
namespace smaa_assets {
#include "../source/smaa_shader_iu.inc"
#include "../third_party/smaa/Textures/AreaTex.h"
#include "../third_party/smaa/Textures/SearchTex.h"
} // namespace smaa_assets

namespace vrsmaa {

#define GL_FRAMEBUFFER_              0x8D40
#define GL_READ_FRAMEBUFFER_         0x8CA8
#define GL_DRAW_FRAMEBUFFER_         0x8CA9
#define GL_READ_FRAMEBUFFER_BINDING_ 0x8CAA
#define GL_DRAW_FRAMEBUFFER_BINDING_ 0x8CA6
#define GL_COLOR_ATTACHMENT0_        0x8CE0
#define GL_FRAMEBUFFER_COMPLETE_     0x8CD5
#define GL_VERTEX_SHADER_            0x8B31
#define GL_FRAGMENT_SHADER_          0x8B30
#define GL_COMPILE_STATUS_           0x8B81
#define GL_LINK_STATUS_              0x8B82
#define GL_CURRENT_PROGRAM_          0x8B8D
#define GL_VERTEX_ARRAY_BINDING_     0x85B5
#define GL_ACTIVE_TEXTURE_           0x84E0
#define GL_TEXTURE0_                 0x84C0
#define GL_SAMPLER_BINDING_          0x8919
#define GL_PIXEL_UNPACK_BUFFER_      0x88EC
#define GL_PIXEL_UNPACK_BUFFER_BIND_ 0x88EF
#define GL_CLAMP_TO_EDGE_            0x812F
#define GL_RGBA8_                    0x8058
#define GL_RG8_                      0x822B
#define GL_RG_                       0x8227
#define GL_R8_                       0x8229
#define GL_RED_                      0x1903
#define GL_FRAMEBUFFER_SRGB_         0x8DB9
#define GL_RASTERIZER_DISCARD_       0x8C89

typedef void   (*PFN_GenFramebuffers)(GLsizei, GLuint*);
typedef void   (*PFN_DeleteFramebuffers)(GLsizei, const GLuint*);
typedef void   (*PFN_BindFramebuffer)(GLenum, GLuint);
typedef void   (*PFN_FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (*PFN_CheckFramebufferStatus)(GLenum);
typedef void   (*PFN_BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
typedef GLuint (*PFN_CreateShader)(GLenum);
typedef void   (*PFN_ShaderSource)(GLuint, GLsizei, const char* const*, const GLint*);
typedef void   (*PFN_CompileShader)(GLuint);
typedef void   (*PFN_DeleteShader)(GLuint);
typedef void   (*PFN_GetShaderiv)(GLuint, GLenum, GLint*);
typedef void   (*PFN_GetShaderInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*);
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
typedef void   (*PFN_BindBuffer)(GLenum, GLuint);

struct SmaaCtx {
    GLXContext ctx = nullptr;
    int    tried = 0; // 0=not tried, 1=ok, -1=failed
    int    w = 0, h = 0;
    GLuint prog[3] = {0, 0, 0};
    GLint  metricLoc[3] = {-1, -1, -1};
    GLuint tex[5] = {0, 0, 0, 0, 0}; // [0]=edges, [1]=weights, [2]=out, [3]=areaTex, [4]=searchTex
    GLuint fbo[3] = {0, 0, 0};
    GLuint vao = 0;
    GLuint sampler = 0;

    PFN_GenFramebuffers        genFbo = nullptr;
    PFN_DeleteFramebuffers     delFbo = nullptr;
    PFN_BindFramebuffer        bindFbo = nullptr;
    PFN_FramebufferTexture2D   attachTex = nullptr;
    PFN_CheckFramebufferStatus checkFbo = nullptr;
    PFN_BlitFramebuffer        blit = nullptr;
    PFN_CreateShader           shader = nullptr;
    PFN_ShaderSource           source = nullptr;
    PFN_CompileShader          compile = nullptr;
    PFN_DeleteShader           delShader = nullptr;
    PFN_GetShaderiv            shaderStatus = nullptr;
    PFN_GetShaderInfoLog       shaderLog = nullptr;
    PFN_CreateProgram          program = nullptr;
    PFN_AttachShader           attach = nullptr;
    PFN_LinkProgram            link = nullptr;
    PFN_DeleteProgram          delProgram = nullptr;
    PFN_GetProgramiv           programStatus = nullptr;
    PFN_UseProgram             use = nullptr;
    PFN_GetUniformLocation     location = nullptr;
    PFN_Uniform1i              u1 = nullptr;
    PFN_Uniform4f              u4 = nullptr;
    PFN_GenVertexArrays        genVao = nullptr;
    PFN_BindVertexArray        bindVao = nullptr;
    PFN_GenSamplers            genSampler = nullptr;
    PFN_BindSampler            bindSampler = nullptr;
    PFN_SamplerParameteri      samplerParam = nullptr;
    PFN_ActiveTexture          active = nullptr;
    PFN_BindBuffer             bindBuffer = nullptr;
};

static SmaaCtx g_smaa;

static bool InitApi() {
    GLXContext ctx = glXGetCurrentContext();
    if (!ctx) return false;
    if (g_smaa.ctx != ctx) {
        g_smaa = {};
        g_smaa.ctx = ctx;
    }
    if (g_smaa.tried != 0) return g_smaa.tried == 1;
    g_smaa.tried = -1;

    auto gpa = [](const char* n) -> void* {
        return (void*)glXGetProcAddressARB((const GLubyte*)n);
    };
    #define R(f, n) g_smaa.f = (decltype(g_smaa.f))gpa(n); if (!g_smaa.f) return false;
    R(genFbo,       "glGenFramebuffers")
    R(delFbo,       "glDeleteFramebuffers")
    R(bindFbo,      "glBindFramebuffer")
    R(attachTex,    "glFramebufferTexture2D")
    R(checkFbo,     "glCheckFramebufferStatus")
    R(blit,         "glBlitFramebuffer")
    R(shader,       "glCreateShader")
    R(source,       "glShaderSource")
    R(compile,      "glCompileShader")
    R(delShader,    "glDeleteShader")
    R(shaderStatus, "glGetShaderiv")
    R(shaderLog,    "glGetShaderInfoLog")
    R(program,      "glCreateProgram")
    R(attach,       "glAttachShader")
    R(link,         "glLinkProgram")
    R(delProgram,   "glDeleteProgram")
    R(programStatus,"glGetProgramiv")
    R(use,          "glUseProgram")
    R(location,     "glGetUniformLocation")
    R(u1,           "glUniform1i")
    R(u4,           "glUniform4f")
    R(genVao,       "glGenVertexArrays")
    R(bindVao,      "glBindVertexArray")
    R(genSampler,   "glGenSamplers")
    R(bindSampler,  "glBindSampler")
    R(samplerParam, "glSamplerParameteri")
    R(active,       "glActiveTexture")
    R(bindBuffer,   "glBindBuffer")
    #undef R

    g_smaa.tried = 1;
    return true;
}

static const char* kVsMain[3] = {
    "out vec2 uv; out vec4 off[3]; void main(){ uv=vec2((gl_VertexID<<1)&2, gl_VertexID&2); gl_Position=vec4(uv*2.0-1.0,0.0,1.0); SMAAEdgeDetectionVS(uv,off); }",
    "out vec2 uv; out vec2 pix; out vec4 off[3]; void main(){ uv=vec2((gl_VertexID<<1)&2, gl_VertexID&2); gl_Position=vec4(uv*2.0-1.0,0.0,1.0); SMAABlendingWeightCalculationVS(uv,pix,off); }",
    "out vec2 uv; out vec4 off; void main(){ uv=vec2((gl_VertexID<<1)&2, gl_VertexID&2); gl_Position=vec4(uv*2.0-1.0,0.0,1.0); SMAANeighborhoodBlendingVS(uv,off); }"
};

static const char* kPsMain[3] = {
    "in vec2 uv; in vec4 off[3]; uniform sampler2D image0; out vec4 color; void main(){ color=vec4(SMAALumaEdgeDetectionPS(uv,off,image0),0.0,0.0); }",
    "in vec2 uv; in vec2 pix; in vec4 off[3]; uniform sampler2D image0,image1,image2; out vec4 color; void main(){ color=SMAABlendingWeightCalculationPS(uv,pix,off,image0,image1,image2,vec4(0.0)); }",
    "in vec2 uv; in vec4 off; uniform sampler2D image0,image1; out vec4 color; void main(){ color=SMAANeighborhoodBlendingPS(uv,off,image0,image1); }"
};

static bool EnsurePrograms(void (*logFn)(const char*, ...)) {
    if (g_smaa.prog[0] && g_smaa.prog[1] && g_smaa.prog[2]) return true;

    for (int pass = 0; pass < 3; ++pass) {
        GLuint sh[2] = {0, 0};
        bool ok = true;
        for (int k = 0; k < 2; ++k) {
            sh[k] = g_smaa.shader(k ? GL_FRAGMENT_SHADER_ : GL_VERTEX_SHADER_);
            const char* parts[4] = {
                k ? "#version 330 core\n#define SMAA_INCLUDE_VS 0\n#define SMAA_INCLUDE_PS 1\n"
                  : "#version 330 core\n#define SMAA_INCLUDE_VS 1\n#define SMAA_INCLUDE_PS 0\n",
                "#define SMAA_GLSL_3 1\n#define SMAA_PRESET_HIGH 1\nuniform vec4 metrics;\n#define SMAA_RT_METRICS metrics\n",
                smaa_assets::s26iu_shader,
                k ? kPsMain[pass] : kVsMain[pass]
            };
            g_smaa.source(sh[k], 4, parts, nullptr);
            g_smaa.compile(sh[k]);
            GLint st = 0;
            g_smaa.shaderStatus(sh[k], GL_COMPILE_STATUS_, &st);
            if (!st) {
                char msg[512] = {};
                GLsizei n = 0;
                g_smaa.shaderLog(sh[k], (GLsizei)sizeof(msg) - 1, &n, msg);
                if (logFn) logFn("VR SMAA pass %d shader failed: %s", pass, msg);
                ok = false;
            }
        }
        if (ok) {
            g_smaa.prog[pass] = g_smaa.program();
            g_smaa.attach(g_smaa.prog[pass], sh[0]);
            g_smaa.attach(g_smaa.prog[pass], sh[1]);
            g_smaa.link(g_smaa.prog[pass]);
            GLint ls = 0;
            g_smaa.programStatus(g_smaa.prog[pass], GL_LINK_STATUS_, &ls);
            ok = (ls != 0);
        }
        for (int k = 0; k < 2; ++k) if (sh[k]) g_smaa.delShader(sh[k]);
        if (!ok) {
            for (int k = 0; k < 3; ++k) {
                if (g_smaa.prog[k]) g_smaa.delProgram(g_smaa.prog[k]);
                g_smaa.prog[k] = 0;
            }
            g_smaa.tried = -1;
            return false;
        }
        g_smaa.metricLoc[pass] = g_smaa.location(g_smaa.prog[pass], "metrics");
        g_smaa.use(g_smaa.prog[pass]);
        g_smaa.u1(g_smaa.location(g_smaa.prog[pass], "image0"), 0);
        g_smaa.u1(g_smaa.location(g_smaa.prog[pass], "image1"), 1);
        g_smaa.u1(g_smaa.location(g_smaa.prog[pass], "image2"), 2);
    }

    g_smaa.genVao(1, &g_smaa.vao);
    g_smaa.genSampler(1, &g_smaa.sampler);
    g_smaa.samplerParam(g_smaa.sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    g_smaa.samplerParam(g_smaa.sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    g_smaa.samplerParam(g_smaa.sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE_);
    g_smaa.samplerParam(g_smaa.sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE_);
    return g_smaa.vao != 0 && g_smaa.sampler != 0;
}

static void SetupTex(GLuint id, GLint internalFmt, int w, int h, GLenum fmt, const void* data) {
    glBindTexture(GL_TEXTURE_2D, id);
    glTexImage2D(GL_TEXTURE_2D, 0, internalFmt, w, h, 0, fmt, GL_UNSIGNED_BYTE, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE_);
}

static bool EnsureTargets(int w, int h, void (*logFn)(const char*, ...)) {
    if (g_smaa.w == w && g_smaa.h == h && g_smaa.fbo[2]) return true;
    GLint maxTex = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTex);
    if (w < 1 || h < 1 || w > maxTex || h > maxTex) return false;

    if (g_smaa.tex[0]) glDeleteTextures(5, g_smaa.tex);
    if (g_smaa.fbo[0]) g_smaa.delFbo(3, g_smaa.fbo);
    std::memset(g_smaa.tex, 0, sizeof(g_smaa.tex));
    std::memset(g_smaa.fbo, 0, sizeof(g_smaa.fbo));
    g_smaa.w = g_smaa.h = 0;

    glGenTextures(5, g_smaa.tex);
    g_smaa.genFbo(3, g_smaa.fbo);
    g_smaa.active(GL_TEXTURE0_);
    for (int k = 0; k < 3; ++k) {
        SetupTex(g_smaa.tex[k], GL_RGBA8_, w, h, GL_RGBA, nullptr);
        g_smaa.bindFbo(GL_FRAMEBUFFER_, g_smaa.fbo[k]);
        g_smaa.attachTex(GL_FRAMEBUFFER_, GL_COLOR_ATTACHMENT0_, GL_TEXTURE_2D, g_smaa.tex[k], 0);
        glDrawBuffer(GL_COLOR_ATTACHMENT0_);
        if (g_smaa.checkFbo(GL_FRAMEBUFFER_) != GL_FRAMEBUFFER_COMPLETE_) return false;
    }
    SetupTex(g_smaa.tex[3], GL_RG8_, AREATEX_WIDTH, AREATEX_HEIGHT,
             GL_RG_, smaa_assets::areaTexBytes);
    SetupTex(g_smaa.tex[4], GL_R8_, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT,
             GL_RED_, smaa_assets::searchTexBytes);

    g_smaa.w = w;
    g_smaa.h = h;
    if (logFn) logFn("VR SMAA 1x HIGH ready: %dx%d per eye", w, h);
    return true;
}

bool Process(GLuint srcTex, GLuint dstFbo, int w, int h, void (*logFn)(const char*, ...)) {
    if (!srcTex || !dstFbo || w < 1 || h < 1) return false;
    if (!InitApi()) return false;

    // Save Core Profile GL state explicitly (no deprecated glPushAttrib).
    GLint prevRead = 0, prevDraw = 0, prevReadBuf = 0, prevDrawBuf = 0;
    GLint prevProg = 0, prevVao = 0, prevActive = 0, prevVp[4] = {};
    GLint prevTex[3] = {}, prevSamp[3] = {};
    GLint prevUnpack = 0, prevAlign = 4, prevRow = 0, prevSkipR = 0, prevSkipP = 0;
    GLfloat prevClear[4] = {};
    GLboolean prevMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};

    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING_, &prevRead);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING_, &prevDraw);
    glGetIntegerv(GL_READ_BUFFER, &prevReadBuf);
    glGetIntegerv(GL_DRAW_BUFFER, &prevDrawBuf);
    glGetIntegerv(GL_CURRENT_PROGRAM_, &prevProg);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING_, &prevVao);
    glGetIntegerv(GL_ACTIVE_TEXTURE_, &prevActive);
    glGetIntegerv(GL_VIEWPORT, prevVp);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BIND_, &prevUnpack);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &prevAlign);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &prevRow);
    glGetIntegerv(GL_UNPACK_SKIP_ROWS, &prevSkipR);
    glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &prevSkipP);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, prevClear);
    glGetBooleanv(GL_COLOR_WRITEMASK, prevMask);

    for (int k = 0; k < 3; ++k) {
        g_smaa.active(GL_TEXTURE0_ + k);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex[k]);
        glGetIntegerv(GL_SAMPLER_BINDING_, &prevSamp[k]);
    }

    const GLenum caps[7] = {
        GL_DEPTH_TEST, GL_CULL_FACE, GL_SCISSOR_TEST, GL_STENCIL_TEST,
        GL_BLEND, GL_FRAMEBUFFER_SRGB_, GL_RASTERIZER_DISCARD_
    };
    GLboolean capWas[7];
    for (int i = 0; i < 7; ++i) {
        capWas[i] = glIsEnabled(caps[i]);
        if (capWas[i]) glDisable(caps[i]);
    }
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    g_smaa.bindBuffer(GL_PIXEL_UNPACK_BUFFER_, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);

    bool ok = EnsurePrograms(logFn) && EnsureTargets(w, h, logFn);
    if (ok) {
        glViewport(0, 0, w, h);
        g_smaa.bindVao(g_smaa.vao);
        for (int pass = 0; pass < 3; ++pass) {
            GLuint binds[3] = {
                pass == 1 ? g_smaa.tex[0] : srcTex,
                pass == 1 ? g_smaa.tex[3] : g_smaa.tex[1],
                g_smaa.tex[4]
            };
            for (int k = 0; k < 3; ++k) {
                g_smaa.active(GL_TEXTURE0_ + k);
                glBindTexture(GL_TEXTURE_2D, binds[k]);
                g_smaa.bindSampler(k, g_smaa.sampler);
            }
            g_smaa.bindFbo(GL_DRAW_FRAMEBUFFER_, g_smaa.fbo[pass]);
            glDrawBuffer(GL_COLOR_ATTACHMENT0_);
            glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            g_smaa.use(g_smaa.prog[pass]);
            g_smaa.u4(g_smaa.metricLoc[pass], 1.0f / (float)w, 1.0f / (float)h, (float)w, (float)h);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        g_smaa.bindFbo(GL_READ_FRAMEBUFFER_, g_smaa.fbo[2]);
        glReadBuffer(GL_COLOR_ATTACHMENT0_);
        g_smaa.bindFbo(GL_DRAW_FRAMEBUFFER_, dstFbo);
        glDrawBuffer(GL_COLOR_ATTACHMENT0_);
        g_smaa.blit(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }

    // Restore GL state cleanly
    g_smaa.bindFbo(GL_READ_FRAMEBUFFER_, (GLuint)prevRead);
    g_smaa.bindFbo(GL_DRAW_FRAMEBUFFER_, (GLuint)prevDraw);
    glReadBuffer((GLenum)prevReadBuf);
    glDrawBuffer((GLenum)prevDrawBuf);
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
    glClearColor(prevClear[0], prevClear[1], prevClear[2], prevClear[3]);
    glColorMask(prevMask[0], prevMask[1], prevMask[2], prevMask[3]);
    g_smaa.use((GLuint)prevProg);
    g_smaa.bindVao((GLuint)prevVao);
    for (int k = 0; k < 3; ++k) {
        g_smaa.active(GL_TEXTURE0_ + k);
        glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex[k]);
        g_smaa.bindSampler(k, (GLuint)prevSamp[k]);
    }
    g_smaa.active((GLenum)prevActive);
    g_smaa.bindBuffer(GL_PIXEL_UNPACK_BUFFER_, (GLuint)prevUnpack);
    glPixelStorei(GL_UNPACK_ALIGNMENT, prevAlign);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, prevRow);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, prevSkipR);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, prevSkipP);
    for (int i = 0; i < 7; ++i) {
        if (capWas[i]) glEnable(caps[i]); else glDisable(caps[i]);
    }
    return ok;
}

} // namespace vrsmaa
