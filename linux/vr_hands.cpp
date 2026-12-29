#include "vr_hands.h"

#include <GL/gl.h>
#include <GL/glx.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace vrhands {

#define GL_ARRAY_BUFFER_              0x8892
#define GL_STATIC_DRAW_               0x88E4
#define GL_DYNAMIC_DRAW_              0x88E8
#define GL_VERTEX_SHADER_             0x8B31
#define GL_FRAGMENT_SHADER_           0x8B30
#define GL_COMPILE_STATUS_            0x8B81
#define GL_CURRENT_PROGRAM_           0x8B8D
#define GL_VERTEX_ARRAY_BINDING_      0x85B5
#define GL_ACTIVE_TEXTURE_            0x84E0
#define GL_TEXTURE0_                  0x84C0
#define GL_TEXTURE_MAX_LEVEL_         0x813D
#define GL_COMPRESSED_RGBA_S3TC_DXT1_ 0x83F1
#define GL_COMPRESSED_RGBA_S3TC_DXT3_ 0x83F2
#define GL_COMPRESSED_RGBA_S3TC_DXT5_ 0x83F3

static constexpr int kMaxBones = 32;

typedef GLuint (*PFN_CreateShader)(GLenum);
typedef void   (*PFN_ShaderSource)(GLuint, GLsizei, const char* const*, const GLint*);
typedef void   (*PFN_CompileShader)(GLuint);
typedef void   (*PFN_GetShaderiv)(GLuint, GLenum, GLint*);
typedef GLuint (*PFN_CreateProgram)(void);
typedef void   (*PFN_AttachShader)(GLuint, GLuint);
typedef void   (*PFN_LinkProgram)(GLuint);
typedef void   (*PFN_UseProgram)(GLuint);
typedef void   (*PFN_GenVertexArrays)(GLsizei, GLuint*);
typedef void   (*PFN_DeleteVertexArrays)(GLsizei, const GLuint*);
typedef void   (*PFN_BindVertexArray)(GLuint);
typedef void   (*PFN_GenBuffers)(GLsizei, GLuint*);
typedef void   (*PFN_DeleteBuffers)(GLsizei, const GLuint*);
typedef void   (*PFN_BindBuffer)(GLenum, GLuint);
typedef void   (*PFN_BufferData)(GLenum, ptrdiff_t, const void*, GLenum);
typedef void   (*PFN_BufferSubData)(GLenum, ptrdiff_t, ptrdiff_t, const void*);
typedef void   (*PFN_VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*);
typedef void   (*PFN_EnableVertexAttribArray)(GLuint);
typedef GLint  (*PFN_GetUniformLocation)(GLuint, const char*);
typedef void   (*PFN_UniformMatrix4fv)(GLint, GLsizei, GLboolean, const GLfloat*);
typedef void   (*PFN_Uniform1f)(GLint, GLfloat);
typedef void   (*PFN_Uniform3f)(GLint, GLfloat, GLfloat, GLfloat);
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
static PFN_DeleteVertexArrays      p_DeleteVertexArrays = nullptr;
static PFN_BindVertexArray         p_BindVertexArray = nullptr;
static PFN_GenBuffers              p_GenBuffers = nullptr;
static PFN_DeleteBuffers           p_DeleteBuffers = nullptr;
static PFN_BindBuffer              p_BindBuffer = nullptr;
static PFN_BufferData              p_BufferData = nullptr;
static PFN_BufferSubData           p_BufferSubData = nullptr;
static PFN_VertexAttribPointer     p_VertexAttribPointer = nullptr;
static PFN_EnableVertexAttribArray p_EnableVertexAttribArray = nullptr;
static PFN_GetUniformLocation      p_GetUniformLocation = nullptr;
static PFN_UniformMatrix4fv        p_UniformMatrix4fv = nullptr;
static PFN_Uniform1f               p_Uniform1f = nullptr;
static PFN_Uniform3f               p_Uniform3f = nullptr;
static PFN_Uniform4f               p_Uniform4f = nullptr;
static PFN_Uniform1i               p_Uniform1i = nullptr;
static PFN_ActiveTexture           p_ActiveTexture = nullptr;
static PFN_CompressedTexImage2D    p_CompressedTexImage2D = nullptr;

struct HandJoint {
    int   parent = -1;
    int   flags  = 0;
    int   finger = -1;
    int   depth  = -1;
    float bendAxis[3]  = {0, 0, 1};
    float localAxis[3] = {0, 0, 1};
    float local[16]    = {};
    float invBind[16]  = {};
};

struct HandSkin {
    int       jointCount = 0;
    HandJoint joints[kMaxBones];
    float     pivot[3] = {0, 0, 0};
    bool      valid = false;
};

struct HandCalibration {
    float rotRad[2][3] = {
        { 1.1868239f, -0.6108652f, -1.5707999f },
        { 1.5707999f,  0.7853981f,  1.5707999f },
    };
    float bendDeltaDeg[2][5][4] = {};
    float axisDelta[2][5][4][3] = {};
    bool  loaded = false;
};

static bool            g_initTried = false;
static bool            g_ready = false;
static GLuint          g_prog = 0;
static GLint           g_locMVP = -1, g_locModel = -1, g_locCol = -1;
static GLint           g_locTex = -1, g_locHasTex = -1;
static GLint           g_locBones = -1, g_locPivot = -1, g_locSkinned = -1, g_locUnlit = -1, g_locLight = -1;
static GLuint          g_meshVao[2] = {0, 0}, g_meshVbo[2] = {0, 0};
static int             g_meshVerts[2] = {0, 0};
static HandSkin        g_skin[2];
static HandCalibration g_cal;
static float           g_smoothCurl[2][5] = {};
static GLuint          g_cubeVao = 0, g_cubeVbo = 0;
static GLuint          g_rayVao = 0, g_rayVbo = 0;
static GLuint          g_tex[2] = {0, 0};
static std::atomic<int> g_wantFamily{(int)HandFamily::Human};
static int              g_loadedFamily = -1;

