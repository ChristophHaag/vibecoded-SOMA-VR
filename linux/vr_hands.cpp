#include "vr_hands.h"

#include <GL/gl.h>
#include <GL/glx.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace vrhands {

#define GL_ARRAY_BUFFER_       0x8892
#define GL_STATIC_DRAW_        0x88E4
#define GL_VERTEX_SHADER_      0x8B31
#define GL_FRAGMENT_SHADER_    0x8B30
#define GL_COMPILE_STATUS_     0x8B81
#define GL_CURRENT_PROGRAM_    0x8B8D
#define GL_VERTEX_ARRAY_BINDING_ 0x85B5
#define GL_ACTIVE_TEXTURE_     0x84E0
#define GL_TEXTURE0_           0x84C0

typedef GLuint (*PFN_CreateShader)(GLenum);
typedef void   (*PFN_ShaderSource)(GLuint, GLsizei, const char* const*, const GLint*);
typedef void   (*PFN_CompileShader)(GLuint);
typedef void   (*PFN_GetShaderiv)(GLuint, GLenum, GLint*);
typedef GLuint (*PFN_CreateProgram)(void);
typedef void   (*PFN_AttachShader)(GLuint, GLuint);
typedef void   (*PFN_LinkProgram)(GLuint);
typedef void   (*PFN_UseProgram)(GLuint);
typedef void   (*PFN_GenVertexArrays)(GLsizei, GLuint*);
typedef void   (*PFN_BindVertexArray)(GLuint);
typedef void   (*PFN_GenBuffers)(GLsizei, GLuint*);
typedef void   (*PFN_BindBuffer)(GLenum, GLuint);
typedef void   (*PFN_BufferData)(GLenum, ptrdiff_t, const void*, GLenum);
typedef void   (*PFN_VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*);
typedef void   (*PFN_EnableVertexAttribArray)(GLuint);
typedef GLint  (*PFN_GetUniformLocation)(GLuint, const char*);
typedef void   (*PFN_UniformMatrix4fv)(GLint, GLsizei, GLboolean, const GLfloat*);
typedef void   (*PFN_Uniform4f)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
typedef void   (*PFN_Uniform1i)(GLint, GLint);
typedef void   (*PFN_ActiveTexture)(GLenum);
typedef void   (*PFN_CompressedTexImage2D)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void*);

static PFN_CreateShader            p_CreateShader = nullptr;
static PFN_ShaderSource            p_ShaderSource = nullptr;
static PFN_CompileShader           p_CompileShader = nullptr;
static PFN_GetShaderiv             p_GetShaderiv = nullptr;
static PFN_CreateProgram           p_CreateProgram = nullptr;
static PFN_AttachShader            p_AttachShader = nullptr;
static PFN_LinkProgram             p_LinkProgram = nullptr;
static PFN_UseProgram              p_UseProgram = nullptr;
static PFN_GenVertexArrays         p_GenVertexArrays = nullptr;
static PFN_BindVertexArray         p_BindVertexArray = nullptr;
static PFN_GenBuffers              p_GenBuffers = nullptr;
static PFN_BindBuffer              p_BindBuffer = nullptr;
static PFN_BufferData              p_BufferData = nullptr;
static PFN_VertexAttribPointer     p_VertexAttribPointer = nullptr;
static PFN_EnableVertexAttribArray p_EnableVertexAttribArray = nullptr;
static PFN_GetUniformLocation      p_GetUniformLocation = nullptr;
static PFN_UniformMatrix4fv        p_UniformMatrix4fv = nullptr;
static PFN_Uniform4f               p_Uniform4f = nullptr;
static PFN_Uniform1i               p_Uniform1i = nullptr;
static PFN_ActiveTexture           p_ActiveTexture = nullptr;
static PFN_CompressedTexImage2D    p_CompressedTexImage2D = nullptr;

static bool   g_initTried = false;
static bool   g_ready = false;
static GLuint g_prog = 0;
static GLint  g_locMVP = -1, g_locModel = -1, g_locCol = -1, g_locTex = -1, g_locHasTex = -1;
static GLuint g_meshVao[2] = {0, 0}, g_meshVbo[2] = {0, 0};
static int    g_meshVerts[2] = {0, 0};
static GLuint g_cubeVao = 0, g_cubeVbo = 0;
static GLuint g_tex = 0;

