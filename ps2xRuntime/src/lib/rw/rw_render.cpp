// buzz-native: native RenderWare rendering, see rw_render.h.
//
// The vertex stage of gs_rw_object.h (rwobj::vertices) as a GLSL vertex shader: same lights, projection, fog and
// fixed point (1/16 pixel XY, integer Z, byte colours), in the units gs_gpu_backend's fragment shader expects. Meshes
// are uploaded once per source and drawn with uniforms only. Offline (tools/rwcap/rwrender), transform() runs it by
// transform feedback and reads the vertices back, so that the GPU backend draws them in the replayed GS target, in
// stream order; in game, V5 links the same shader with the backend's fragment shader.
#include "rw_render.h"

#if defined(__ANDROID__)
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#else
#include <GL/glcorearb.h>
extern "C" void *glfwGetProcAddress(const char *name);
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace buzz::rwrender
{
    namespace
    {
        constexpr uint32_t kMaxLights = 24u; // rw_native sends at most 24
        constexpr GLenum kTimeElapsed = 0x88BF; // GL_TIME_ELAPSED (GL 3.3), GL_TIME_ELAPSED_EXT (GLES)
        constexpr GLenum kQueryResult = 0x8866;
        constexpr uint32_t kOutFloats = 11u;    // vScreen 3, vColor 4, vTex 3, vFog 1
        constexpr uint64_t kMeshBudget = 64ull << 20;
        constexpr GLuint kPaletteBinding = 7u;  // uniform buffer binding of the bone palette (RwPalette)
        constexpr uint32_t kFloats = 12u, kSkinFloats = 20u; // per vertex: + 4 weights, 4 bone numbers (skinned meshes)

        void *glProc(const char *name)
        {
#if defined(__ANDROID__)
            return reinterpret_cast<void *>(eglGetProcAddress(name));
#else
            return glfwGetProcAddress(name);
#endif
        }

        // OpenGL entry points (named without the gl prefix): the subset common to OpenGL 3.3 core and OpenGL ES 3.0
#define RW_GL_FUNCS(X)                                                                                            \
    X(GLenum, GetError, (void))                                                                                   \
    X(GLuint, CreateShader, (GLenum))                                                                             \
    X(void, ShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))                                \
    X(void, CompileShader, (GLuint))                                                                              \
    X(void, GetShaderiv, (GLuint, GLenum, GLint *))                                                               \
    X(void, GetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                                             \
    X(void, DeleteShader, (GLuint))                                                                               \
    X(GLuint, CreateProgram, (void))                                                                              \
    X(void, AttachShader, (GLuint, GLuint))                                                                       \
    X(void, TransformFeedbackVaryings, (GLuint, GLsizei, const GLchar *const *, GLenum))                          \
    X(void, LinkProgram, (GLuint))                                                                                \
    X(void, GetProgramiv, (GLuint, GLenum, GLint *))                                                              \
    X(void, GetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                                            \
    X(void, DeleteProgram, (GLuint))                                                                              \
    X(void, UseProgram, (GLuint))                                                                                 \
    X(GLint, GetUniformLocation, (GLuint, const GLchar *))                                                        \
    X(void, Uniform1i, (GLint, GLint))                                                                            \
    X(void, Uniform1f, (GLint, GLfloat))                                                                          \
    X(void, Uniform2f, (GLint, GLfloat, GLfloat))                                                                 \
    X(void, Uniform4fv, (GLint, GLsizei, const GLfloat *))                                                        \
    X(void, Uniform1iv, (GLint, GLsizei, const GLint *))                                                          \
    X(void, GenBuffers, (GLsizei, GLuint *))                                                                      \
    X(void, DeleteBuffers, (GLsizei, const GLuint *))                                                             \
    X(void, BindBuffer, (GLenum, GLuint))                                                                         \
    X(void, BufferData, (GLenum, GLsizeiptr, const void *, GLenum))                                               \
    X(void, BufferSubData, (GLenum, GLintptr, GLsizeiptr, const void *))                                          \
    X(void, BindBufferBase, (GLenum, GLuint, GLuint))                                                             \
    X(void, BindBufferRange, (GLenum, GLuint, GLuint, GLintptr, GLsizeiptr))                                      \
    X(void *, MapBufferRange, (GLenum, GLintptr, GLsizeiptr, GLbitfield))                                         \
    X(GLboolean, UnmapBuffer, (GLenum))                                                                           \
    X(void, GenVertexArrays, (GLsizei, GLuint *))                                                                 \
    X(void, DeleteVertexArrays, (GLsizei, const GLuint *))                                                        \
    X(void, BindVertexArray, (GLuint))                                                                            \
    X(void, VertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))                       \
    X(void, EnableVertexAttribArray, (GLuint))                                                                    \
    X(void, Enable, (GLenum))                                                                                     \
    X(void, Disable, (GLenum))                                                                                    \
    X(void, BeginTransformFeedback, (GLenum))                                                                     \
    X(void, EndTransformFeedback, (void))                                                                         \
    X(void, DrawArrays, (GLenum, GLint, GLsizei))                                                                 \
    X(void, GenQueries, (GLsizei, GLuint *))                                                                      \
    X(void, DeleteQueries, (GLsizei, const GLuint *))                                                             \
    X(void, BeginQuery, (GLenum, GLuint))                                                                         \
    X(void, EndQuery, (GLenum))                                                                                   \
    X(void, VertexAttribIPointer, (GLuint, GLint, GLenum, GLsizei, const void *))                                 \
    X(GLuint, GetUniformBlockIndex, (GLuint, const GLchar *))                                                     \
    X(void, UniformBlockBinding, (GLuint, GLuint, GLuint))                                                        \
    X(void, GetIntegerv, (GLenum, GLint *))                                                                       \
    X(const GLubyte *, GetStringi, (GLenum, GLuint))
        struct GlApi
        {
#define RW_GL_DECLARE(ret, name, args) ret(*name) args = nullptr;
            RW_GL_FUNCS(RW_GL_DECLARE)
#undef RW_GL_DECLARE
            void (*GetQueryObjectui64v)(GLuint, GLenum, uint64_t *) = nullptr; // GL 3.3, or EXT_disjoint_timer_query
            bool load()
            {
                bool ok = true;
#define RW_GL_LOAD(ret, name, args)                                                                               \
    name = reinterpret_cast<ret(*) args>(glProc("gl" #name));                                                     \
    if (!name)                                                                                                    \
    {                                                                                                             \
        std::fprintf(stderr, "[rwrender] missing gl" #name "\n");                                                 \
        ok = false;                                                                                               \
    }
                RW_GL_FUNCS(RW_GL_LOAD)
#undef RW_GL_LOAD
                GetQueryObjectui64v = reinterpret_cast<decltype(GetQueryObjectui64v)>(glProc("glGetQueryObjectui64v"));
                if (!GetQueryObjectui64v)
                    GetQueryObjectui64v = reinterpret_cast<decltype(GetQueryObjectui64v)>(glProc("glGetQueryObjectui64vEXT"));
                return ok;
            }
        };

        const char *kVertexBody = R"(#define RW_MAX_LIGHTS 24
#define RW_MAX_BONES 70
layout(location = 0) in vec3 aPos;  // object space (skinned meshes: before the skinning)
layout(location = 1) in vec2 aUv;
layout(location = 2) in vec4 aCol;  // lit: base colour before the lights; unlit: final colour
layout(location = 3) in vec3 aNrm;  // object space (lit only)
layout(location = 4) in vec4 aWeights; // skinned meshes: the 4 weights as the VU1 reads them
layout(location = 5) in uvec4 aBones;  // and their bones
// the bone palette of a skinned token (gs_rw_object.h, FSkin): per bone, the x, y, z lanes of its rows (axis x, y, z,
// translation); a uniform block, so that 70 bones do not take 210 of the default uniform vectors (GLES: 256 at least)
layout(std140) uniform RwPalette { vec4 uBone[3 * RW_MAX_BONES]; };
uniform int uSkin;
uniform vec4 uMat[4];               // vf28..vf31: object -> clip rows (z lane of row 3: the z scale)
uniform vec4 uOff;                  // vf2: screen offset
uniform vec4 uScale;                // q3fb: colour scale after the lights
uniform vec2 uFog;                  // multiplier, start
uniform int uLit, uFogOn, uLights;
uniform int uScaleUnlit;            // token meshes: unlit colours not yet scaled
uniform int uClip;                  // FClip: screen positions not wrapped (the batch straddles the x / y clip planes)
uniform int uEnv;                   // FEnv: Gem's environment map pass (rows q963..q966, gs_rw_object.h)
uniform vec4 uEnvRow[4];
uniform int uUva;                   // FUva: G3_UvaPER's UV transform (rows q956..q958)
uniform vec4 uUvaRow[3];
uniform int uNear;                  // FNear: homogeneous position, the GPU cuts the w planes |a * w + b| <= w
uniform vec2 uWPlanes;              // a, b
// FXd (gs_rw_object.h, RwObjectXd): a G3xd pass, A4D lighting in 1/128 steps; skinned meshes keep in the high 16 bits of
// aBones.x the bones whose offset is not 0 (bits 0..3) and the batch's first vertex (bit 4); aCol.x: XYZF's F
uniform int uXd, uXdEnv, uXdBones;
uniform vec4 uXdBase, uXdCap, uXdLight[4], uXdRow[3], uXdEnvU, uXdEnvV, uXdEnvK;
uniform float uXdEnvA;
uniform int uLightType[RW_MAX_LIGHTS];   // 2 ambient, 1 directional, 128 point
uniform vec4 uLightColour[RW_MAX_LIGHTS];
uniform vec4 uLightVec[RW_MAX_LIGHTS];   // directional: direction (negated); point: position, w = -1 / radius
uniform vec4 uTarget;               // GS pixels -> clip space: origin (x, y), 2 / viewport (z, w)
uniform float uZScale;              // 1 / zmax of the Z format
NOPERSPECTIVE out vec3 vTex;
NOPERSPECTIVE out vec4 vColor;
NOPERSPECTIVE out float vFog;
flat out vec4 vFlat;
#if RW_FEEDBACK
out vec3 vScreen;
#endif
// the GIF packet's conversions: truncation, then wrap to the field's width
float fixedWrap(float v, float scale, float range) { return mod(trunc(v * scale), range); }
// G3_SkinUvaPER's skinning (gs_rw_object.h, rwobj::skin): one lane of the blended rows
vec4 blend(int lane)
{
    vec4 r = uBone[3 * int(aBones.x & 0xFFFFu) + lane] * aWeights.x;
    r += uBone[3 * int(aBones.y) + lane] * aWeights.y;
    r += uBone[3 * int(aBones.z) + lane] * aWeights.z;
    return r + uBone[3 * int(aBones.w) + lane] * aWeights.w;
}
// FXd: the G3xd skinning (rwobj::xdSkin): one bone as is, else the bones up to the count, last to first
vec4 xdBlend(int lane, int nb)
{
    if (nb == 1)
        return uBone[3 * int(aBones.x & 0xFFFFu) + lane];
    vec4 r = uBone[3 * int(aBones[nb - 1]) + lane] * aWeights[nb - 1];
    for (int b = nb - 2; b >= 1; --b)
        r = uBone[3 * int(aBones[b]) + lane] * aWeights[b] + r;
    return uBone[3 * int(aBones.x & 0xFFFFu) + lane] * aWeights.x + r;
}
void main()
{
    vec4 c = aCol;
    vec3 pos = aPos, nrm = aNrm;
    if (uXd != 0 && uSkin != 0)
    {
        uint fl = aBones.x >> 16;
        int nb = 1;
        for (int b = 2; b <= uXdBones; ++b)
            if ((fl & (1u << uint(b - 1))) != 0u)
                nb = b;
        if ((fl & 16u) != 0u)
            nb = uXdBones;
        vec4 bx = xdBlend(0, nb), by = xdBlend(1, nb), bz = xdBlend(2, nb);
        pos = vec3(((bx.w + bx.x * aPos.x) + bx.y * aPos.y) + bx.z * aPos.z, ((by.w + by.x * aPos.x) + by.y * aPos.y) + by.z * aPos.z,
                   ((bz.w + bz.x * aPos.x) + bz.y * aPos.y) + bz.z * aPos.z);
        nrm = vec3((bx.x * aNrm.x + bx.y * aNrm.y) + bx.z * aNrm.z, (by.x * aNrm.x + by.y * aNrm.y) + by.z * aNrm.z,
                   (bz.x * aNrm.x + bz.y * aNrm.y) + bz.z * aNrm.z);
    }
    else if (uSkin != 0)
    {
        vec4 bx = blend(0), by = blend(1), bz = blend(2);
        pos = vec3(bx.w + bx.x * aPos.x + bx.y * aPos.y + bx.z * aPos.z, by.w + by.x * aPos.x + by.y * aPos.y + by.z * aPos.z,
                   bz.w + bz.x * aPos.x + bz.y * aPos.y + bz.z * aPos.z);
        nrm = vec3(bx.x * aNrm.x + bx.y * aNrm.y + bx.z * aNrm.z, by.x * aNrm.x + by.y * aNrm.y + by.z * aNrm.z,
                   bz.x * aNrm.x + bz.y * aNrm.y + bz.z * aNrm.z);
    }
    if (uXd != 0)
    {
        // A4D: the base colour plus each light's term in whole 1/128 steps (the VU1 rounds toward zero at each step)
        vec4 dots = min((uXdRow[0] * nrm.x + uXdRow[1] * nrm.y) + uXdRow[2] * nrm.z, 0.0);
        c = uXdBase;
        for (int l = 0; l < 4; ++l)
            c += floor(-uXdLight[l] * dots[l]);
        c = min(c, uXdCap);
        if (uXdEnv != 0)
            c = min(floor(uXdEnvK + c * uXdEnvA), uXdCap);
    }
    else if (uLit != 0)
    {
        for (int i = 0; i < uLights; ++i)
        {
            vec3 colour = uLightColour[i].rgb;
            vec4 p = uLightVec[i];
            if (uLightType[i] == 2)
                c.rgb += colour;
            else if (uLightType[i] == 1)
                c.rgb += colour * max(dot(nrm, p.xyz), 0.0);
            else if (uLightType[i] == 128)
            {
                vec3 L = p.xyz - pos;
                float d2 = dot(L, L);
                float att = (d2 > 0.0 ? 1.0 / sqrt(d2) : 3.4e38) + p.w;
                c.rgb = max(c.rgb + colour * max(dot(L, nrm), 0.0) * att, c.rgb);
            }
        }
        c = min(c, 255.0) * uScale;
    }
    else if (uScaleUnlit != 0)
        c *= uScale;
    vec2 uv = aUv;
    if (uUva != 0)
        uv = (uUvaRow[2].xy + uUvaRow[0].xy * aUv.x) + uUvaRow[1].xy * aUv.y;
    if (uEnv != 0)
    {
        vec2 acc = (uEnvRow[0].xy * nrm.x + uEnvRow[1].xy * nrm.y) + uEnvRow[2].xy * nrm.z;
        uv = (acc - uEnvRow[3].xy) * -uEnvRow[3].zw;
        c.rgb = min(c.rgb * uEnvRow[2].w, 255.0);
    }
    if (uXdEnv != 0)
        uv = vec2(((nrm.x * uXdEnvU.x + nrm.z * uXdEnvU.z) + nrm.y * uXdEnvU.y) - uXdEnvU.w,
                  ((nrm.x * uXdEnvV.x + nrm.y * uXdEnvV.y) + nrm.z * uXdEnvV.z) - uXdEnvV.w);
    vec4 v = uMat[3] + uMat[0] * pos.x + uMat[1] * pos.y + uMat[2] * pos.z;
    // FXd: z from rows 2 and 3 (the G3xd projection), as the others from x, y and w
    float vz = uXd != 0 ? uMat[3].z + uMat[2].z * pos.z : uMat[3].z;
    float w = uNear != 0 && abs(v.w) < 1e-6 ? (v.w < 0.0 ? -1e-6 : 1e-6) : v.w; // FNear: q stays finite out of the planes
    float q = w != 0.0 ? 1.0 / w : 3.4e38;
    vec2 xy = uClip != 0 ? trunc((v.xy * q + uOff.xy) * 16.0) / 16.0
                         : vec2(fixedWrap(v.x * q + uOff.x, 16.0, 65536.0), fixedWrap(v.y * q + uOff.y, 16.0, 65536.0)) / 16.0;
    float z = mod(floor(trunc((vz * q + uOff.z) * 16.0) / 16.0), 16777216.0);
    float f = uXd != 0 ? aCol.x : uFogOn != 0 ? floor(clamp((v.w - uFog.y) * uFog.x, 0.0, 255.0)) : 0.0;
    vec4 col = vec4(fixedWrap(c.r, 1.0, 256.0), fixedWrap(c.g, 1.0, 256.0), fixedWrap(c.b, 1.0, 256.0), fixedWrap(c.a, 1.0, 256.0));
    vTex = vec3(uv * q, q != 0.0 ? q : 1.0);
    vColor = col;
    vFlat = col;
    vFog = f;
#if RW_FEEDBACK
    vScreen = vec3(xy, z);
    gl_PointSize = 1.0;
#endif
    vec4 p = vec4((xy - uTarget.xy) * uTarget.zw - 1.0, clamp(z * uZScale, 0.0, 1.0) * 2.0 - 1.0, 1.0);
#if RW_CLIPDIST == 1
    // FNear, GLSL ES (no noperspective, w stays 1): every vertex has w >= 1, the test divided by w is linear on the
    // screen (in q); outside the planes, z without its clamp and wrap
    float kq = uWPlanes.x + uWPlanes.y * q;
    gl_ClipDistance[0] = uNear != 0 ? 1.0 - kq : 1.0;
    gl_ClipDistance[1] = uNear != 0 ? 1.0 + kq : 1.0;
    if (uNear != 0 && !(abs(kq) <= 1.0))
        p.z = (uMat[3].z * q + uOff.z) * uZScale * 2.0 - 1.0;
#elif RW_CLIPDIST == 2
    float k = uWPlanes.x * v.w + uWPlanes.y;
    gl_ClipDistance[0] = uNear != 0 ? v.w - k : 1.0;
    gl_ClipDistance[1] = uNear != 0 ? v.w + k : 1.0;
    // FNear: inside the planes, the packet's position times w; outside, the projection (linear in clip space)
    if (uNear != 0)
        p = abs(k) <= v.w ? p * v.w
                          : vec4((v.xy + (uOff.xy - uTarget.xy) * v.w) * uTarget.zw - v.w, (uMat[3].z + uOff.z * v.w) * uZScale * 2.0 - v.w, v.w);
#endif
    gl_Position = p;
}
)";
        // transform feedback only: nothing is rasterised
        const char *kFragmentBody = R"(out vec4 oColor;
void main() { oColor = vec4(0.0); }
)";

        // clipDistance: gl_ClipDistance written (FNear; rwobj::g_gpuNear's levels); GLES needs EXT_clip_cull_distance
        std::string prefix(bool es, bool feedback, int clipDistance = 0)
        {
            std::string header = es ? "#version 300 es\n" : "#version 330 core\n";
            if (es && clipDistance)
                header += "#extension GL_EXT_clip_cull_distance : require\n";
            header += es ? "precision highp float;\nprecision highp int;\n" : "";
            header += es ? "#define NOPERSPECTIVE\n" : "#define NOPERSPECTIVE noperspective\n";
            header += feedback ? "#define RW_FEEDBACK 1\n" : "#define RW_FEEDBACK 0\n";
            header += "#define RW_CLIPDIST " + std::to_string(clipDistance) + "\n";
            return header;
        }

        uint64_t hashBytes(const uint8_t *p, size_t n)
        {
            uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
            size_t i = 0;
            for (; i + 8 <= n; i += 8)
            {
                uint64_t w;
                std::memcpy(&w, p + i, 8);
                h = (h ^ w) * 0xFF51AFD7ED558CCDull;
                h ^= h >> 32;
            }
            for (; i < n; ++i)
                h = (h ^ p[i]) * 0x100000001B3ull;
            return h;
        }
    }

    std::string vertexShader(bool es, bool feedback, int clipDistance) { return prefix(es, feedback, clipDistance) + kVertexBody; }

    struct ObjectRenderer::Impl
    {
        struct Mesh
        {
            GLuint vbo = 0, vao = 0;
            uint32_t nVerts = 0;
            MeshBounds bounds;
        };
        GlApi gl;
        bool ready = false, timer = false;
        GLuint program = 0, feedback = 0, query = 0;
        size_t feedbackBytes = 0;
        struct Locations
        {
            GLint mat, off, scale, fog, lit, fogOn, lights, type, colour, vec, target, zScale, scaleUnlit, skin, clip, env, envRow, near, wPlanes, uva, uvaRow;
            GLint xd, xdEnv, xdBones, xdBase, xdCap, xdLight, xdRow, xdEnvU, xdEnvV, xdEnvK, xdEnvA;
        };
        Locations loc{}, drawLoc{}; // transform feedback program, draw program
        GLuint drawProgram = 0;
        bool loaded = false;
        std::unordered_map<uint64_t, Mesh> meshes;
        uint64_t meshBytes = 0;
        std::vector<float> staging;
        // uniform buffer of the bone palette (kPaletteBinding): a ring of slots written unsynchronised, orphaned when it
        // wraps (a BufferData per skinned draw cost the driver ~2 points with PS2X_RWXD), the last bones reused as is
        static constexpr GLsizeiptr kPaletteRing = 1 << 20;
        GLuint palette = 0;
        GLint paletteAlign = 256;
        GLintptr paletteHead = 0, paletteLast = -1;
        std::vector<uint8_t> paletteBones; // the bones of the slot at paletteLast
        float paletteData[3u * rwobj::kMaxBones][4] = {};
        Stats stats;

        GLuint compile(GLenum type, const std::string &text)
        {
            const GLuint s = gl.CreateShader(type);
            const char *src = text.c_str();
            gl.ShaderSource(s, 1, &src, nullptr);
            gl.CompileShader(s);
            GLint ok = 0;
            gl.GetShaderiv(s, GL_COMPILE_STATUS, &ok);
            if (!ok)
            {
                char log[2048] = {};
                gl.GetShaderInfoLog(s, sizeof(log), nullptr, log);
                std::fprintf(stderr, "[rwrender] shader: %s\n", log);
            }
            return s;
        }

        Locations locations(GLuint p)
        {
            Locations l;
            l.mat = gl.GetUniformLocation(p, "uMat");
            l.off = gl.GetUniformLocation(p, "uOff");
            l.scale = gl.GetUniformLocation(p, "uScale");
            l.fog = gl.GetUniformLocation(p, "uFog");
            l.lit = gl.GetUniformLocation(p, "uLit");
            l.fogOn = gl.GetUniformLocation(p, "uFogOn");
            l.lights = gl.GetUniformLocation(p, "uLights");
            l.type = gl.GetUniformLocation(p, "uLightType");
            l.colour = gl.GetUniformLocation(p, "uLightColour");
            l.vec = gl.GetUniformLocation(p, "uLightVec");
            l.target = gl.GetUniformLocation(p, "uTarget");
            l.zScale = gl.GetUniformLocation(p, "uZScale");
            l.scaleUnlit = gl.GetUniformLocation(p, "uScaleUnlit");
            l.clip = gl.GetUniformLocation(p, "uClip");
            l.skin = gl.GetUniformLocation(p, "uSkin");
            l.env = gl.GetUniformLocation(p, "uEnv");
            l.envRow = gl.GetUniformLocation(p, "uEnvRow");
            l.near = gl.GetUniformLocation(p, "uNear");
            l.uva = gl.GetUniformLocation(p, "uUva");
            l.uvaRow = gl.GetUniformLocation(p, "uUvaRow");
            l.wPlanes = gl.GetUniformLocation(p, "uWPlanes");
            l.xd = gl.GetUniformLocation(p, "uXd");
            l.xdEnv = gl.GetUniformLocation(p, "uXdEnv");
            l.xdBones = gl.GetUniformLocation(p, "uXdBones");
            l.xdBase = gl.GetUniformLocation(p, "uXdBase");
            l.xdCap = gl.GetUniformLocation(p, "uXdCap");
            l.xdLight = gl.GetUniformLocation(p, "uXdLight");
            l.xdRow = gl.GetUniformLocation(p, "uXdRow");
            l.xdEnvU = gl.GetUniformLocation(p, "uXdEnvU");
            l.xdEnvV = gl.GetUniformLocation(p, "uXdEnvV");
            l.xdEnvK = gl.GetUniformLocation(p, "uXdEnvK");
            l.xdEnvA = gl.GetUniformLocation(p, "uXdEnvA");
            const GLuint block = gl.GetUniformBlockIndex(p, "RwPalette");
            if (block != GL_INVALID_INDEX)
                gl.UniformBlockBinding(p, block, kPaletteBinding);
            if (!palette)
            {
                gl.GenBuffers(1, &palette);
                gl.BindBuffer(GL_UNIFORM_BUFFER, palette);
                gl.BufferData(GL_UNIFORM_BUFFER, kPaletteRing, nullptr, GL_STREAM_DRAW);
                gl.BindBuffer(GL_UNIFORM_BUFFER, 0);
                gl.GetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &paletteAlign);
                paletteAlign = std::max<GLint>(paletteAlign, 16);
                paletteHead = 0, paletteLast = -1;
            }
            return l;
        }

        bool load()
        {
            if (!loaded && !gl.load())
                return false;
            loaded = true;
            return true;
        }

        GLuint link(GLuint vs, GLuint fs)
        {
            const GLuint p = gl.CreateProgram();
            gl.AttachShader(p, vs);
            gl.AttachShader(p, fs);
            gl.LinkProgram(p);
            gl.DeleteShader(vs);
            gl.DeleteShader(fs);
            GLint ok = 0;
            gl.GetProgramiv(p, GL_LINK_STATUS, &ok);
            if (!ok)
            {
                char log[2048] = {};
                gl.GetProgramInfoLog(p, sizeof(log), nullptr, log);
                std::fprintf(stderr, "[rwrender] link: %s\n", log);
                gl.DeleteProgram(p);
                return 0;
            }
            return p;
        }

        uint32_t initDraw(bool es, const std::string &fragment)
        {
            if (!load())
                return 0;
            // FNear: gl_ClipDistance (GL 3.0; GLES with EXT_clip_cull_distance, else those objects go to the CPU)
            clipDistance = es ? 0 : 2;
            GLint extensions = 0;
            gl.GetIntegerv(0x821D /* GL_NUM_EXTENSIONS */, &extensions);
            for (GLint i = 0; i < extensions && !clipDistance; ++i)
                if (const GLubyte *e = gl.GetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)))
                    clipDistance = std::strcmp(reinterpret_cast<const char *>(e), "GL_EXT_clip_cull_distance") ? 0 : 1;
            drawProgram = link(compile(GL_VERTEX_SHADER, vertexShader(es, false, clipDistance)), compile(GL_FRAGMENT_SHADER, fragment));
            if (drawProgram)
                drawLoc = locations(drawProgram);
            rwobj::g_gpuNear.store(drawProgram ? clipDistance : 0);
            static const char *kLevels[] = {"no", "when every w >= 1 (GLES)", "yes"};
            std::fprintf(stderr, "[rwrender] w planes cut by the GPU (gl_ClipDistance): %s\n", kLevels[drawProgram ? clipDistance : 0]);
            return drawProgram;
        }

        bool init(bool es)
        {
            if (!load())
                return false;
            const GLuint vs = compile(GL_VERTEX_SHADER, vertexShader(es, true, 0));
            const GLuint fs = compile(GL_FRAGMENT_SHADER, prefix(es, true) + kFragmentBody);
            program = gl.CreateProgram();
            gl.AttachShader(program, vs);
            gl.AttachShader(program, fs);
            const char *varyings[] = {"vScreen", "vColor", "vTex", "vFog"};
            gl.TransformFeedbackVaryings(program, 4, varyings, GL_INTERLEAVED_ATTRIBS);
            gl.LinkProgram(program);
            gl.DeleteShader(vs);
            gl.DeleteShader(fs);
            GLint ok = 0;
            gl.GetProgramiv(program, GL_LINK_STATUS, &ok);
            if (!ok)
            {
                char log[2048] = {};
                gl.GetProgramInfoLog(program, sizeof(log), nullptr, log);
                std::fprintf(stderr, "[rwrender] link: %s\n", log);
                return false;
            }
            loc = locations(program);
            gl.GenBuffers(1, &feedback);
            if (gl.GetQueryObjectui64v)
            {
                gl.GenQueries(1, &query);
                gl.GetError();
                gl.BeginQuery(kTimeElapsed, query);
                gl.EndQuery(kTimeElapsed);
                timer = gl.GetError() == GL_NO_ERROR;
            }
            ready = gl.GetError() == GL_NO_ERROR;
            return ready;
        }

        // the vertex layout of the bound VBO in the bound vertex array: position 3, UV 2, colour 4, normal 3; skinned:
        // weights 4 and bone numbers 4 (integers)
        void attributes(bool skin)
        {
            const GLsizei stride = static_cast<GLsizei>((skin ? kSkinFloats : kFloats) * sizeof(float));
            const int sizes[5] = {3, 2, 4, 3, 4}, offsets[6] = {0, 3, 5, 9, 12, 16};
            for (GLuint a = 0; a < (skin ? 5u : 4u); ++a)
            {
                gl.VertexAttribPointer(a, sizes[a], GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void *>(static_cast<uintptr_t>(offsets[a] * sizeof(float))));
                gl.EnableVertexAttribArray(a);
            }
            if (skin)
            {
                gl.VertexAttribIPointer(5, 4, GL_UNSIGNED_INT, stride, reinterpret_cast<const void *>(static_cast<uintptr_t>(offsets[5] * sizeof(float))));
                gl.EnableVertexAttribArray(5);
            }
        }

        void evict()
        {
            for (auto &[key, mesh] : meshes)
            {
                gl.DeleteBuffers(1, &mesh.vbo);
                gl.DeleteVertexArrays(1, &mesh.vao);
            }
            meshes.clear();
            meshBytes = 0;
        }

        Mesh stream; // the vertices of objects without a lasting mesh, sent at each draw

        // persistent: kept in a VBO of its own under its key, else streamed through one shared VBO; skin: the
        // weights of a skinned token's mesh (gs_rw_object.h, g_meshSkin), always persistent
        // xd: a G3xd pass's (FXd): F in the colour's x, the bone flags in the bones' x; strip: drawn as the tag's strip,
        // with a copy of the vertex before each one with the ADC (two degenerate triangles in place of the one it skips)
        const Mesh &mesh(const uint8_t *verts, uint32_t nVerts, uint64_t source, bool persistent = true, const float *skin = nullptr,
                         bool xd = false, bool strip = false)
        {
            uint64_t key = 0;
            const uint32_t floats = skin ? kSkinFloats : kFloats;
            if (persistent)
            {
                key = (source ? source : hashBytes(verts, nVerts * sizeof(rwobj::RwObjectVertex))) ^ (static_cast<uint64_t>(nVerts) << 48) ^
                      (skin ? 1ull << 41 : 0ull) ^ (xd ? 1ull << 42 : 0ull) ^ (strip ? 1ull << 43 : 0ull);
                if (auto it = meshes.find(key); it != meshes.end())
                {
                    ++stats.meshHits;
                    return it->second;
                }
                ++stats.meshMisses;
                if (meshBytes > kMeshBudget)
                    evict();
            }
            // per vertex: position 3, UV 2, colour 4, normal 3 (skinned: weights 4, bone numbers 4)
            staging.clear();
            for (uint32_t k = 0; k < nVerts; ++k)
            {
                const auto put = [&](uint32_t v)
                {
                    rwobj::RwObjectVertex in;
                    std::memcpy(&in, verts + v * sizeof(in), sizeof(in));
                    staging.resize(staging.size() + floats);
                    float *o = staging.data() + staging.size() - floats;
                    std::memcpy(o, in.pos, 12), std::memcpy(o + 3, in.uv, 8), std::memcpy(o + 5, in.col, 16), std::memcpy(o + 9, in.nrm, 12);
                    if (xd)
                        o[5] = static_cast<float>((rwobj::xdW(in) >> 4) & 0xFFu), o[6] = o[7] = o[8] = 0.0f;
                    if (skin)
                    {
                        std::memcpy(o + 12, skin + 4u * v, 16);
                        uint32_t flags = v == 0u ? 16u : 0u;
                        for (int b = 0; b < 4; ++b)
                        {
                            uint32_t raw;
                            std::memcpy(&raw, skin + 4u * v + b, 4);
                            flags |= (raw & 0xFFFFu) ? 1u << b : 0u;
                            raw = (raw & 0x3FFu) >> 2; // the row offset in a 10-bit VU address
                            std::memcpy(o + 16 + b, &raw, 4);
                        }
                        if (xd)
                        {
                            uint32_t x;
                            std::memcpy(&x, o + 16, 4);
                            x |= flags << 16;
                            std::memcpy(o + 16, &x, 4);
                        }
                    }
                };
                rwobj::RwObjectVertex in;
                std::memcpy(&in, verts + k * sizeof(in), sizeof(in));
                if (strip && k >= 2u && (rwobj::xdW(in) & 0x8000u))
                    put(k - 1u);
                put(k);
            }
            const uint32_t count = static_cast<uint32_t>(staging.size() / floats);
            Mesh m;
            m.bounds = MeshBounds{};
            for (uint32_t k = 0; k < count; ++k)
            {
                const float *o = staging.data() + k * floats;
                for (int i = 0; i < 3; ++i)
                    m.bounds.lo[i] = std::min(m.bounds.lo[i], o[i]), m.bounds.hi[i] = std::max(m.bounds.hi[i], o[i]);
                for (int i = 0; i < 2; ++i)
                    m.bounds.uvLo[i] = std::min(m.bounds.uvLo[i], o[3 + i]), m.bounds.uvHi[i] = std::max(m.bounds.uvHi[i], o[3 + i]);
            }
            m.nVerts = count;
            const GLsizeiptr bytes = static_cast<GLsizeiptr>(staging.size() * sizeof(float));
            if (!persistent)
            {
                const bool fresh = !stream.vao;
                if (fresh)
                {
                    gl.GenVertexArrays(1, &stream.vao);
                    gl.GenBuffers(1, &stream.vbo);
                }
                m.vao = stream.vao, m.vbo = stream.vbo;
                stream = m;
                gl.BindVertexArray(stream.vao);
                gl.BindBuffer(GL_ARRAY_BUFFER, stream.vbo);
                gl.BufferData(GL_ARRAY_BUFFER, bytes, staging.data(), GL_STREAM_DRAW);
                if (fresh)
                    attributes(false);
                gl.BindVertexArray(0);
                ++stats.streamed;
                return stream;
            }
            gl.GenVertexArrays(1, &m.vao);
            gl.BindVertexArray(m.vao);
            gl.GenBuffers(1, &m.vbo);
            gl.BindBuffer(GL_ARRAY_BUFFER, m.vbo);
            gl.BufferData(GL_ARRAY_BUFFER, bytes, staging.data(), GL_STATIC_DRAW);
            attributes(skin != nullptr);
            gl.BindVertexArray(0);
            stats.uploadBytes += static_cast<uint64_t>(bytes);
            meshBytes += static_cast<uint64_t>(bytes);
            stats.meshes = meshes.size() + 1u;
            return meshes.emplace(key, m).first->second;
        }

        void uniforms(const uint8_t *packet, const rwobj::RwObjectHeader &h, const Locations &loc)
        {
            gl.Uniform4fv(loc.mat, 4, &h.m[0][0]);
            gl.Uniform4fv(loc.off, 1, h.off);
            gl.Uniform4fv(loc.scale, 1, h.scale);
            gl.Uniform2f(loc.fog, h.fog[0], h.fog[1]);
            gl.Uniform1i(loc.lit, (h.flags & rwobj::FLit) != 0u);
            gl.Uniform1i(loc.fogOn, (h.flags & rwobj::FFog) != 0u);
            gl.Uniform1i(loc.scaleUnlit, (h.flags & (rwobj::FMesh | rwobj::FLit)) == rwobj::FMesh);
            gl.Uniform1i(loc.clip, (h.flags & rwobj::FClip) != 0u);
            const rwobj::RwObjectEnv *env = rwobj::env(packet, h);
            gl.Uniform1i(loc.env, env != nullptr);
            if (env)
                gl.Uniform4fv(loc.envRow, 4, &env->row[0][0]);
            const rwobj::RwObjectUva *ua = rwobj::uva(packet, h);
            gl.Uniform1i(loc.uva, ua != nullptr);
            if (ua)
                gl.Uniform4fv(loc.uvaRow, 3, &ua->row[0][0]);
            const rwobj::RwObjectPlanes *wp = rwobj::planes(packet, h);
            gl.Uniform1i(loc.near, wp != nullptr);
            if (wp)
                gl.Uniform2f(loc.wPlanes, wp->a, wp->b);
            const rwobj::RwObjectXd *xd = rwobj::xd(packet, h);
            gl.Uniform1i(loc.xd, xd != nullptr);
            gl.Uniform1i(loc.xdEnv, xd && (h.flags & rwobj::FXdEnv));
            if (xd)
            {
                gl.Uniform1i(loc.xdBones, static_cast<GLint>(xd->maxBones));
                gl.Uniform4fv(loc.xdBase, 1, xd->base);
                gl.Uniform4fv(loc.xdCap, 1, xd->cap);
                gl.Uniform4fv(loc.xdLight, 4, &xd->light[0][0]);
                gl.Uniform4fv(loc.xdRow, 3, &xd->rows[0][0]);
                gl.Uniform4fv(loc.xdEnvU, 1, xd->envU);
                gl.Uniform4fv(loc.xdEnvV, 1, xd->envV);
                gl.Uniform4fv(loc.xdEnvK, 1, xd->envK);
                gl.Uniform1f(loc.xdEnvA, xd->envA);
            }
            const bool skin = (h.flags & rwobj::FSkin) != 0u;
            gl.Uniform1i(loc.skin, skin);
            const rwobj::RwObjectBone *bones = skin ? rwobj::bones(packet, h) : nullptr;
            const size_t boneBytes = bones ? h.bones * sizeof(rwobj::RwObjectBone) : 0u;
            if (bones && (paletteLast < 0 || paletteBones.size() != boneBytes || std::memcmp(paletteBones.data(), bones, boneBytes)))
            {
                // per bone, the x, y, z lanes of its 4 rows (the shader's uBone)
                for (uint32_t b = 0; b < h.bones; ++b)
                    for (int i = 0; i < 3; ++i)
                        for (int r = 0; r < 4; ++r)
                            paletteData[3u * b + i][r] = bones[b].row[r][i];
                const GLsizeiptr slot = (static_cast<GLsizeiptr>(sizeof(paletteData)) + paletteAlign - 1) / paletteAlign * paletteAlign;
                GLbitfield access = GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT;
                if (paletteHead + slot > kPaletteRing)
                    paletteHead = 0, access = GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT;
                const GLsizeiptr bytes = static_cast<GLsizeiptr>(h.bones * 3u * 16u);
                gl.BindBuffer(GL_UNIFORM_BUFFER, palette);
                if (void *p = gl.MapBufferRange(GL_UNIFORM_BUFFER, paletteHead, bytes, access))
                {
                    std::memcpy(p, paletteData, static_cast<size_t>(bytes));
                    gl.UnmapBuffer(GL_UNIFORM_BUFFER);
                }
                gl.BindBuffer(GL_UNIFORM_BUFFER, 0);
                paletteLast = paletteHead;
                paletteHead += slot;
                paletteBones.assign(reinterpret_cast<const uint8_t *>(bones), reinterpret_cast<const uint8_t *>(bones) + boneBytes);
            }
            gl.BindBufferRange(GL_UNIFORM_BUFFER, kPaletteBinding, palette, bones ? paletteLast : 0, sizeof(paletteData));
            gl.Uniform1i(loc.lights, static_cast<GLint>(h.nLights));
            if (!h.nLights)
                return;
            GLint types[kMaxLights];
            float colour[kMaxLights][4], vec[kMaxLights][4];
            const uint8_t *at = packet + 16u + sizeof(rwobj::RwObjectHeader);
            for (uint32_t i = 0; i < h.nLights; ++i)
            {
                rwobj::RwObjectLight l;
                std::memcpy(&l, at + i * sizeof(l), sizeof(l));
                types[i] = static_cast<GLint>(l.type);
                std::memcpy(colour[i], l.colour, 16), std::memcpy(vec[i], l.vec, 16);
            }
            gl.Uniform1iv(loc.type, static_cast<GLsizei>(h.nLights), types);
            gl.Uniform4fv(loc.colour, static_cast<GLsizei>(h.nLights), &colour[0][0]);
            gl.Uniform4fv(loc.vec, static_cast<GLsizei>(h.nLights), &vec[0][0]);
        }

        bool transform(const uint8_t *packet, const rwobj::RwObjectHeader &h, std::vector<GSVertex> &out, uint64_t source)
        {
            if (!ready || h.nLights > kMaxLights || !h.nVerts)
                return false;
            const uint8_t *verts = rwobj::vertexData(packet, h);
            const float *skin = skinOf(h);
            if (!verts || ((h.flags & rwobj::FSkin) && !skin))
                return false;
            const Mesh &m = mesh(verts, h.nVerts, (h.flags & rwobj::FMesh) ? h.source | (1ull << 40) : source, true, skin, (h.flags & rwobj::FXd) != 0u);
            gl.UseProgram(program);
            uniforms(packet, h, loc);
            const size_t bytes = static_cast<size_t>(h.nVerts) * kOutFloats * sizeof(float);
            gl.BindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, feedback);
            if (bytes > feedbackBytes)
            {
                feedbackBytes = std::max<size_t>(bytes, 64u << 10);
                gl.BufferData(GL_TRANSFORM_FEEDBACK_BUFFER, static_cast<GLsizeiptr>(feedbackBytes), nullptr, GL_STREAM_READ);
            }
            gl.BindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, feedback);
            gl.BindVertexArray(m.vao);
            gl.Enable(GL_RASTERIZER_DISCARD);
            if (timer)
                gl.BeginQuery(kTimeElapsed, query);
            gl.BeginTransformFeedback(GL_POINTS);
            gl.DrawArrays(GL_POINTS, 0, static_cast<GLsizei>(h.nVerts));
            gl.EndTransformFeedback();
            if (timer)
                gl.EndQuery(kTimeElapsed);
            gl.Disable(GL_RASTERIZER_DISCARD);
            gl.BindVertexArray(0);
            const auto *f = static_cast<const float *>(gl.MapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, static_cast<GLsizeiptr>(bytes), GL_MAP_READ_BIT));
            if (!f)
                return false;
            out.resize(h.nVerts);
            for (uint32_t k = 0; k < h.nVerts; ++k, f += kOutFloats)
            {
                GSVertex &o = out[k];
                o = GSVertex{};
                o.x = f[0], o.y = f[1], o.z = static_cast<double>(f[2]);
                o.r = static_cast<uint8_t>(f[3]), o.g = static_cast<uint8_t>(f[4]), o.b = static_cast<uint8_t>(f[5]), o.a = static_cast<uint8_t>(f[6]);
                o.s = f[7], o.t = f[8], o.q = f[9];
                o.fog = static_cast<uint8_t>(f[10]);
            }
            gl.UnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER);
            gl.BindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, 0);
            if (timer)
            {
                uint64_t ns = 0;
                gl.GetQueryObjectui64v(query, kQueryResult, &ns);
                stats.gpuNs += ns;
                ++stats.timedDraws;
            }
            ++stats.draws;
            stats.vertices += h.nVerts;
            return true;
        }

        const Mesh *current = nullptr; // prepare()'s mesh, bound by bindDraw()
        int clipDistance = 0;          // the draw program writes gl_ClipDistance (rwobj::g_gpuNear's levels)
        bool clipEnabled = false;      // GL_CLIP_DISTANCE0 / 1 on (FNear's draw, until endDraw)
        MeshBounds skinned;            // prepare()'s bounds of a skinned token
        MeshBounds envBounds;          // prepare()'s bounds of an environment map pass (FEnv) or a UV transform (FUva)

        // the weights of a skinned token's mesh (nullptr: not skinned, or unknown)
        static const float *skinOf(const rwobj::RwObjectHeader &h)
        {
            return (h.flags & rwobj::FSkin) && rwobj::g_meshSkin && h.bones && h.bones <= rwobj::kMaxBones ? rwobj::g_meshSkin(h.source, h.nVerts)
                                                                                                         : nullptr;
        }

        // the extent of a skinned token: the mesh's (before the skinning) through every bone of the palette. A
        // vertex is a blend of its bones' transforms of its position, inside their hull when its weights sum to 1:
        // the extent is widened by a margin for the rounding of the weights (their low bits hold the bones).
        void skinBounds(const uint8_t *packet, const rwobj::RwObjectHeader &h, const MeshBounds &mesh)
        {
            skinned = mesh;
            for (int i = 0; i < 3; ++i)
                skinned.lo[i] = 3.4e38f, skinned.hi[i] = -3.4e38f;
            const rwobj::RwObjectBone *bones = rwobj::bones(packet, h);
            for (uint32_t b = 0; b < h.bones; ++b)
                for (uint32_t c = 0; c < 8u; ++c)
                {
                    const float p[3] = {(c & 1u) ? mesh.hi[0] : mesh.lo[0], (c & 2u) ? mesh.hi[1] : mesh.lo[1], (c & 4u) ? mesh.hi[2] : mesh.lo[2]};
                    for (int i = 0; i < 3; ++i)
                    {
                        const float v = bones[b].row[3][i] + bones[b].row[0][i] * p[0] + bones[b].row[1][i] * p[1] + bones[b].row[2][i] * p[2];
                        skinned.lo[i] = std::min(skinned.lo[i], v), skinned.hi[i] = std::max(skinned.hi[i], v);
                    }
                }
            for (int i = 0; i < 3; ++i)
            {
                const float margin = 0.01f * (skinned.hi[i] - skinned.lo[i]) + 1e-3f;
                skinned.lo[i] -= margin, skinned.hi[i] += margin;
            }
        }

        const MeshBounds *prepare(const uint8_t *packet, const rwobj::RwObjectHeader &h, uint64_t source)
        {
            current = nullptr;
            if (!drawProgram || h.nLights > kMaxLights || !h.nVerts || ((h.flags & rwobj::FNear) && !clipDistance))
                return nullptr;
            const uint8_t *verts = rwobj::vertexData(packet, h);
            const float *skin = skinOf(h);
            if (!verts || ((h.flags & rwobj::FSkin) && !skin))
                return nullptr;
            // with the guest meshes (PS2X_RWGPU=2) only tokens keep a mesh: the others are mostly skinned, new each image
            const bool token = (h.flags & rwobj::FMesh) != 0u;
            const bool xd = (h.flags & rwobj::FXd) != 0u;
            current = &mesh(verts, h.nVerts, token ? h.source | (1ull << 40) : source, token || !rwobj::g_findMesh, skin, xd, xd);
            const MeshBounds *b = &current->bounds;
            if (skin)
                skinBounds(packet, h, current->bounds), b = &skinned;
            if (const rwobj::RwObjectUva *ua = rwobj::uva(packet, h))
            {
                // the UV pass on the corners of the mesh's UV range (affine)
                envBounds = *b;
                for (int i = 0; i < 2; ++i)
                {
                    envBounds.uvLo[i] = 3.4e38f, envBounds.uvHi[i] = -3.4e38f;
                    for (int c = 0; c < 4; ++c)
                    {
                        const float u = (c & 1) ? b->uvHi[0] : b->uvLo[0], v = (c & 2) ? b->uvHi[1] : b->uvLo[1];
                        const float x = (ua->row[2][i] + ua->row[0][i] * u) + ua->row[1][i] * v;
                        envBounds.uvLo[i] = std::min(envBounds.uvLo[i], x), envBounds.uvHi[i] = std::max(envBounds.uvHi[i], x);
                    }
                }
                b = &envBounds;
            }
            if (const rwobj::RwObjectEnv *env = rwobj::env(packet, h))
            {
                // the UVs of the environment pass: (rows . n) - row 3 for any normal of length up to 1.05 (the
                // guest's are 8-bit fixed point), times -row 3.zw
                envBounds = *b;
                for (int i = 0; i < 2; ++i)
                {
                    const float r = 1.05f * std::sqrt(env->row[0][i] * env->row[0][i] + env->row[1][i] * env->row[1][i] + env->row[2][i] * env->row[2][i]);
                    const float a = (-r - env->row[3][i]) * -env->row[3][2 + i], z = (r - env->row[3][i]) * -env->row[3][2 + i];
                    envBounds.uvLo[i] = std::min(a, z), envBounds.uvHi[i] = std::max(a, z);
                }
                b = &envBounds;
            }
            if (const rwobj::RwObjectXd *x = rwobj::xd(packet, h); x && (h.flags & rwobj::FXdEnv))
            {
                // the environment map pass: row . n - w for any normal of length up to 1.05
                envBounds = *b;
                const float *row[2] = {x->envU, x->envV};
                for (int i = 0; i < 2; ++i)
                {
                    const float r = 1.05f * std::sqrt(row[i][0] * row[i][0] + row[i][1] * row[i][1] + row[i][2] * row[i][2]);
                    envBounds.uvLo[i] = -row[i][3] - r, envBounds.uvHi[i] = -row[i][3] + r;
                }
                b = &envBounds;
            }
            return b;
        }

        uint32_t bindDraw(const uint8_t *packet, const rwobj::RwObjectHeader &h, const float target[4], float zScale)
        {
            if (!current)
                return 0;
            gl.UseProgram(drawProgram);
            uniforms(packet, h, drawLoc);
            gl.Uniform4fv(drawLoc.target, 1, target);
            gl.Uniform1f(drawLoc.zScale, zScale);
            const bool clip = (h.flags & rwobj::FNear) != 0u;
            if (clip != clipEnabled)
                for (GLenum plane : {0x3000u, 0x3001u}) // GL_CLIP_DISTANCE0, 1
                    clip ? gl.Enable(plane) : gl.Disable(plane);
            clipEnabled = clip;
            gl.BindVertexArray(current->vao);
            ++stats.draws;
            stats.vertices += h.nVerts;
            return (h.flags & rwobj::FXd) ? current->nVerts : h.nVerts; // FXd: the strip with its ADC copies
        }
    };

    ObjectRenderer::ObjectRenderer() : m(std::make_unique<Impl>()) {}
    ObjectRenderer::~ObjectRenderer()
    {
        if (m->ready)
        {
            m->evict();
            m->gl.DeleteBuffers(1, &m->feedback);
            if (m->palette)
                m->gl.DeleteBuffers(1, &m->palette), m->palette = 0;
            m->gl.DeleteProgram(m->program);
        }
        if (m->drawProgram)
        {
            m->evict();
            m->gl.DeleteProgram(m->drawProgram);
            if (m->palette)
                m->gl.DeleteBuffers(1, &m->palette), m->palette = 0;
            if (m->query)
                m->gl.DeleteQueries(1, &m->query);
        }
    }
    bool ObjectRenderer::init(bool es) { return m->init(es); }
    bool ObjectRenderer::transform(const uint8_t *packet, const rwobj::RwObjectHeader &h, std::vector<GSVertex> &verts, uint64_t source)
    {
        return m->transform(packet, h, verts, source);
    }
    uint32_t ObjectRenderer::initDraw(bool es, const std::string &fragment) { return m->initDraw(es, fragment); }
    const MeshBounds *ObjectRenderer::prepare(const uint8_t *packet, const rwobj::RwObjectHeader &h, uint64_t source)
    {
        return m->prepare(packet, h, source);
    }
    uint32_t ObjectRenderer::bindDraw(const uint8_t *packet, const rwobj::RwObjectHeader &h, const float target[4], float zScale)
    {
        return m->bindDraw(packet, h, target, zScale);
    }
    void ObjectRenderer::endDraw()
    {
        if (m->clipEnabled)
            for (GLenum plane : {0x3000u, 0x3001u})
                m->gl.Disable(plane);
        m->clipEnabled = false;
    }
    const MeshBounds *ObjectRenderer::skinnedBounds(const uint8_t *packet, const rwobj::RwObjectHeader &h)
    {
        const auto *v = reinterpret_cast<const rwobj::RwObjectVertex *>(rwobj::vertexData(packet, h));
        if (!v || !Impl::skinOf(h))
            return nullptr;
        MeshBounds mesh;
        for (uint32_t k = 0; k < h.nVerts; ++k)
            for (int i = 0; i < 3; ++i)
                mesh.lo[i] = std::min(mesh.lo[i], v[k].pos[i]), mesh.hi[i] = std::max(mesh.hi[i], v[k].pos[i]);
        m->skinBounds(packet, h, mesh);
        return &m->skinned;
    }
    const ObjectRenderer::Stats &ObjectRenderer::stats() const { return m->stats; }
    void ObjectRenderer::resetStats()
    {
        const uint64_t meshes = m->stats.meshes;
        m->stats = Stats{};
        m->stats.meshes = meshes;
    }
}