void SetHandFamily(HandFamily family) {
    g_wantFamily.store((int)family, std::memory_order_release);
}

static const char* kVS =
    "#version 330 core\n"
    "layout(location=0) in vec3 aPos;\n"
    "layout(location=1) in vec3 aNrm;\n"
    "layout(location=2) in vec2 aUV;\n"
    "layout(location=3) in vec4 aJoints;\n"
    "layout(location=4) in vec4 aWeights;\n"
    "uniform mat4 uMVP;\n"
    "uniform mat4 uModel;\n"
    "uniform mat4 uBones[32];\n"
    "uniform vec3 uPivot;\n"
    "uniform int  uSkinned;\n"
    "out vec3 vN;\n"
    "out vec2 vUV;\n"
    "void main() {\n"
    "  vec3 p = aPos;\n"
    "  vec3 n = aNrm;\n"
    "  if (uSkinned != 0) {\n"
    "    vec3 sp = vec3(0.0);\n"
    "    vec3 sn = vec3(0.0);\n"
    "    for (int i = 0; i < 4; ++i) {\n"
    "      float w = aWeights[i];\n"
    "      if (w <= 0.0) continue;\n"
    "      int j = clamp(int(aJoints[i] + 0.5), 0, 31);\n"
    "      mat4 B = uBones[j];\n"
    "      sp += w * (B * vec4(aPos, 1.0)).xyz;\n"
    "      sn += w * (mat3(B) * aNrm);\n"
    "    }\n"
    "    p = (sp - uPivot) * 0.01;\n"
    "    float nl = length(sn);\n"
    "    n = (nl > 1e-5) ? (sn / nl) : aNrm;\n"
    "  }\n"
    "  vN = mat3(uModel) * n;\n"
    "  vUV = aUV;\n"
    "  gl_Position = uMVP * vec4(p, 1.0);\n"
    "}\n";

static const char* kFS =
    "#version 330 core\n"
    "in vec3 vN;\n"
    "in vec2 vUV;\n"
    "uniform vec4 uCol;\n"
    "uniform sampler2D uTex;\n"
    "uniform int uHasTex;\n"
    "uniform int uUnlit;\n"
    "uniform float uLight;\n"
    "out vec4 oFrag;\n"
    "void main() {\n"
    "  if (uUnlit != 0) {\n"
    "    oFrag = uCol;\n"
    "    return;\n"
    "  }\n"
    "  vec3 n = normalize(vN);\n"
    "  if (!gl_FrontFacing) n = -n;\n"
    "  float d1 = max(dot(n, normalize(vec3(0.4, 0.85, 0.35))), 0.0);\n"
    "  float d2 = max(dot(n, normalize(vec3(-0.5, 0.3, -0.6))), 0.0);\n"
    "  vec3 base = (uHasTex != 0) ? texture(uTex, vUV).rgb : uCol.rgb;\n"
    "  float lit = (0.28 + 0.58 * d1 + 0.18 * d2) * uLight;\n"
    "  oFrag = vec4(base * lit, uCol.a);\n"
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