static const char* kVS =
    "#version 330 core\n"
    "layout(location=0) in vec3 aPos;\n"
    "layout(location=1) in vec3 aNrm;\n"
    "layout(location=2) in vec2 aUV;\n"
    "uniform mat4 uMVP;\n"
    "uniform mat4 uModel;\n"
    "out vec3 vN;\n"
    "out vec2 vUV;\n"
    "void main() {\n"
    "  vN = mat3(uModel) * aNrm;\n"
    "  vUV = aUV;\n"
    "  gl_Position = uMVP * vec4(aPos, 1.0);\n"
    "}\n";

static const char* kFS =
    "#version 330 core\n"
    "in vec3 vN;\n"
    "in vec2 vUV;\n"
    "uniform vec4 uCol;\n"
    "uniform sampler2D uTex;\n"
    "uniform int uHasTex;\n"
    "out vec4 oFrag;\n"
    "void main() {\n"
    "  vec3 n = normalize(vN);\n"
    "  if (!gl_FrontFacing) n = -n;\n"
    "  float d = max(dot(n, normalize(vec3(0.4, 0.8, 0.3))), 0.0);\n"
    "  vec3 base = (uHasTex != 0) ? texture(uTex, vUV).rgb : uCol.rgb;\n"
    "  oFrag = vec4(base * (0.35 + 0.65 * d), uCol.a);\n"
    "}\n";

static void Mul4x4CM(const float* A, const float* B, float* C) {
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) s += A[k * 4 + r] * B[c * 4 + k];
            C[c * 4 + r] = s;
        }
    }
}

static void Transpose4x4(const float* rm, float* cm) {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            cm[c * 4 + r] = rm[r * 4 + c];
}

static bool LoadHandTex(const char* path, void (*logFn)(const char*, ...)) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    uint32_t hdr[5] = {};
    if (fread(hdr, 4, 5, f) != 5 || hdr[0] != 0x48545831u) {
        fclose(f);
        return false;
    }
    uint32_t w = hdr[1], h = hdr[2], fmt = hdr[3], bytes = hdr[4];
    void* data = std::malloc(bytes);
    if (!data || fread(data, 1, bytes, f) != bytes) {
        std::free(data);
        fclose(f);
        return false;
    }
    fclose(f);
    if (!p_CompressedTexImage2D) {
        std::free(data);
        return false;
    }
    glGenTextures(1, &g_tex);
    glBindTexture(GL_TEXTURE_2D, g_tex);
    p_CompressedTexImage2D(GL_TEXTURE_2D, 0, (GLenum)fmt, (GLsizei)w, (GLsizei)h, 0, (GLsizei)bytes, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glBindTexture(GL_TEXTURE_2D, 0);
    std::free(data);
    if (logFn) logFn("VR hands: loaded texture %s (%ux%u)", path, w, h);
    return true;
}

static bool LoadHandBin(int idx, const char* path, void (*logFn)(const char*, ...)) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    uint32_t magic = 0, nverts = 0;
    if (fread(&magic, 4, 1, f) != 1 || fread(&nverts, 4, 1, f) != 1 || magic != 0x484E4432u) {
        fclose(f);
        return false;
    }
    size_t bytes = (size_t)nverts * 8 * sizeof(float);
    float* data = (float*)std::malloc(bytes);
    if (!data || fread(data, 1, bytes, f) != bytes) {
        std::free(data);
        fclose(f);
        return false;
    }
    fclose(f);

    p_GenVertexArrays(1, &g_meshVao[idx]);
    p_BindVertexArray(g_meshVao[idx]);
    p_GenBuffers(1, &g_meshVbo[idx]);
    p_BindBuffer(GL_ARRAY_BUFFER_, g_meshVbo[idx]);
    p_BufferData(GL_ARRAY_BUFFER_, (ptrdiff_t)bytes, data, GL_STATIC_DRAW_);
    const GLsizei stride = 8 * sizeof(float);
    p_VertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, (const void*)0);
    p_EnableVertexAttribArray(0);
    p_VertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, (const void*)(3 * sizeof(float)));
    p_EnableVertexAttribArray(1);
    p_VertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride, (const void*)(6 * sizeof(float)));
    p_EnableVertexAttribArray(2);
    p_BindVertexArray(0);
    std::free(data);

    g_meshVerts[idx] = (int)nverts;
    if (logFn) logFn("VR hands: loaded mesh %s (%u verts)", path, nverts);
    return true;
}