static void Identity4x4(float* m) {
    std::memset(m, 0, 16 * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void Cross3(const float a[3], const float b[3], float o[3]) {
    o[0] = a[1]*b[2] - a[2]*b[1];
    o[1] = a[2]*b[0] - a[0]*b[2];
    o[2] = a[0]*b[1] - a[1]*b[0];
}

static float Dot3(const float a[3], const float b[3]) {
    return a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
}

static void Unit3(float v[3]) {
    float l = std::sqrt(Dot3(v, v));
    if (l > 1e-7f) { v[0] /= l; v[1] /= l; v[2] /= l; }
    else           { v[0] = 0.0f; v[1] = 0.0f; v[2] = 1.0f; }
}

static void AxisAngleCM(const float ax[3], float rad, float* R) {
    float u[3] = { ax[0], ax[1], ax[2] };
    Unit3(u);
    float c = std::cos(rad), s = std::sin(rad), t = 1.0f - c;
    float x = u[0], y = u[1], z = u[2];
    R[0] = t*x*x + c;   R[4] = t*x*y - s*z; R[8]  = t*x*z + s*y; R[12] = 0.0f;
    R[1] = t*x*y + s*z; R[5] = t*y*y + c;   R[9]  = t*y*z - s*x; R[13] = 0.0f;
    R[2] = t*x*z - s*y; R[6] = t*y*z + s*x; R[10] = t*z*z + c;   R[14] = 0.0f;
    R[3] = 0.0f;        R[7] = 0.0f;        R[11] = 0.0f;        R[15] = 1.0f;
}

static void QuatToMat4CM(const XrQuaternionf& q, float* m) {
    float x = q.x, y = q.y, z = q.z, w = q.w;
    float xx = x*x, yy = y*y, zz = z*z;
    float xy = x*y, xz = x*z, yz = y*z;
    float wx = w*x, wy = w*y, wz = w*z;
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

static void LoadCalibrationIni(const char* path, void (*logFn)(const char*, ...)) {
    FILE* f = fopen(path, "r");
    if (!f) return;

    static const char* kSide[2] = { "left.", "right." };
    static const char* kFing[5] = { "thumb.", "index.", "middle.", "ring.", "pinky." };

    char line[256];
    int parsed = 0;
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        char* eq = std::strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        float val = std::strtof(eq + 1, nullptr);
        if (!std::isfinite(val)) continue;

        for (int h = 0; h < 2; ++h) {
            size_t sl = std::strlen(kSide[h]);
            if (std::strncmp(line, kSide[h], sl) != 0) continue;
            const char* rest = line + sl;
            if (std::strcmp(rest, "rx_rad") == 0) { g_cal.rotRad[h][0] = val; ++parsed; break; }
            if (std::strcmp(rest, "ry_rad") == 0) { g_cal.rotRad[h][1] = val; ++parsed; break; }
            if (std::strcmp(rest, "rz_rad") == 0) { g_cal.rotRad[h][2] = val; ++parsed; break; }

            for (int fi = 0; fi < 5; ++fi) {
                size_t fl = std::strlen(kFing[fi]);
                if (std::strncmp(rest, kFing[fi], fl) != 0) continue;
                const char* r2 = rest + fl;
                if (r2[0] < '0' || r2[0] > '3' || r2[1] != '.') break;
                int d = r2[0] - '0';
                const char* key = r2 + 2;
                if (std::strcmp(key, "bend_delta_deg") == 0) { g_cal.bendDeltaDeg[h][fi][d] = val; ++parsed; }
                else if (std::strcmp(key, "axis_dx") == 0)   { g_cal.axisDelta[h][fi][d][0] = val; ++parsed; }
                else if (std::strcmp(key, "axis_dy") == 0)   { g_cal.axisDelta[h][fi][d][1] = val; ++parsed; }
                else if (std::strcmp(key, "axis_dz") == 0)   { g_cal.axisDelta[h][fi][d][2] = val; ++parsed; }
                break;
            }
            break;
        }
    }
    fclose(f);
    g_cal.loaded = parsed > 0;
    if (logFn) {
        logFn("VR hands: loaded calibration %s (%d keys, L=(%.2f,%.2f,%.2f) R=(%.2f,%.2f,%.2f))",
              path, parsed,
              g_cal.rotRad[0][0], g_cal.rotRad[0][1], g_cal.rotRad[0][2],
              g_cal.rotRad[1][0], g_cal.rotRad[1][1], g_cal.rotRad[1][2]);
    }
}

static bool LoadDDS(const char* path, GLuint& outTex, void (*logFn)(const char*, ...)) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long total = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (total < 128) { fclose(f); return false; }

    unsigned char* buf = (unsigned char*)std::malloc((size_t)total);
    if (!buf || (long)fread(buf, 1, (size_t)total, f) != total) {
        std::free(buf);
        fclose(f);
        return false;
    }
    fclose(f);

    if (std::memcmp(buf, "DDS ", 4) != 0 || !p_CompressedTexImage2D) {
        std::free(buf);
        return false;
    }

    uint32_t h = 0, w = 0, mips = 0;
    std::memcpy(&h,    buf + 12, 4);
    std::memcpy(&w,    buf + 16, 4);
    std::memcpy(&mips, buf + 28, 4);
    if (mips == 0) mips = 1;

    char fourcc[5] = {};
    std::memcpy(fourcc, buf + 84, 4);
    GLenum fmt = 0;
    uint32_t blockBytes = 16;
    if      (std::memcmp(fourcc, "DXT1", 4) == 0) { fmt = GL_COMPRESSED_RGBA_S3TC_DXT1_; blockBytes = 8; }
    else if (std::memcmp(fourcc, "DXT3", 4) == 0) { fmt = GL_COMPRESSED_RGBA_S3TC_DXT3_; }
    else if (std::memcmp(fourcc, "DXT5", 4) == 0) { fmt = GL_COMPRESSED_RGBA_S3TC_DXT5_; }
    else {
        std::free(buf);
        return false;
    }

    glGenTextures(1, &outTex);
    glBindTexture(GL_TEXTURE_2D, outTex);
    uint32_t off = 128, lw = w, lh = h, uploaded = 0;
    for (uint32_t i = 0; i < mips; ++i) {
        uint32_t sz = ((lw + 3) / 4) * ((lh + 3) / 4) * blockBytes;
        if (off + sz > (uint32_t)total) break;
        p_CompressedTexImage2D(GL_TEXTURE_2D, (GLint)i, fmt, (GLsizei)lw, (GLsizei)lh,
                               0, (GLsizei)sz, buf + off);
        off += sz;
        ++uploaded;
        if (lw > 1) lw /= 2;
        if (lh > 1) lh /= 2;
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                    uploaded > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL_, (GLint)(uploaded > 0 ? uploaded - 1 : 0));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glBindTexture(GL_TEXTURE_2D, 0);
    std::free(buf);

    if (logFn) logFn("VR hands: loaded DDS %s (%ux%u %s, %u mips)", path, w, h, fourcc, uploaded);
    return uploaded > 0;
}

static bool LoadHandTex(const char* path, GLuint& outTex, void (*logFn)(const char*, ...)) {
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
    glGenTextures(1, &outTex);
    glBindTexture(GL_TEXTURE_2D, outTex);
    p_CompressedTexImage2D(GL_TEXTURE_2D, 0, (GLenum)fmt, (GLsizei)w, (GLsizei)h, 0, (GLsizei)bytes, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glBindTexture(GL_TEXTURE_2D, 0);
    std::free(data);
    if (logFn) logFn("VR hands: loaded fallback HTX1 %s (%ux%u)", path, w, h);
    return true;
}

static bool LoadHandSkin(int idx, const char* path, void (*logFn)(const char*, ...)) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    uint32_t magic = 0, nverts = 0, njoints = 0;
    if (fread(&magic, 4, 1, f) != 1 || fread(&nverts, 4, 1, f) != 1 ||
        fread(&njoints, 4, 1, f) != 1 || magic != 0x484E4435u || njoints > (uint32_t)kMaxBones) {
        fclose(f);
        return false;
    }

    HandSkin& hs = g_skin[idx];
    hs = {};
    hs.jointCount = (int)njoints;
    if (fread(hs.pivot, 4, 3, f) != 3) { fclose(f); return false; }

    size_t vbytes = (size_t)nverts * 16 * sizeof(float);
    float* vdata = (float*)std::malloc(vbytes);
    if (!vdata || fread(vdata, 1, vbytes, f) != vbytes) {
        std::free(vdata);
        fclose(f);
        return false;
    }

    for (uint32_t j = 0; j < njoints; ++j) {
        int32_t par = -1, flg = 0;
        float ax[3] = {}, locRM[16] = {}, invRM[16] = {};
        if (fread(&par, 4, 1, f) != 1 || fread(&flg, 4, 1, f) != 1 ||
            fread(ax, 4, 3, f) != 3 || fread(locRM, 4, 16, f) != 16 ||
            fread(invRM, 4, 16, f) != 16) {
            std::free(vdata);
            fclose(f);
            return false;
        }
        hs.joints[j].parent = par;
        hs.joints[j].flags  = flg;
        hs.joints[j].finger = (flg & 1) ? ((flg >> 4) & 0xF) : -1;
        std::memcpy(hs.joints[j].bendAxis, ax, sizeof(ax));
        Transpose4x4(locRM, hs.joints[j].local);
        Transpose4x4(invRM, hs.joints[j].invBind);
    }
    fclose(f);

    float bindW[kMaxBones][16];
    float roots[5][3] = {};
    bool  hasRoot[5] = {};
    for (int i = 0; i < hs.jointCount; ++i) {
        int p = hs.joints[i].parent;
        if (p < 0) std::memcpy(bindW[i], hs.joints[i].local, sizeof(bindW[i]));
        else       Mul4x4CM(bindW[p], hs.joints[i].local, bindW[i]);

        if (hs.joints[i].finger >= 0 && hs.joints[i].finger < 5) {
            if (p >= 0 && hs.joints[p].finger == hs.joints[i].finger)
                hs.joints[i].depth = hs.joints[p].depth + 1;
            else
                hs.joints[i].depth = 0;
            if (hs.joints[i].depth == 0) {
                roots[hs.joints[i].finger][0] = bindW[i][12];
                roots[hs.joints[i].finger][1] = bindW[i][13];
                roots[hs.joints[i].finger][2] = bindW[i][14];
                hasRoot[hs.joints[i].finger] = true;
            }
        }
    }

    float palmN[3] = {0.0f, 1.0f, 0.0f};
    if (hasRoot[1] && hasRoot[2] && hasRoot[4]) {
        float e1[3] = { roots[4][0] - roots[1][0], roots[4][1] - roots[1][1], roots[4][2] - roots[1][2] };
        float e2[3] = { roots[2][0] - hs.pivot[0], roots[2][1] - hs.pivot[1], roots[2][2] - hs.pivot[2] };
        Cross3(e1, e2, palmN);
        Unit3(palmN);
    }

    for (int i = 0; i < hs.jointCount; ++i) {
        if (hs.joints[i].finger < 0) {
            hs.joints[i].localAxis[0] = 0.0f;
            hs.joints[i].localAxis[1] = 0.0f;
            hs.joints[i].localAxis[2] = 1.0f;
            continue;
        }
        int child = -1;
        for (int q = 0; q < hs.jointCount; ++q) {
            if (hs.joints[q].parent == i && hs.joints[q].finger == hs.joints[i].finger) {
                child = q;
                break;
            }
        }
        float dir[3];
        if (child >= 0) {
            dir[0] = bindW[child][12] - bindW[i][12];
            dir[1] = bindW[child][13] - bindW[i][13];
            dir[2] = bindW[child][14] - bindW[i][14];
        } else if (hs.joints[i].parent >= 0) {
            int p = hs.joints[i].parent;
            dir[0] = bindW[i][12] - bindW[p][12];
            dir[1] = bindW[i][13] - bindW[p][13];
            dir[2] = bindW[i][14] - bindW[p][14];
        } else {
            dir[0] = 0.0f; dir[1] = 1.0f; dir[2] = 0.0f;
        }
        float axW[3];
        Cross3(dir, palmN, axW);
        Unit3(axW);
        float ref[3] = { hs.joints[i].bendAxis[0], hs.joints[i].bendAxis[1], hs.joints[i].bendAxis[2] };
        Unit3(ref);
        if (Dot3(axW, ref) < 0.0f) { axW[0] = -axW[0]; axW[1] = -axW[1]; axW[2] = -axW[2]; }

        const float* W = bindW[i];
        float locAx[3] = {
            W[0]*axW[0] + W[1]*axW[1] + W[2]*axW[2],
            W[4]*axW[0] + W[5]*axW[1] + W[6]*axW[2],
            W[8]*axW[0] + W[9]*axW[1] + W[10]*axW[2]
        };
        Unit3(locAx);
        std::memcpy(hs.joints[i].localAxis, locAx, sizeof(locAx));
    }

    p_GenVertexArrays(1, &g_meshVao[idx]);
    p_BindVertexArray(g_meshVao[idx]);
    p_GenBuffers(1, &g_meshVbo[idx]);
    p_BindBuffer(GL_ARRAY_BUFFER_, g_meshVbo[idx]);
    p_BufferData(GL_ARRAY_BUFFER_, (ptrdiff_t)vbytes, vdata, GL_STATIC_DRAW_);
    const GLsizei stride = 16 * sizeof(float);
    p_VertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, (const void*)0);
    p_EnableVertexAttribArray(0);
    p_VertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, (const void*)(3 * sizeof(float)));
    p_EnableVertexAttribArray(1);
    p_VertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride, (const void*)(6 * sizeof(float)));
    p_EnableVertexAttribArray(2);
    p_VertexAttribPointer(3, 4, GL_INT, GL_FALSE, stride, (const void*)(8 * sizeof(float)));
    p_EnableVertexAttribArray(3);
    p_VertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, stride, (const void*)(12 * sizeof(float)));
    p_EnableVertexAttribArray(4);
    p_BindVertexArray(0);
    std::free(vdata);

    g_meshVerts[idx] = (int)nverts;
    hs.valid = true;
    if (logFn) logFn("VR hands: loaded skinned HND5 %s (%u verts, %u joints)", path, nverts, njoints);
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
    if (logFn) logFn("VR hands: loaded fallback static HND2 %s (%u verts)", path, nverts);
    return true;
}

static void BuildHandBones(int idx, const float curls[5], float outBones[kMaxBones * 16]) {
    const HandSkin& hs = g_skin[idx];
    float world[kMaxBones][16];

    static const float kThumbDef[4]  = { 10.0f, 28.0f, 24.0f, 12.0f };
    static const float kFingerDef[4] = {  4.0f, 50.0f, 72.0f, 46.0f };

    for (int i = 0; i < hs.jointCount; ++i) {
        const HandJoint& j = hs.joints[i];
        float loc[16];
        if (j.finger >= 0 && j.finger < 5) {
            int f = j.finger;
            int d = std::min(std::max(j.depth, 0), 3);
            float defDeg = (f == 0) ? kThumbDef[d] : kFingerDef[d];
            float angDeg = std::max(-150.0f, std::min(150.0f, defDeg + g_cal.bendDeltaDeg[idx][f][d]));
            float c = std::max(0.0f, std::min(1.0f, curls[f]));
            float rad = -angDeg * (3.1415926535f / 180.0f) * c;

            float ax[3] = {
                j.localAxis[0] + g_cal.axisDelta[idx][f][d][0],
                j.localAxis[1] + g_cal.axisDelta[idx][f][d][1],
                j.localAxis[2] + g_cal.axisDelta[idx][f][d][2]
            };
            float R[16];
            AxisAngleCM(ax, rad, R);
            Mul4x4CM(j.local, R, loc);
        } else {
            std::memcpy(loc, j.local, sizeof(loc));
        }

        if (j.parent < 0) std::memcpy(world[i], loc, sizeof(loc));
        else              Mul4x4CM(world[j.parent], loc, world[i]);
    }

    for (int i = 0; i < hs.jointCount; ++i) {
        Mul4x4CM(world[i], hs.joints[i].invBind, outBones + i * 16);
    }
    for (int i = hs.jointCount; i < kMaxBones; ++i) {
        Identity4x4(outBones + i * 16);
    }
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
    R(p_DeleteVertexArrays, "glDeleteVertexArrays")
    R(p_BindVertexArray, "glBindVertexArray")
    R(p_GenBuffers, "glGenBuffers")
    R(p_DeleteBuffers, "glDeleteBuffers")
    R(p_BindBuffer, "glBindBuffer")
    R(p_BufferData, "glBufferData")
    R(p_BufferSubData, "glBufferSubData")
    R(p_VertexAttribPointer, "glVertexAttribPointer")
    R(p_EnableVertexAttribArray, "glEnableVertexAttribArray")
    R(p_GetUniformLocation, "glGetUniformLocation")
    R(p_UniformMatrix4fv, "glUniformMatrix4fv")
    R(p_Uniform1f, "glUniform1f")
    R(p_Uniform3f, "glUniform3f")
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
    g_locMVP     = p_GetUniformLocation(g_prog, "uMVP");
    g_locModel   = p_GetUniformLocation(g_prog, "uModel");
    g_locCol     = p_GetUniformLocation(g_prog, "uCol");
    g_locTex     = p_GetUniformLocation(g_prog, "uTex");
    g_locHasTex  = p_GetUniformLocation(g_prog, "uHasTex");
    g_locBones   = p_GetUniformLocation(g_prog, "uBones");
    g_locPivot   = p_GetUniformLocation(g_prog, "uPivot");
    g_locSkinned = p_GetUniformLocation(g_prog, "uSkinned");
    g_locUnlit   = p_GetUniformLocation(g_prog, "uUnlit");
    g_locLight   = p_GetUniformLocation(g_prog, "uLight");

    const float h = 0.012f;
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

    float rayInit[6] = {0,0,0, 0,0,-1};
    p_GenVertexArrays(1, &g_rayVao);
    p_BindVertexArray(g_rayVao);
    p_GenBuffers(1, &g_rayVbo);
    p_BindBuffer(GL_ARRAY_BUFFER_, g_rayVbo);
    p_BufferData(GL_ARRAY_BUFFER_, sizeof(rayInit), rayInit, GL_DYNAMIC_DRAW_);
    p_VertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (const void*)0);
    p_EnableVertexAttribArray(0);
    p_BindVertexArray(0);

    const char* assetDir = getenv("HPL3VR_ASSETS_DIR");
    if (!assetDir || !assetDir[0]) assetDir = ".";
    char pCal[512];
    std::snprintf(pCal, sizeof(pCal), "%s/defaults/hpl3vr_hand_calibration.ini", assetDir);
    LoadCalibrationIni(pCal, logFn);
    g_ready = true;
    return true;
}