static bool InitGL(void (*logFn)(const char*, ...)) {
    if (g_initTried) return g_ready;
    g_initTried = true;

    auto gpa = [](const char* n) -> void* {
        return (void*)glXGetProcAddressARB((const GLubyte*)n);
    };
    #define R(v, n) v = (decltype(v))gpa(n); if (!v) { if (logFn) logFn("VR hands: missing %s", n); return false; }
    R(p_CreateShader, "glCreateShader")
    R(p_ShaderSource, "glShaderSource")
    R(p_CompileShader, "glCompileShader")
    R(p_GetShaderiv, "glGetShaderiv")
    R(p_CreateProgram, "glCreateProgram")
    R(p_AttachShader, "glAttachShader")
    R(p_LinkProgram, "glLinkProgram")
    R(p_UseProgram, "glUseProgram")
    R(p_GenVertexArrays, "glGenVertexArrays")
    R(p_BindVertexArray, "glBindVertexArray")
    R(p_GenBuffers, "glGenBuffers")
    R(p_BindBuffer, "glBindBuffer")
    R(p_BufferData, "glBufferData")
    R(p_VertexAttribPointer, "glVertexAttribPointer")
    R(p_EnableVertexAttribArray, "glEnableVertexAttribArray")
    R(p_GetUniformLocation, "glGetUniformLocation")
    R(p_UniformMatrix4fv, "glUniformMatrix4fv")
    R(p_Uniform4f, "glUniform4f")
    R(p_Uniform1i, "glUniform1i")
    R(p_ActiveTexture, "glActiveTexture")
    #undef R
    p_CompressedTexImage2D = (PFN_CompressedTexImage2D)gpa("glCompressedTexImage2D");

    GLuint vs = p_CreateShader(GL_VERTEX_SHADER_);
    p_ShaderSource(vs, 1, &kVS, nullptr);
    p_CompileShader(vs);
    GLint ok = 0;
    p_GetShaderiv(vs, GL_COMPILE_STATUS_, &ok);
    if (!ok) { if (logFn) logFn("VR hands: VS compile failed"); return false; }

    GLuint fs = p_CreateShader(GL_FRAGMENT_SHADER_);
    p_ShaderSource(fs, 1, &kFS, nullptr);
    p_CompileShader(fs);
    p_GetShaderiv(fs, GL_COMPILE_STATUS_, &ok);
    if (!ok) { if (logFn) logFn("VR hands: FS compile failed"); return false; }

    g_prog = p_CreateProgram();
    p_AttachShader(g_prog, vs);
    p_AttachShader(g_prog, fs);
    p_LinkProgram(g_prog);
    g_locMVP    = p_GetUniformLocation(g_prog, "uMVP");
    g_locModel  = p_GetUniformLocation(g_prog, "uModel");
    g_locCol    = p_GetUniformLocation(g_prog, "uCol");
    g_locTex    = p_GetUniformLocation(g_prog, "uTex");
    g_locHasTex = p_GetUniformLocation(g_prog, "uHasTex");

    // Fallback controller cube (pos + normal)
    const float h = 0.045f;
    const float cube[] = {
        -h,-h,-h, 0,0,-1,  h,-h,-h, 0,0,-1,  h, h,-h, 0,0,-1,
        -h,-h,-h, 0,0,-1,  h, h,-h, 0,0,-1, -h, h,-h, 0,0,-1,
        -h,-h, h, 0,0, 1,  h, h, h, 0,0, 1,  h,-h, h, 0,0, 1,
        -h,-h, h, 0,0, 1, -h, h, h, 0,0, 1,  h, h, h, 0,0, 1,
        -h,-h,-h,-1,0, 0, -h, h, h,-1,0, 0, -h,-h, h,-1,0, 0,
        -h,-h,-h,-1,0, 0, -h, h,-h,-1,0, 0, -h, h, h,-1,0, 0,
         h,-h,-h, 1,0, 0,  h,-h, h, 1,0, 0,  h, h, h, 1,0, 0,
         h,-h,-h, 1,0, 0,  h, h, h, 1,0, 0,  h, h,-h, 1,0, 0,
        -h,-h,-h, 0,-1,0, -h,-h, h, 0,-1,0,  h,-h, h, 0,-1,0,
        -h,-h,-h, 0,-1,0,  h,-h, h, 0,-1,0,  h,-h,-h, 0,-1,0,
        -h, h,-h, 0, 1,0,  h, h, h, 0, 1,0, -h, h, h, 0, 1,0,
        -h, h,-h, 0, 1,0,  h, h,-h, 0, 1,0,  h, h, h, 0, 1,0,
    };
    p_GenVertexArrays(1, &g_cubeVao);
    p_BindVertexArray(g_cubeVao);
    p_GenBuffers(1, &g_cubeVbo);
    p_BindBuffer(GL_ARRAY_BUFFER_, g_cubeVbo);
    p_BufferData(GL_ARRAY_BUFFER_, sizeof(cube), cube, GL_STATIC_DRAW_);
    p_VertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (const void*)0);
    p_EnableVertexAttribArray(0);
    p_VertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (const void*)(3 * sizeof(float)));
    p_EnableVertexAttribArray(1);
    p_BindVertexArray(0);

    const char* assetDir = getenv("HPL3VR_ASSETS_DIR");
    if (!assetDir || !assetDir[0]) assetDir = ".";
    char pL[512], pR[512], pT[512];
    std::snprintf(pL, sizeof(pL), "%s/hand_left.bin", assetDir);
    std::snprintf(pR, sizeof(pR), "%s/hand_right.bin", assetDir);
    std::snprintf(pT, sizeof(pT), "%s/hand_skin.tex", assetDir);

    LoadHandBin(0, pL, logFn);
    LoadHandBin(1, pR, logFn);
    LoadHandTex(pT, logFn);

    g_ready = true;
    if (logFn) logFn("VR hands: renderer ready (L=%d R=%d tex=%u)", g_meshVerts[0], g_meshVerts[1], g_tex);
    return true;
}