static void LoadFamilyAssets(int fam, void (*logFn)(const char*, ...)) {
    const char* assetDir = getenv("HPL3VR_ASSETS_DIR");
    if (!assetDir || !assetDir[0]) assetDir = ".";

    static const char* kSkinL[4] = {
        "hand_left.skin",
        "hand_diving_left.skin",
        "hand_deepsea_left.skin",
        "hand_deepsea_mutilated_left.skin",
    };
    static const char* kSkinR[4] = {
        "hand_right.skin",
        "hand_diving_right.skin",
        "hand_deepsea_right.skin",
        "hand_deepsea_mutilated_right.skin",
    };
    // Match source/s26n.c:6044-6047: mutilated family is asymmetrical (left stump uses
    // hands_deepsea_mutilated.dds, surviving right hand uses hands_deepsea.dds).
    static const char* kTexDDSL[4] = {
        "hands_human_skin.dds",
        "hands_diving.dds",
        "hands_deepsea.dds",
        "hands_deepsea_mutilated.dds",
    };
    static const char* kTexDDSR[4] = {
        "hands_human_skin.dds",
        "hands_diving.dds",
        "hands_deepsea.dds",
        "hands_deepsea.dds",
    };
    static const char* kFamName[4] = { "human", "diving", "deepsea", "deepsea_mutilated" };

    int f = (fam >= 0 && fam < 4) ? fam : 0;

    for (int i = 0; i < 2; ++i) {
        if (g_meshVao[i]) { p_DeleteVertexArrays(1, &g_meshVao[i]); g_meshVao[i] = 0; }
        if (g_meshVbo[i]) { p_DeleteBuffers(1, &g_meshVbo[i]); g_meshVbo[i] = 0; }
        g_meshVerts[i] = 0;
        g_skin[i] = {};
    }
    if (g_tex[1] && g_tex[1] != g_tex[0]) glDeleteTextures(1, &g_tex[1]);
    if (g_tex[0]) glDeleteTextures(1, &g_tex[0]);
    g_tex[0] = g_tex[1] = 0;

    char pSL[512], pSR[512], pBL[512], pBR[512], pDDSL[512], pDDSR[512], pTex[512];
    std::snprintf(pSL,   sizeof(pSL),   "%s/%s", assetDir, kSkinL[f]);
    std::snprintf(pSR,   sizeof(pSR),   "%s/%s", assetDir, kSkinR[f]);
    std::snprintf(pBL,   sizeof(pBL),   "%s/hand_left.bin", assetDir);
    std::snprintf(pBR,   sizeof(pBR),   "%s/hand_right.bin", assetDir);
    std::snprintf(pDDSL, sizeof(pDDSL), "%s/%s", assetDir, kTexDDSL[f]);
    std::snprintf(pDDSR, sizeof(pDDSR), "%s/%s", assetDir, kTexDDSR[f]);
    std::snprintf(pTex,  sizeof(pTex),  "%s/hand_skin.tex", assetDir);

    if (!LoadHandSkin(0, pSL, logFn)) LoadHandBin(0, pBL, logFn);
    if (!LoadHandSkin(1, pSR, logFn)) LoadHandBin(1, pBR, logFn);
    if (!LoadDDS(pDDSL, g_tex[0], logFn)) LoadHandTex(pTex, g_tex[0], logFn);
    if (std::strcmp(kTexDDSL[f], kTexDDSR[f]) == 0) {
        g_tex[1] = g_tex[0];
    } else if (!LoadDDS(pDDSR, g_tex[1], logFn)) {
        g_tex[1] = g_tex[0];
    }

    g_loadedFamily = f;
    if (logFn) {
        logFn("VR hands: active family=%s (L=%d[%s] R=%d[%s] tex=%u,%u cal=%d)",
              kFamName[f],
              g_meshVerts[0], g_skin[0].valid ? "skin" : "bin",
              g_meshVerts[1], g_skin[1].valid ? "skin" : "bin",
              g_tex[0], g_tex[1], g_cal.loaded ? 1 : 0);
    }
}

static void EnsureFamilyLoaded(void (*logFn)(const char*, ...)) {
    int want = g_wantFamily.load(std::memory_order_acquire);
    if (want != g_loadedFamily) {
        LoadFamilyAssets(want, logFn);
    }
}

void XrPoseToWorld(const XrPosef& pose,
                   const float camBasePos[3], float playerYaw,
                   const float xrOrigin[3], float worldScale,
                   float outPos[3], float outFwd[3], float outRotRM[9]) {
    const float cy = std::cos(playerYaw), sy = std::sin(playerYaw);
    float lx = (pose.position.x - xrOrigin[0]) * worldScale;
    float ly = (pose.position.y - xrOrigin[1]) * worldScale;
    float lz = (pose.position.z - xrOrigin[2]) * worldScale;

    if (outPos) {
        outPos[0] = camBasePos[0] + cy * lx + sy * lz;
        outPos[1] = camBasePos[1] + ly;
        outPos[2] = camBasePos[2] - sy * lx + cy * lz;
    }

    float qm[16];
    QuatToMat4CM(pose.orientation, qm);
    float Ry[16] = { cy, 0, -sy, 0,  0, 1, 0, 0,  sy, 0, cy, 0,  0, 0, 0, 1 };
    float W[16];
    Mul4x4CM(Ry, qm, W);

    if (outFwd) {
        outFwd[0] = -W[8];
        outFwd[1] = -W[9];
        outFwd[2] = -W[10];
    }
    if (outRotRM) {
        outRotRM[0] = W[0]; outRotRM[1] = W[4]; outRotRM[2] = W[8];
        outRotRM[3] = W[1]; outRotRM[4] = W[5]; outRotRM[5] = W[9];
        outRotRM[6] = W[2]; outRotRM[7] = W[6]; outRotRM[8] = W[10];
    }
}

bool GetHandGripWorld(int hand,
                      const XrPosef& pose,
                      const float camBasePos[3], float playerYaw,
                      const float xrOrigin[3], float worldScale,
                      float outPos[3], float outRotRM[9]) {
    if (hand < 0 || hand > 1) return false;
    float basePos[3], fwd[3], R[9];
    XrPoseToWorld(pose, camBasePos, playerYaw, xrOrigin, worldScale, basePos, fwd, R);
    const float palmOff = 0.055f * worldScale;
    if (outPos) {
        outPos[0] = basePos[0] + fwd[0] * palmOff;
        outPos[1] = basePos[1] + fwd[1] * palmOff;
        outPos[2] = basePos[2] + fwd[2] * palmOff;
    }
    if (outRotRM) std::memcpy(outRotRM, R, 9 * sizeof(float));
    return true;
}