static void QuatToMat4CM(const XrQuaternionf& q, float* m) {
    float x = q.x, y = q.y, z = q.z, w = q.w;
    float xx = x*x, yy = y*y, zz = z*z;
    float xy = x*y, xz = x*z, yz = y*z;
    float wx = w*x, wy = w*y, wz = w*z;
    // Column-major 4x4
    m[0] = 1 - 2*(yy + zz); m[4] = 2*(xy - wz);     m[8]  = 2*(xz + wy);     m[12] = 0;
    m[1] = 2*(xy + wz);     m[5] = 1 - 2*(xx + zz); m[9]  = 2*(yz - wx);     m[13] = 0;
    m[2] = 2*(xz - wy);     m[6] = 2*(yz + wx);     m[10] = 1 - 2*(xx + yy); m[14] = 0;
    m[3] = 0;               m[7] = 0;               m[11] = 0;               m[15] = 1;
}

static void EulerToMat4CM(float rx, float ry, float rz, float* out) {
    float cx = std::cos(rx), sx = std::sin(rx);
    float cy = std::cos(ry), sy = std::sin(ry);
    float cz = std::cos(rz), sz = std::sin(rz);
    float Rx[16] = {1,0,0,0, 0,cx,sx,0, 0,-sx,cx,0, 0,0,0,1};
    float Ry[16] = {cy,0,-sy,0, 0,1,0,0, sy,0,cy,0, 0,0,0,1};
    float Rz[16] = {cz,sz,0,0, -sz,cz,0,0, 0,0,1,0, 0,0,0,1};
    float R1[16];
    Mul4x4CM(Rz, Ry, R1);
    Mul4x4CM(R1, Rx, out);
}