bool GetIndexTipWorld(int hand,
                      const XrPosef& pose,
                      const float camBasePos[3], float playerYaw,
                      const float xrOrigin[3], float worldScale,
                      float outPos[3]) {
    if (hand < 0 || hand > 1 || !outPos || !g_skin[hand].valid) return false;
    const HandSkin& hs = g_skin[hand];
    float world[kMaxBones][16];

    static const float kThumbDef[4]  = { 10.0f, 28.0f, 24.0f, 12.0f };
    static const float kFingerDef[4] = {  4.0f, 50.0f, 72.0f, 46.0f };

    int tipIdx = -1;
    int maxDepth = -1;
    for (int i = 0; i < hs.jointCount; ++i) {
        const HandJoint& j = hs.joints[i];
        float loc[16];
        if (j.finger >= 0 && j.finger < 5) {
            int f = j.finger;
            int d = std::min(std::max(j.depth, 0), 3);
            float defDeg = (f == 0) ? kThumbDef[d] : kFingerDef[d];
            float angDeg = std::max(-150.0f, std::min(150.0f, defDeg + g_cal.bendDeltaDeg[hand][f][d]));
            float c = std::max(0.0f, std::min(1.0f, g_smoothCurl[hand][f]));
            float rad = -angDeg * (3.1415926535f / 180.0f) * c;
            float ax[3] = {
                j.localAxis[0] + g_cal.axisDelta[hand][f][d][0],
                j.localAxis[1] + g_cal.axisDelta[hand][f][d][1],
                j.localAxis[2] + g_cal.axisDelta[hand][f][d][2]
            };
            float R[16];
            AxisAngleCM(ax, rad, R);
            Mul4x4CM(j.local, R, loc);
            if (f == 1 && j.depth >= maxDepth) {
                maxDepth = j.depth;
                tipIdx = i;
            }
        } else {
            std::memcpy(loc, j.local, sizeof(loc));
        }
        if (j.parent < 0) std::memcpy(world[i], loc, sizeof(world[i]));
        else              Mul4x4CM(world[j.parent], loc, world[i]);
    }
    if (tipIdx < 0) return false;

    float sp[3] = { world[tipIdx][12], world[tipIdx][13], world[tipIdx][14] };
    // If the distal phalanx is the last bone (no explicit tip joint), extrapolate
    // ~1.8 cm past the joint along the distal phalanx axis to reach the fingertip pad.
    int par = hs.joints[tipIdx].parent;
    if (maxDepth <= 2 && par >= 0) {
        float dir[3] = {
            sp[0] - world[par][12],
            sp[1] - world[par][13],
            sp[2] - world[par][14]
        };
        float len = std::sqrt(dir[0]*dir[0] + dir[1]*dir[1] + dir[2]*dir[2]);
        if (len > 1e-4f) {
            float ext = 1.8f / len; // mesh space is in cm
            sp[0] += dir[0] * ext;
            sp[1] += dir[1] * ext;
            sp[2] += dir[2] * ext;
        }
    }

    float p[3] = {
        (sp[0] - hs.pivot[0]) * 0.01f,
        (sp[1] - hs.pivot[1]) * 0.01f,
        (sp[2] - hs.pivot[2]) * 0.01f
    };

    const float cy = std::cos(playerYaw), sy = std::sin(playerYaw);
    float RyPlayer[16] = {
        cy, 0, -sy, 0,
         0, 1,   0, 0,
        sy, 0,  cy, 0,
         0, 0,   0, 1
    };
    float lx = (pose.position.x - xrOrigin[0]) * worldScale;
    float ly = (pose.position.y - xrOrigin[1]) * worldScale;
    float lz = (pose.position.z - xrOrigin[2]) * worldScale;
    float wx = camBasePos[0] + cy * lx + sy * lz;
    float wy = camBasePos[1] + ly;
    float wz = camBasePos[2] - sy * lx + cy * lz;

    float Rq[16], Rworld[16], Rmesh[16], M[16];
    QuatToMat4CM(pose.orientation, Rq);
    Mul4x4CM(RyPlayer, Rq, Rworld);
    EulerToMat4CM(g_cal.rotRad[hand][0], g_cal.rotRad[hand][1], g_cal.rotRad[hand][2], Rmesh);
    Mul4x4CM(Rworld, Rmesh, M);
    for (int i = 0; i < 12; ++i) M[i] *= worldScale;

    outPos[0] = M[0]*p[0] + M[4]*p[1] + M[8]*p[2]  + wx;
    outPos[1] = M[1]*p[0] + M[5]*p[1] + M[9]*p[2]  + wy;
    outPos[2] = M[2]*p[0] + M[6]*p[1] + M[10]*p[2] + wz;
    return true;
}

void Draw(const float* viewRowMajor, const float* projRowMajor,
          const float camBasePos[3], float playerYaw,
          const float xrOrigin[3], float worldScale,
          const HandFrameInput& input,
          const AimRayVisual* aimRay,
          void (*logFn)(const char*, ...)) {
    if (!viewRowMajor || !projRowMajor) return;
    if (!input.handValid[0] && !input.handValid[1]) return;
    if (!InitGL(logFn)) return;
    EnsureFamilyLoaded(logFn);

    float V[16], P[16], VP[16];
    Transpose4x4(viewRowMajor, V);
    Transpose4x4(projRowMajor, P);
    Mul4x4CM(P, V, VP);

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
    const bool anyTex = (g_tex[0] != 0 || g_tex[1] != 0);
    if (anyTex) {
        p_ActiveTexture(GL_TEXTURE0_);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
        p_Uniform1i(g_locTex, 0);
    }

    const float cy = std::cos(playerYaw), sy = std::sin(playerYaw);
    float RyPlayer[16] = {
         cy, 0, -sy, 0,
          0, 1,   0, 0,
         sy, 0,  cy, 0,
          0, 0,   0, 1
    };

    p_Uniform1i(g_locUnlit, 0);

    for (int h = 0; h < 2; ++h) {
        if (!input.handValid[h]) continue;

        float lx = (input.handPose[h].position.x - xrOrigin[0]) * worldScale;
        float ly = (input.handPose[h].position.y - xrOrigin[1]) * worldScale;
        float lz = (input.handPose[h].position.z - xrOrigin[2]) * worldScale;
        float wx = camBasePos[0] + cy * lx + sy * lz;
        float wy = camBasePos[1] + ly;
        float wz = camBasePos[2] - sy * lx + cy * lz;

        float Rq[16], Rworld[16], Rmesh[16], M[16], MVP[16];
        QuatToMat4CM(input.handPose[h].orientation, Rq);
        Mul4x4CM(RyPlayer, Rq, Rworld);
        EulerToMat4CM(g_cal.rotRad[h][0], g_cal.rotRad[h][1], g_cal.rotRad[h][2], Rmesh);
        Mul4x4CM(Rworld, Rmesh, M);

        for (int i = 0; i < 12; ++i) M[i] *= worldScale;
        M[3] = M[7] = M[11] = 0.0f;
        M[12] = wx; M[13] = wy; M[14] = wz; M[15] = 1.0f;
        Mul4x4CM(VP, M, MVP);

        p_UniformMatrix4fv(g_locMVP, 1, GL_FALSE, MVP);
        p_UniformMatrix4fv(g_locModel, 1, GL_FALSE, M);
        float light = std::max(0.22f, std::min(1.45f, 0.22f + 0.88f * std::max(0.0f, input.handLight[h])));
        p_Uniform1f(g_locLight, light);

        if (g_meshVerts[h] > 0 && g_meshVao[h] != 0) {
            if (g_skin[h].valid) {
                float target[5];
                if (input.curlOverrideValid[h]) {
                    for (int f = 0; f < 5; ++f) target[f] = input.curlOverride[h][f];
                } else if (input.fingerValid[h]) {
                    for (int f = 0; f < 5; ++f) target[f] = input.fingerCurl[h][f];
                } else {
                    float g = input.grip[h];
                    float t = input.trigger[h];
                    target[0] = g * 0.55f;
                    target[1] = std::max(t, g * 0.85f);
                    target[2] = g;
                    target[3] = g;
                    target[4] = g;
                }
                for (int f = 0; f < 5; ++f) {
                    g_smoothCurl[h][f] += (target[f] - g_smoothCurl[h][f]) * 0.30f;
                }
                float bones[kMaxBones * 16];
                BuildHandBones(h, g_smoothCurl[h], bones);
                p_UniformMatrix4fv(g_locBones, kMaxBones, GL_FALSE, bones);
                p_Uniform3f(g_locPivot, g_skin[h].pivot[0], g_skin[h].pivot[1], g_skin[h].pivot[2]);
                p_Uniform1i(g_locSkinned, 1);
            } else {
                p_Uniform1i(g_locSkinned, 0);
            }

            if (g_tex[h] != 0) {
                p_ActiveTexture(GL_TEXTURE0_);
                glBindTexture(GL_TEXTURE_2D, g_tex[h]);
            }
            p_Uniform1i(g_locHasTex, g_tex[h] != 0 ? 1 : 0);
            p_Uniform4f(g_locCol, 0.78f, 0.65f, 0.56f, 1.0f);
            p_BindVertexArray(g_meshVao[h]);
            glDrawArrays(GL_TRIANGLES, 0, g_meshVerts[h]);
        } else {
            p_Uniform1i(g_locSkinned, 0);
            p_Uniform1i(g_locHasTex, 0);
            p_Uniform4f(g_locCol, h == 0 ? 0.3f : 0.8f, 0.6f, h == 0 ? 0.8f : 0.3f, 1.0f);
            p_BindVertexArray(g_cubeVao);
            glDrawArrays(GL_TRIANGLES, 0, 36);
        }
    }

    if (aimRay && aimRay->active && aimRay->length > 0.02f) {
        glDisable(GL_CULL_FACE);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDepthMask(GL_FALSE);

        float endP[3] = {
            aimRay->origin[0] + aimRay->dir[0] * aimRay->length,
            aimRay->origin[1] + aimRay->dir[1] * aimRay->length,
            aimRay->origin[2] + aimRay->dir[2] * aimRay->length
        };
        float lineVerts[6] = {
            aimRay->origin[0] + aimRay->dir[0] * 0.04f,
            aimRay->origin[1] + aimRay->dir[1] * 0.04f,
            aimRay->origin[2] + aimRay->dir[2] * 0.04f,
            endP[0], endP[1], endP[2]
        };

        float I[16];
        Identity4x4(I);
        p_Uniform1i(g_locSkinned, 0);
        p_Uniform1i(g_locHasTex, 0);
        p_Uniform1i(g_locUnlit, 1);
        p_UniformMatrix4fv(g_locMVP, 1, GL_FALSE, VP);
        p_UniformMatrix4fv(g_locModel, 1, GL_FALSE, I);

        if (aimRay->hasTarget) {
            p_Uniform4f(g_locCol, 0.35f, 0.95f, 0.85f, 0.72f);
        } else {
            p_Uniform4f(g_locCol, 0.75f, 0.85f, 0.95f, 0.28f);
        }
        p_BindVertexArray(g_rayVao);
        p_BindBuffer(GL_ARRAY_BUFFER_, g_rayVbo);
        p_BufferSubData(GL_ARRAY_BUFFER_, 0, sizeof(lineVerts), lineVerts);
        glLineWidth(aimRay->hasTarget ? 2.5f : 1.5f);
        glDrawArrays(GL_LINES, 0, 2);

        if (aimRay->hasTarget) {
            float dotM[16], dotMVP[16];
            Identity4x4(dotM);
            const float s = 1.15f;
            dotM[0] = s; dotM[5] = s; dotM[10] = s;
            dotM[12] = endP[0]; dotM[13] = endP[1]; dotM[14] = endP[2];
            Mul4x4CM(VP, dotM, dotMVP);
            p_UniformMatrix4fv(g_locMVP, 1, GL_FALSE, dotMVP);
            p_UniformMatrix4fv(g_locModel, 1, GL_FALSE, dotM);
            p_Uniform4f(g_locCol, 0.40f, 1.0f, 0.88f, 0.92f);
            p_BindVertexArray(g_cubeVao);
            glDrawArrays(GL_TRIANGLES, 0, 36);
        }
    }

    if (anyTex) {
        p_ActiveTexture(GL_TEXTURE0_);
        glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex);
    }
    p_ActiveTexture((GLenum)prevActiveTex);
    p_BindVertexArray((GLuint)prevVao);
    p_UseProgram((GLuint)prevProg);
    if (!prevDepth) glDisable(GL_DEPTH_TEST);
    if (!prevCull)  glDisable(GL_CULL_FACE);
    if (prevBlend)  glEnable(GL_BLEND); else glDisable(GL_BLEND);
    glDepthMask(prevDepthMask);
    glCullFace((GLenum)prevCullMode);
    glFrontFace((GLenum)prevFrontFace);
}

} // namespace vrhands