void Draw(const float* viewRowMajor, const float* projRowMajor,
          const float camBasePos[3], float playerYaw,
          const float xrOrigin[3], float worldScale,
          const bool handValid[2], const XrPosef handPose[2],
          void (*logFn)(const char*, ...)) {
    if (!viewRowMajor || !projRowMajor) return;
    if (!handValid[0] && !handValid[1]) return;
    if (!InitGL(logFn)) return;

    float V[16], P[16], VP[16];
    Transpose4x4(viewRowMajor, V);
    Transpose4x4(projRowMajor, P);
    Mul4x4CM(P, V, VP);

    // Save GL state cleanly
    GLint prevProg = 0, prevVao = 0, prevActiveTex = GL_TEXTURE0_, prevTex = 0;
    GLint prevCullMode = GL_BACK, prevFrontFace = GL_CCW;
    GLboolean prevDepth = glIsEnabled(GL_DEPTH_TEST);
    GLboolean prevCull  = glIsEnabled(GL_CULL_FACE);
    GLboolean prevBlend = glIsEnabled(GL_BLEND);
    GLboolean prevDepthMask = GL_TRUE;
    glGetIntegerv(GL_CURRENT_PROGRAM_, &prevProg);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING_, &prevVao);
    glGetIntegerv(GL_ACTIVE_TEXTURE_, &prevActiveTex);
    glGetIntegerv(GL_CULL_FACE_MODE, &prevCullMode);
    glGetIntegerv(GL_FRONT_FACE, &prevFrontFace);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &prevDepthMask);

    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    glFrontFace(GL_CCW);
    glDisable(GL_BLEND);

    p_UseProgram(g_prog);
    if (g_tex != 0) {
        p_ActiveTexture(GL_TEXTURE0_);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
        glBindTexture(GL_TEXTURE_2D, g_tex);
        p_Uniform1i(g_locTex, 0);
    }

    // Player base yaw rotation matrix (XR LOCAL -> SOMA world)
    const float cy = std::cos(playerYaw), sy = std::sin(playerYaw);
    float RyPlayer[16] = {
         cy, 0, -sy, 0,
          0, 1,   0, 0,
         sy, 0,  cy, 0,
          0, 0,   0, 1
    };

    // Authored hand mesh -> controller grip frame rotation (from legacy/session5)
    static const float kHandRot[2][3] = {
        { 1.5708f, 0.0f, -1.5708f }, // left
        { 1.5708f, 0.0f,  1.5708f }, // right
    };

    for (int i = 0; i < 2; ++i) {
        if (!handValid[i]) continue;

        float dx = (handPose[i].position.x - xrOrigin[0]) * worldScale;
        float dy = (handPose[i].position.y - xrOrigin[1]) * worldScale;
        float dz = (handPose[i].position.z - xrOrigin[2]) * worldScale;
        float wx = camBasePos[0] + (cy * dx + sy * dz);
        float wy = camBasePos[1] + dy;
        float wz = camBasePos[2] + (-sy * dx + cy * dz);

        float Rhand[16], Rworld[16], Rmesh[16], M[16];
        QuatToMat4CM(handPose[i].orientation, Rhand);
        Mul4x4CM(RyPlayer, Rhand, Rworld);

        if (g_meshVerts[i] > 0) {
            EulerToMat4CM(kHandRot[i][0], kHandRot[i][1], kHandRot[i][2], Rmesh);
            Mul4x4CM(Rworld, Rmesh, M);
        } else {
            std::memcpy(M, Rworld, sizeof(M));
        }
        M[12] = wx;
        M[13] = wy;
        M[14] = wz;
        M[15] = 1.0f;

        float mvp[16];
        Mul4x4CM(VP, M, mvp);
        p_UniformMatrix4fv(g_locModel, 1, GL_FALSE, M);
        p_UniformMatrix4fv(g_locMVP, 1, GL_FALSE, mvp);

        if (g_meshVerts[i] > 0) {
            p_Uniform4f(g_locCol, 0.85f, 0.68f, 0.58f, 1.0f);
            p_Uniform1i(g_locHasTex, g_tex != 0 ? 1 : 0);
            p_BindVertexArray(g_meshVao[i]);
            glDrawArrays(GL_TRIANGLES, 0, g_meshVerts[i]);
        } else {
            p_Uniform4f(g_locCol, i == 0 ? 0.9f : 0.2f, 0.45f, i == 0 ? 0.2f : 0.9f, 1.0f);
            p_Uniform1i(g_locHasTex, 0);
            p_BindVertexArray(g_cubeVao);
            glDrawArrays(GL_TRIANGLES, 0, 36);
        }
    }

    // Restore GL state
    if (g_tex != 0) {
        p_ActiveTexture(GL_TEXTURE0_);
        glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex);
    }
    p_ActiveTexture((GLenum)prevActiveTex);
    p_BindVertexArray((GLuint)prevVao);
    p_UseProgram((GLuint)prevProg);
    if (!prevDepth) glDisable(GL_DEPTH_TEST);
    if (!prevCull)  glDisable(GL_CULL_FACE);
    if (prevBlend)  glEnable(GL_BLEND);
    glDepthMask(prevDepthMask);
    glCullFace((GLenum)prevCullMode);
    glFrontFace((GLenum)prevFrontFace);
}

} // namespace vrhands
