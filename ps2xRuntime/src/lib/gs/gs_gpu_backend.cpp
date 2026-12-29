// buzz-native: OpenGL GS backend, see gs_gpu_backend.h.
//
// Pixel pipeline (fragment shader) follows GSCpuBackend's: texel fetch with the GS wrap modes and the same bilinear
// weights, texture function, alpha test, then the GS blend equation mapped onto dual-source blending (the second
// output carries As/128 or FIX/128). The alpha test's AFAIL modes are two passes (passing fragments, then failing
// ones with the depth and/or colour writes AFAIL allows). Depth is a float buffer holding z / zmax of the Z format.
// Textures are decoded from VRAM on the CPU (GSCpuBackend::DecodeTexture) and cached; a cached texture is valid while
// the generation counters of the VRAM pages it was decoded from are unchanged (an upload bumps a page's generation
// only when its content really changed: RenderWare re-uploads the same textures every frame).
#include "runtime/gs/gs_gpu_backend.h"
#include "gl_count.h"
#include "runtime/gs/gs_rw_object.h"
#include "../rw/rw_render.h"
#include "../rw/draw_merge.h"
#include "../rw/rw_raster.h"
#include "../rw/rw_only.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"

#if defined(__ANDROID__)
// Android: GLES 3 through EGL (raylib's context is EGL); the entry points come from eglGetProcAddress
#define BUZZ_GS_EGL 1
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#define GL_SRC1_ALPHA GL_SRC1_ALPHA_EXT
#define GL_ONE_MINUS_SRC1_ALPHA GL_ONE_MINUS_SRC1_ALPHA_EXT
#define GL_LAST_VERTEX_CONVENTION 0x8E4E
typedef void(GL_APIENTRYP PFNGLPROVOKINGVERTEXPROC)(GLenum mode);
#else
#define BUZZ_GS_EGL 0
#include <GL/glcorearb.h>
#endif

#include <algorithm>
#include <map>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <future>
#include <mutex>
#include <thread>
#include <pthread.h>
#include <set>
#include <string>

namespace
{
    bool mapUnsync(); // PS2X_GL_MAP_UNSYNC, defined with the public interface
}
#include <unordered_map>
#include <vector>

extern "C"
{
    struct GLFWwindow;
    GLFWwindow *glfwGetCurrentContext(void);
    void glfwMakeContextCurrent(GLFWwindow *window);
    GLFWwindow *glfwCreateWindow(int width, int height, const char *title, void *monitor, GLFWwindow *share);
    void glfwWindowHint(int hint, int value);
    void glfwDefaultWindowHints(void);
    void *glfwGetProcAddress(const char *name);
    int glfwGetWindowAttrib(GLFWwindow *window, int attrib);
}

namespace buzz
{
    extern std::atomic<uint64_t> g_gsFinishCount;
    std::atomic<int> g_gsSpecActive{-1}; // PS2X_GS_SPEC: specialised programs in use (ps2_mali_counters.cpp), -1 never on
    extern std::atomic<uint64_t> g_gsBusyNs;
    // buzz-native: GPU time of the backend's draws while g_gsGpuTimer is set (GL_TIME_ELAPSED around each batch, desktop
    // GL only, results collected when the queue is idle; used by gsreplay --gpu; uploads and copies not included)
    std::atomic<bool> g_gsGpuTimer{false};
    std::atomic<uint64_t> g_gsGpuTimeNs{0}, g_gsGpuTimeStretches{0};
}

namespace
{
    constexpr int kGlfwVisible = 0x00020004, kGlfwFocused = 0x00020001, kGlfwFocusOnShow = 0x0002000C;
    constexpr int kGlfwContextMajor = 0x00022002, kGlfwContextMinor = 0x00022003, kGlfwForwardCompat = 0x00022006;
    constexpr int kGlfwProfile = 0x00022008, kGlfwClientApi = 0x00022001, kGlfwCreationApi = 0x0002200B;
    constexpr int kGlfwOpenGlEsApi = 0x00030002, kGlfwEglContextApi = 0x00036002;

    void *glProc(const char *name)
    {
#if BUZZ_GS_EGL
        if (void *p = reinterpret_cast<void *>(eglGetProcAddress(name)))
            return p;
        static void *lib = dlopen("libGLESv3.so", RTLD_NOW | RTLD_LOCAL);
        return lib ? dlsym(lib, name) : nullptr;
#else
        return glfwGetProcAddress(name);
#endif
    }

    // ---- OpenGL entry points (loaded through GLFW, or EGL on Android, named without the gl prefix); the subset
    // common to OpenGL 3.3 core and OpenGL ES 3.0, plus the optional ones (null when missing) ----
    struct GlApi
    {
#define BUZZ_GL_FUNCS(X)                                                                                          \
    X(PFNGLGETERRORPROC, GetError)                                                                                \
    X(PFNGLGENTEXTURESPROC, GenTextures)                                                                          \
    X(PFNGLDELETETEXTURESPROC, DeleteTextures)                                                                    \
    X(PFNGLBINDTEXTUREPROC, BindTexture)                                                                          \
    X(PFNGLTEXIMAGE2DPROC, TexImage2D)                                                                            \
    X(PFNGLTEXSUBIMAGE2DPROC, TexSubImage2D)                                                                      \
    X(PFNGLCOPYTEXSUBIMAGE2DPROC, CopyTexSubImage2D)                                                                \
    X(PFNGLBLITFRAMEBUFFERPROC, BlitFramebuffer)                                                                  \
    X(PFNGLTEXPARAMETERIPROC, TexParameteri)                                                                      \
    X(PFNGLACTIVETEXTUREPROC, ActiveTexture)                                                                      \
    X(PFNGLGENSAMPLERSPROC, GenSamplers)                                                                          \
    X(PFNGLSAMPLERPARAMETERIPROC, SamplerParameteri)                                                              \
    X(PFNGLBINDSAMPLERPROC, BindSampler)                                                                          \
    X(PFNGLPIXELSTOREIPROC, PixelStorei)                                                                          \
    X(PFNGLGENFRAMEBUFFERSPROC, GenFramebuffers)                                                                  \
    X(PFNGLDELETEFRAMEBUFFERSPROC, DeleteFramebuffers)                                                            \
    X(PFNGLBINDFRAMEBUFFERPROC, BindFramebuffer)                                                                  \
    X(PFNGLFRAMEBUFFERTEXTURE2DPROC, FramebufferTexture2D)                                                        \
    X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, CheckFramebufferStatus)                                                    \
    X(PFNGLGENBUFFERSPROC, GenBuffers)                                                                            \
    X(PFNGLBINDBUFFERPROC, BindBuffer)                                                                            \
    X(PFNGLBUFFERDATAPROC, BufferData)                                                                            \
    X(PFNGLBUFFERSUBDATAPROC, BufferSubData)                                                                      \
    X(PFNGLMAPBUFFERRANGEPROC, MapBufferRange)                                                                    \
    X(PFNGLUNMAPBUFFERPROC, UnmapBuffer)                                                                          \
    X(PFNGLGENVERTEXARRAYSPROC, GenVertexArrays)                                                                  \
    X(PFNGLBINDVERTEXARRAYPROC, BindVertexArray)                                                                  \
    X(PFNGLVERTEXATTRIBPOINTERPROC, VertexAttribPointer)                                                          \
    X(PFNGLENABLEVERTEXATTRIBARRAYPROC, EnableVertexAttribArray)                                                  \
    X(PFNGLCREATESHADERPROC, CreateShader)                                                                        \
    X(PFNGLSHADERSOURCEPROC, ShaderSource)                                                                        \
    X(PFNGLCOMPILESHADERPROC, CompileShader)                                                                      \
    X(PFNGLGETSHADERIVPROC, GetShaderiv)                                                                          \
    X(PFNGLGETSHADERINFOLOGPROC, GetShaderInfoLog)                                                                \
    X(PFNGLCREATEPROGRAMPROC, CreateProgram)                                                                      \
    X(PFNGLATTACHSHADERPROC, AttachShader)                                                                        \
    X(PFNGLLINKPROGRAMPROC, LinkProgram)                                                                          \
    X(PFNGLGETPROGRAMIVPROC, GetProgramiv)                                                                        \
    X(PFNGLGETPROGRAMINFOLOGPROC, GetProgramInfoLog)                                                              \
    X(PFNGLUSEPROGRAMPROC, UseProgram)                                                                            \
    X(PFNGLGETUNIFORMLOCATIONPROC, GetUniformLocation)                                                            \
    X(PFNGLUNIFORM1IPROC, Uniform1i)                                                                              \
    X(PFNGLUNIFORM1FPROC, Uniform1f)                                                                              \
    X(PFNGLUNIFORM2FPROC, Uniform2f)                                                                              \
    X(PFNGLUNIFORM2IPROC, Uniform2i)                                                                              \
    X(PFNGLUNIFORM3FPROC, Uniform3f)                                                                              \
    X(PFNGLUNIFORM4IPROC, Uniform4i)                                                                              \
    X(PFNGLBINDATTRIBLOCATIONPROC, BindAttribLocation)                                                            \
    X(PFNGLVIEWPORTPROC, Viewport)                                                                                \
    X(PFNGLSCISSORPROC, Scissor)                                                                                  \
    X(PFNGLENABLEPROC, Enable)                                                                                    \
    X(PFNGLDISABLEPROC, Disable)                                                                                  \
    X(PFNGLBLENDFUNCSEPARATEPROC, BlendFuncSeparate)                                                              \
    X(PFNGLBLENDEQUATIONSEPARATEPROC, BlendEquationSeparate)                                                      \
    X(PFNGLDEPTHFUNCPROC, DepthFunc)                                                                              \
    X(PFNGLDEPTHMASKPROC, DepthMask)                                                                              \
    X(PFNGLCOLORMASKPROC, ColorMask)                                                                              \
    X(PFNGLDRAWARRAYSPROC, DrawArrays)                                                                            \
    X(PFNGLREADPIXELSPROC, ReadPixels)                                                                            \
    X(PFNGLREADBUFFERPROC, ReadBuffer)                                                                            \
    X(PFNGLFINISHPROC, Finish)                                                                                    \
    X(PFNGLFLUSHPROC, Flush)                                                                                      \
    X(PFNGLGETSTRINGPROC, GetString)                                                                              \
    X(PFNGLBLENDCOLORPROC, BlendColor)                                                                            \
    X(PFNGLCLEARCOLORPROC, ClearColor)                                                                            \
    X(PFNGLCLEARPROC, Clear)                                                                                      \
    X(PFNGLFENCESYNCPROC, FenceSync)                                                                              \
    X(PFNGLCLIENTWAITSYNCPROC, ClientWaitSync)                                                                    \
    X(PFNGLDELETESYNCPROC, DeleteSync)
using BuzzGenQueries = void (*)(GLsizei, GLuint *);
using BuzzBeginQuery = void (*)(GLenum, GLuint);
using BuzzEndQuery = void (*)(GLenum);
using BuzzGetQueryObjectui64v = void (*)(GLuint, GLenum, uint64_t *);
#define BUZZ_GL_OPTIONAL_FUNCS(X)                                                                                 \
    X(PFNGLPROVOKINGVERTEXPROC, ProvokingVertex) /* desktop only (GLES: always the last vertex) */                \
    X(BuzzGenQueries, GenQueries) X(BuzzBeginQuery, BeginQuery) X(BuzzEndQuery, EndQuery)                        \
    X(BuzzGetQueryObjectui64v, GetQueryObjectui64v) /* timer queries: desktop GL only (g_gsGpuTimer) */
#define BUZZ_GL_DECLARE(type, name) type name = nullptr;
        BUZZ_GL_FUNCS(BUZZ_GL_DECLARE)
        BUZZ_GL_OPTIONAL_FUNCS(BUZZ_GL_DECLARE)
#undef BUZZ_GL_DECLARE
        bool load()
        {
            bool ok = true;
#define BUZZ_GL_LOAD(type, name)                                                                                  \
    name = buzz::glcount::wrap<__COUNTER__>(reinterpret_cast<type>(glProc("gl" #name)), "gl" #name);             \
    if (!name)                                                                                                    \
    {                                                                                                             \
        std::fprintf(stderr, "[gs-gpu] missing gl" #name "\n");                                                   \
        ok = false;                                                                                               \
    }
            BUZZ_GL_FUNCS(BUZZ_GL_LOAD)
#undef BUZZ_GL_LOAD
#define BUZZ_GL_LOAD_OPTIONAL(type, name) name = reinterpret_cast<type>(glProc("gl" #name));
            BUZZ_GL_OPTIONAL_FUNCS(BUZZ_GL_LOAD_OPTIONAL)
            if (!GetQueryObjectui64v) // GLES: EXT_disjoint_timer_query (PS2X_GS_GPU_TIMER)
                GetQueryObjectui64v = buzz::glcount::wrap<__COUNTER__>(reinterpret_cast<BuzzGetQueryObjectui64v>(glProc("glGetQueryObjectui64vEXT")), "glGetQueryObjectui64vEXT");
#undef BUZZ_GL_LOAD_OPTIONAL
            return ok;
        }
    } gl;

    // the context shared with the window, created by PrepareContext on the main thread
    std::mutex g_contextMutex;
    std::condition_variable g_contextCv;
    // PS2X_GL_ES=1 on the PC: the worker gets a GLES 3 context of its own (Mesa, through EGL), not shared with the
    // desktop GL window, so frames are presented through the CPU path
    bool g_unshared = false;
#if BUZZ_GS_EGL
    EGLDisplay g_eglDisplay = EGL_NO_DISPLAY;
    EGLContext g_eglContext = EGL_NO_CONTEXT;
    EGLSurface g_eglSurface = EGL_NO_SURFACE;
    bool contextReady() { return g_eglContext != EGL_NO_CONTEXT; }
    bool makeWorkerCurrent() { return eglMakeCurrent(g_eglDisplay, g_eglSurface, g_eglSurface, g_eglContext) == EGL_TRUE; }
#else
    GLFWwindow *g_shareWindow = nullptr;
    bool contextReady() { return g_shareWindow != nullptr; }
    bool makeWorkerCurrent()
    {
        glfwMakeContextCurrent(g_shareWindow);
        return true;
    }
#endif

    // shader sources are written for GLSL 3.30; GLSL ES 3.00 gets precisions, no noperspective (every vertex has
    // w = 1, so perspective-correct interpolation is the same) and dual-source outputs from EXT_blend_func_extended
    // (BUZZ_DUAL 0 without it: one output, the blend factor in its alpha, see setBlend)
    std::string shaderSource(const char *body, bool es, bool dual, const std::string &spec = {})
    {
        std::string header = es ? "#version 300 es\n" : "#version 330 core\n";
        if (es && dual)
            header += "#extension GL_EXT_blend_func_extended : require\n";
        if (es)
            header += "precision highp float;\nprecision highp int;\nprecision highp sampler2D;\n";
        header += es ? "#define NOPERSPECTIVE\n" : "#define NOPERSPECTIVE noperspective\n";
        header += dual ? "#define BUZZ_DUAL 1\n" : "#define BUZZ_DUAL 0\n";
        return header + spec + body;
    }

    const char *kVertexShader = R"(layout(location = 0) in vec3 aPos;   // x, y in render target pixels, z in [0, 1]
layout(location = 1) in vec4 aColor; // RGBA bytes, normalized
layout(location = 2) in vec3 aTex;   // S, T, Q (or texel U, V, 1)
layout(location = 3) in float aFog;  // fog byte, normalized
uniform vec2 uViewport;
NOPERSPECTIVE out vec3 vTex;
NOPERSPECTIVE out vec4 vColor;
NOPERSPECTIVE out float vFog;
flat out vec4 vFlat;
invariant gl_Position;
void main()
{
    gl_Position = vec4(aPos.x * 2.0 / uViewport.x - 1.0, aPos.y * 2.0 / uViewport.y - 1.0, aPos.z * 2.0 - 1.0, 1.0);
    vTex = aTex;
    vColor = aColor * 255.0;
    vFlat = aColor * 255.0;
    vFog = aFog * 255.0;
}
)";

    const char *kFragmentShader = R"(NOPERSPECTIVE in vec3 vTex;
NOPERSPECTIVE in vec4 vColor;
NOPERSPECTIVE in float vFog;
flat in vec4 vFlat;
uniform sampler2D uTex;
uniform sampler2D uDest;
#ifndef BUZZ_SPEC // PS2X_GS_SPEC=1: constants given by the program's state (specProgram)
uniform int uDate, uDatm;
uniform int uTme, uFst, uTfx, uTcc, uIip, uLinear, uFge, uFba, uPabe, uAtst, uAtPass;
#define uTexaMode uTexa.x
#define uFixOn (uFix >= 0.0)
#endif
uniform int uAref;
uniform ivec2 uTexSize;  // 1 << tw, 1 << th: the space the wrap modes work in
uniform ivec2 uTexLimit; // size of the bound texture
uniform ivec2 uTexScale; // render targets sampled as textures are stored at the internal scale (x, y)
uniform ivec4 uWrap;     // WMS, WMT
uniform ivec4 uRegion;   // MINU, MAXU, MINV, MAXV
uniform ivec4 uTexa;     // render target sampled in place as RGB24 (1) or RGBA16 (2): mode, TA0, TA1, AEM
uniform float uFix;      // FIX / 128 when the blend uses FIX, -1 for As
uniform vec3 uFogColor;
#if BUZZ_DUAL
layout(location = 0, index = 0) out vec4 oColor;
layout(location = 0, index = 1) out vec4 oFactor;
#else
out vec4 oColor;
uniform int uFactorInAlpha; // no dual source: the blend factor As / 128 replaces the stored alpha
#endif

int wrapc(int c, int size, int mode, int mn, int mx)
{
    if (mode == 0) return c & (size - 1);
    if (mode == 1) return clamp(c, 0, size - 1);
    if (mode == 2) return min(max(c, mn), mx);
    return (c & mn) | mx;
}
vec4 texelAt(int u, int v, ivec2 sub)
{
    u = wrapc(u, uTexSize.x, uWrap.x, uRegion.x, uRegion.y);
    v = wrapc(v, uTexSize.y, uWrap.y, uRegion.z, uRegion.w);
    vec4 t = texelFetch(uTex, clamp(ivec2(u, v), ivec2(0), uTexLimit - 1) * uTexScale + sub, 0) * 255.0;
    if (uTexaMode == 0) return t;
    // what a write-back then a CPU decode give: 5 bits per component kept, alpha from TEXA
    t = floor(t + 0.5);
    if (uTexaMode == 2) t.rgb = floor(t.rgb / 8.0) * 8.0;
    bool zero = all(equal(t.rgb, vec3(0.0)));
    t.a = uTexaMode == 2 && t.a >= 128.0 ? float(uTexa.z) : (uTexa.w != 0 && zero ? 0.0 : float(uTexa.y));
    return t;
}
vec4 texel(int u, int v) { return texelAt(u, v, uTexScale / 2); }
// a texel of the upscaled grid (q in fine texels)
vec4 fineTexel(ivec2 q)
{
    ivec2 coarse = ivec2(floor(vec2(q) / vec2(uTexScale)));
    return texelAt(coarse.x, coarse.y, q - coarse * uTexScale);
}
vec4 sampleTexture()
{
    float q = abs(vTex.z) > 1.0e-8 ? vTex.z : 1.0;
    vec2 uv = uFst != 0 ? vTex.xy : vTex.xy / q * vec2(uTexSize);
    // an RGB16 / RGB24 target is sampled like its native write-back: the centre of each texel, filtered natively
    if (uLinear == 0 && uTexaMode != 0)
        return texel(int(uv.x), int(uv.y));
    // PS2X_GS_HWLINEAR=1: the driver's bilinear filter (a GL_LINEAR sampler bound by flushBatch), for decoded RGBA
    // textures whose wrap modes GL has (repeat over the whole texture, clamp to its edge)
    if (uLinear == 2)
        return floor(texture(uTex, uv / vec2(uTexLimit)) * 255.0 + 0.5);
    if (uLinear == 0) // an upscaled render target is sampled at the fragment's own sub-texel
        return texelAt(int(uv.x), int(uv.y), min(ivec2(fract(uv) * vec2(uTexScale)), uTexScale - 1));
    if (uTexScale != ivec2(1) && uTexaMode == 0) // bilinear on the upscaled grid
    {
        vec2 fs = uv * vec2(uTexScale) - 0.5;
        ivec2 q0 = ivec2(floor(fs));
        vec2 ff = fs - vec2(q0);
        vec4 d00 = fineTexel(q0), d10 = fineTexel(q0 + ivec2(1, 0)), d01 = fineTexel(q0 + ivec2(0, 1)), d11 = fineTexel(q0 + ivec2(1, 1));
        vec4 ftop = (d10 - d00) * ff.x + d00, fbottom = (d11 - d01) * ff.x + d01;
        vec4 fvalue = (fbottom - ftop) * ff.y + ftop;
        return clamp(sign(fvalue) * floor(abs(fvalue) + 0.5), 0.0, 255.0);
    }
    vec2 s = uv - 0.5;
    ivec2 i0 = ivec2(floor(s));
    vec2 f = s - vec2(i0);
    vec4 c00 = texel(i0.x, i0.y), c10 = texel(i0.x + 1, i0.y), c01 = texel(i0.x, i0.y + 1), c11 = texel(i0.x + 1, i0.y + 1);
    vec4 top = (c10 - c00) * f.x + c00, bottom = (c11 - c01) * f.x + c01;
    vec4 value = (bottom - top) * f.y + top;
    return clamp(sign(value) * floor(abs(value) + 0.5), 0.0, 255.0);
}
bool alphaPasses(int a)
{
    if (uAtst == 0) return false;
    if (uAtst == 1) return true;
    if (uAtst == 2) return a < uAref;
    if (uAtst == 3) return a <= uAref;
    if (uAtst == 4) return a == uAref;
    if (uAtst == 5) return a >= uAref;
    if (uAtst == 6) return a > uAref;
    return a != uAref;
}
void main()
{
    if (uDate != 0)
    {
        float a = texelFetch(uDest, ivec2(gl_FragCoord.xy), 0).a * 255.0;
        if ((a >= 128.0) != (uDatm != 0)) discard;
    }
    vec4 c = floor(uIip != 0 ? vColor : vFlat);
    vec4 o = c;
    if (uTme != 0)
    {
        vec4 t = sampleTexture();
        if (uTfx == 0)
        {
            o.rgb = min(floor(t.rgb * c.rgb / 128.0), 255.0);
            o.a = uTcc != 0 ? min(floor(t.a * c.a / 128.0), 255.0) : c.a;
        }
        else if (uTfx == 1)
        {
            o.rgb = t.rgb;
            o.a = uTcc != 0 ? t.a : c.a;
        }
        else if (uTfx == 2)
        {
            o.rgb = min(floor(t.rgb * c.rgb / 128.0) + c.a, 255.0);
            o.a = uTcc != 0 ? min(t.a + c.a, 255.0) : c.a;
        }
        else
        {
            o.rgb = min(floor(t.rgb * c.rgb / 128.0) + c.a, 255.0);
            o.a = uTcc != 0 ? t.a : c.a;
        }
    }
    if (uFge != 0)
    {
        float fog = floor(vFog);
        o.rgb = floor(fog * o.rgb / 256.0) + floor((255.0 - fog) * uFogColor / 256.0);
    }
    bool pass = alphaPasses(int(o.a));
    if ((uAtPass == 1 && !pass) || (uAtPass == 2 && pass))
        discard;
    float alpha = uFba != 0 ? float(int(o.a) | 128) : o.a;
    oColor = vec4(o.rgb, alpha) / 255.0;
    float factor = uFixOn ? uFix : o.a / 128.0;
    if (uPabe != 0 && o.a < 128.0)
        factor = 1.0;
#if BUZZ_DUAL
    oFactor = vec4(0.0, 0.0, 0.0, factor);
#else
    if (uFactorInAlpha != 0)
        oColor.a = factor;
#endif
}
)";

    // PS2X_GS_GPU_TRIVIAL=N (measurement only, wrong picture): from N seconds after the first draw, the three
    // programs draw with this fragment shader instead (texture times colour, nothing of the GS pipeline): the most a
    // lighter fragment shader could give
    const char *kTrivialFragmentShader = R"(NOPERSPECTIVE in vec3 vTex;
NOPERSPECTIVE in vec4 vColor;
NOPERSPECTIVE in float vFog;
flat in vec4 vFlat;
uniform sampler2D uTex;
uniform int uTme, uFst;
uniform ivec2 uTexSize, uTexLimit;
#if BUZZ_DUAL
layout(location = 0, index = 0) out vec4 oColor;
layout(location = 0, index = 1) out vec4 oFactor;
#else
out vec4 oColor;
#endif
void main()
{
    vec4 c = vColor / 255.0;
    if (uTme != 0)
    {
        float q = abs(vTex.z) > 1.0e-8 ? vTex.z : 1.0;
        vec2 uv = uFst != 0 ? vTex.xy / vec2(uTexLimit) : vTex.xy / q * vec2(uTexSize) / vec2(uTexLimit);
        c *= texture(uTex, uv) * 2.0;
    }
    oColor = c;
#if BUZZ_DUAL
    oFactor = vec4(0.0, 0.0, 0.0, c.a * 2.0);
#endif
}
)";

    // deinterlacing of interlaced FRAME mode fields (presentOnGpu): output line L (of the 2 x field height) comes from
    // field line L / 2 of the top field (even L) and of the bottom field (odd L) for weave, from both averaged for blend
    const char *kPresentVertexShader = R"(void main()
{
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
    // write-back of an upscaled target (readTargetRows): one chosen pixel of each scale x scale block. A minifying
    // GL_NEAREST blit samples exactly between two source pixels and each driver breaks the tie its own way
    // (radeonsi the lower one, llvmpipe another: 99 dB against 24 dB on the same capture).
    const char *kPickFragmentShader = R"(uniform sampler2D uSource;
uniform ivec4 uPick; // scale x, scale y, source offset x, y
out vec4 oColor;
void main()
{
    oColor = texelFetch(uSource, ivec2(gl_FragCoord.xy) * uPick.xy + uPick.zw, 0);
}
)";
    const char *kDepthPackFragmentShader = R"(uniform sampler2D uDepth;
out vec4 oColor;
void main()
{
    uint bits = floatBitsToUint(texelFetch(uDepth, ivec2(gl_FragCoord.xy), 0).r);
    oColor = vec4(uvec4(bits, bits >> 8, bits >> 16, bits >> 24) & 255u) / 255.0;
}
)";
    const char *kPresentFragmentShader = R"(uniform sampler2D uTop, uBottom;
uniform ivec2 uTopOrigin, uBottomOrigin;
uniform int uScale, uMode;
out vec4 oColor;
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    int line = p.y / uScale, sub = p.y - line * uScale;
    int row = (line >> 1) * uScale + sub;
    vec3 top = texelFetch(uTop, uTopOrigin + ivec2(p.x, row), 0).rgb;
    vec3 bottom = texelFetch(uBottom, uBottomOrigin + ivec2(p.x, row), 0).rgb;
    oColor = vec4(uMode == 2 ? (top + bottom) * 0.5 : ((line & 1) == 0 ? top : bottom), 1.0);
}
)";

    struct Vertex
    {
        float x, y, z;
        uint8_t r, g, b, a;
        float s, t, q;
        float fog;
    };
    static_assert(sizeof(Vertex) == 32, "vertex layout");

    uint32_t zMax(uint8_t zpsm)
    {
        switch (zpsm)
        {
        case GS_PSM_Z32: return 0xFFFFFFFFu;
        case GS_PSM_Z24: return 0x00FFFFFFu;
        default: return 0x0000FFFFu;
        }
    }

    bool color16(uint8_t psm) { return psm == GS_PSM_CT16 || psm == GS_PSM_CT16S; }
    uint32_t unpackColor16(uint32_t p)
    {
        return ((p & 31u) << 3u) | (((p >> 5u) & 31u) << 11u) |
               (((p >> 10u) & 31u) << 19u) | ((p & 0x8000u) << 16u);
    }
    uint32_t packColor16(uint32_t p)
    {
        return ((p >> 3u) & 31u) | (((p >> 11u) & 31u) << 5u) |
               (((p >> 19u) & 31u) << 10u) | ((p >> 16u) & 0x8000u);
    }

    // GS page (8 KiB) size of a pixel format
    void pageSize(uint8_t psm, uint32_t &w, uint32_t &h)
    {
        switch (psm)
        {
        case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S: w = 64; h = 64; return;
        case GS_PSM_T8: case GS_PSM_T8H: w = 128; h = 64; return;
        case GS_PSM_T4: case GS_PSM_T4HL: case GS_PSM_T4HH: w = 128; h = 128; return;
        default: w = 64; h = 32; return;
        }
    }

    // [first, end) pages holding a buffer (base in blocks, width in 64-pixel units) up to height rows
    void pageRange(uint32_t baseBlock, uint32_t bw, uint8_t psm, uint32_t height, uint32_t &first, uint32_t &end)
    {
        uint32_t pw, ph;
        pageSize(psm, pw, ph);
        const uint32_t perRow = std::max<uint32_t>(1u, (std::max<uint32_t>(bw, 1u) * 64u + pw - 1u) / pw);
        const uint32_t rows = std::max<uint32_t>(1u, (height + ph - 1u) / ph);
        first = baseBlock / 32u;
        end = std::min<uint32_t>(512u, (baseBlock + 31u) / 32u + perRow * rows);
    }

    uint64_t hashBytes(const uint8_t *data, size_t size)
    {
        uint64_t h = 0x9E3779B97F4A7C15ull ^ size;
        const uint64_t *words = reinterpret_cast<const uint64_t *>(data);
        for (size_t i = 0; i < size / 8u; ++i)
        {
            h ^= words[i] + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        }
        return h;
    }

    // four independent lanes (PS2X_GPU_LEAN: the VRAM pages hashed at each texture lookup after an upload), about
    // four times hashBytes's throughput
    uint64_t hashPage(const uint8_t *data, size_t size)
    {
        uint64_t h[4] = {0x9E3779B97F4A7C15ull ^ size, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull};
        const uint64_t *words = reinterpret_cast<const uint64_t *>(data);
        for (size_t i = 0; i + 4u <= size / 8u; i += 4u)
            for (size_t l = 0; l < 4u; ++l)
                h[l] = (h[l] ^ words[i + l]) * 0x100000001B3ull + (h[l] >> 29);
        return h[0] ^ (h[1] * 0x9E3779B97F4A7C15ull) ^ (h[2] * 0xC2B2AE3D27D4EB4Full) ^ (h[3] * 0x165667B19E3779F9ull);
    }

    std::atomic<uint32_t> g_unsupported[16];
    const char *kUnsupported[16] = {"points/lines", "DATE", "partial FBMSK", "blend mode", "16-bit render target",
                                    "COLCLAMP=0", "Ad blend factor", "PABE with this blend", "", "", "", "", "", "", "", ""};
    void unsupported(int what)
    {
        if (g_unsupported[what].fetch_add(1u) == 0u)
            std::fprintf(stderr, "[gs-gpu] unsupported: %s (approximated)\n", kUnsupported[what]);
    }
}

struct GSGpuBackend::Impl
{
    // ---- queue (producer: EE/VU threads, consumer: the GL worker) ----
    struct Command
    {
        enum class Kind : uint8_t
        {
            Draw,
            DrawList, // triangles sharing batch.state, GSVertex array in data
            DrawObject, // a RenderWare object (gs_rw_object.h) in batch.state, its carrier packet in data
            LoadClut,
            BeginTransfer,
            Upload,
            TextureFlush,
            RasterMarker, // marker in tex0's place: rw/rw_raster.h
            Call // run fn on the worker (GL thread), then signal
        } kind = Kind::Draw;
        GSPrimitiveBatch batch{};
        GSTex0Reg tex0{};
        GSTexClutReg texclut{};
        GSTransferCommand transfer{};
        std::vector<uint8_t> data;
        std::function<void()> fn;
        uint64_t marker = 0;
    };

    GSCpuBackend cpu; // VRAM, transfers, CLUT and the display circuit (synchronous)
    uint8_t *vram = nullptr;
    uint32_t vramSize = 0;

    std::thread worker;
    std::mutex queueMutex;
    std::condition_variable queueCv, idleCv;
    std::vector<Command> queue; // buzz-native: handed to the worker whole (swap), buffers circulate without reallocation
    bool busy = false, stop = false;
    // buzz-native: upload buffers handed back by the worker, reused by UploadImage instead of new allocations
    std::mutex spareMutex;
    std::vector<std::vector<uint8_t>> spareData;
    std::vector<uint8_t> takeSpare()
    {
        std::lock_guard<std::mutex> lock(spareMutex);
        if (spareData.empty())
            return {};
        std::vector<uint8_t> data = std::move(spareData.back());
        spareData.pop_back();
        return data;
    }
    void giveBackSpares(std::vector<Command> &done)
    {
        std::lock_guard<std::mutex> lock(spareMutex);
        for (Command &command : done)
            if ((command.kind == Command::Kind::Upload || command.kind == Command::Kind::DrawList || command.kind == Command::Kind::DrawObject) && command.data.capacity() != 0u && command.data.capacity() <= (1u << 20) && spareData.size() < 64u)
                spareData.push_back(std::move(command.data));
    }

    // ---- worker state ----
    bool glReady = false;
    bool es = false, dual = true; // GLES context; dual-source blending available
    GLuint program = 0, vao = 0, vbo = 0;
    // buzz-native: RenderWare objects drawn from persistent meshes (PS2X_RWGPU): the native vertex stage linked with
    // the fragment shader below
    std::unique_ptr<buzz::rwrender::ObjectRenderer> objects;
    GLuint objectProgram = 0, runProgram = 0;
    uint64_t objectDraws = 0, objectFallbacks = 0, objectTokens = 0; // tokens: drawn without their vertices (PS2X_RWGPU=2)
    GLuint depthPackProgram = 0, depthPackTex = 0, depthPackFbo = 0; // GLES: depth read back through an RGBA8 copy
    GLint depthPackSource = -1;
    uint32_t depthPackW = 0, depthPackH = 0;
    GLuint presentProgram = 0, presentVao = 0;
    GLuint pickProgram = 0; // readTargetRows at scale > 1
    GLint pickSource = -1, pickParams = -1;
    // values last given to the main program's uniforms (they belong to the program object, which only the draws
    // update): a draw sets only those that change, about two thirds of the calls otherwise
    struct UniformCache
    {
        std::array<std::array<uint32_t, 4>, 128> value{};
        std::array<bool, 128> known{};
        bool changed(GLint loc, uint32_t a, uint32_t b = 0, uint32_t c = 0, uint32_t d = 0)
        {
            if (loc < 0 || loc >= 128)
                return loc >= 0;
            const std::array<uint32_t, 4> v{a, b, c, d};
            if (known[loc] && value[loc] == v)
                return false;
            known[loc] = true;
            value[loc] = v;
            return true;
        }
        static uint32_t bits(float f)
        {
            uint32_t b;
            std::memcpy(&b, &f, sizeof(b));
            return b;
        }
    } uc, uco, urc; // main program, object program, run program
    // PS2X_GS_SPEC=1: a batch's uniforms are recorded (locations are the field indices of Uniforms), then given to
    // the program of its state when it draws (useSpecProgram)
    struct Recorded
    {
        uint8_t kind = 0; // 1 int, 2 ivec2, 3 ivec4, 4 float, 5 vec2, 6 vec3
        std::array<uint32_t, 4> v{};
    };
    bool recording = false;
    std::array<Recorded, 32> rec{};
    bool recorded(GLint loc, uint8_t kind, uint32_t a, uint32_t b = 0, uint32_t c = 0, uint32_t d = 0)
    {
        if (!recording)
            return false;
        if (loc >= 0 && loc < static_cast<GLint>(rec.size()))
            rec[loc] = {kind, {a, b, c, d}};
        return true;
    }
    void setI(GLint loc, int v)
    {
        if (recorded(loc, 1, static_cast<uint32_t>(v)))
            return;
        if (cuc->changed(loc, static_cast<uint32_t>(v)))
            gl.Uniform1i(loc, v);
    }
    void setI2(GLint loc, int a, int b)
    {
        if (recorded(loc, 2, static_cast<uint32_t>(a), static_cast<uint32_t>(b)))
            return;
        if (cuc->changed(loc, static_cast<uint32_t>(a), static_cast<uint32_t>(b)))
            gl.Uniform2i(loc, a, b);
    }
    void setI4(GLint loc, int a, int b, int c, int d)
    {
        if (recorded(loc, 3, static_cast<uint32_t>(a), static_cast<uint32_t>(b), static_cast<uint32_t>(c), static_cast<uint32_t>(d)))
            return;
        if (cuc->changed(loc, static_cast<uint32_t>(a), static_cast<uint32_t>(b), static_cast<uint32_t>(c), static_cast<uint32_t>(d)))
            gl.Uniform4i(loc, a, b, c, d);
    }
    void setF(GLint loc, float a)
    {
        if (recorded(loc, 4, UniformCache::bits(a)))
            return;
        if (cuc->changed(loc, UniformCache::bits(a)))
            gl.Uniform1f(loc, a);
    }
    void setF2(GLint loc, float a, float b)
    {
        if (recorded(loc, 5, UniformCache::bits(a), UniformCache::bits(b)))
            return;
        if (cuc->changed(loc, UniformCache::bits(a), UniformCache::bits(b)))
            gl.Uniform2f(loc, a, b);
    }
    void setF3(GLint loc, float a, float b, float c)
    {
        if (recorded(loc, 6, UniformCache::bits(a), UniformCache::bits(b), UniformCache::bits(c)))
            return;
        if (cuc->changed(loc, UniformCache::bits(a), UniformCache::bits(b), UniformCache::bits(c)))
            gl.Uniform3f(loc, a, b, c);
    }
    struct
    {
        GLint topOrigin = -1, bottomOrigin = -1, scale = -1, mode = -1;
    } pu;
    struct Uniforms
    {
        GLint viewport, tex, tme, fst, tfx, tcc, iip, linear, fge, fba, pabe, atst, aref, atPass, texSize, texLimit, texScale, wrap,
            region, texa, fix, fogColor, dest, date, datm, factorInAlpha;
    } u{}, uo{}, ur{}; // main program, object program, run program (fragment uniforms only)
    Uniforms *cu = &u; // the program being drawn with, and its cache
    UniformCache *cuc = &uc;
    static constexpr size_t kUniformFields = sizeof(Uniforms) / sizeof(GLint);
    static_assert(kUniformFields <= 32, "Recorded array too small");
    // PS2X_GS_SPEC=1 (step P): batches drawn with a fragment shader compiled for their state, whose state uniforms are
    // constants (no discard where neither DATE nor the alpha test pass needs one, no branch on the state); =2: the
    // RenderWare objects too (rw_render's variants: its vertex stage linked with the specialised fragment shader)
    int specLevel = 0, specWanted = 0;
    int specAbSeconds = 0, specAbFrom = 0; // PS2X_GS_SPEC_AB=N: specWanted and specAbFrom alternately, N seconds each
    std::unordered_map<uint32_t, int> objectVariants; // state key: rw_render variant (-1: failed)
    Uniforms recU{}; // field i at location i: what the batch's uniforms are recorded under
    struct SpecProgram
    {
        GLuint program = 0; // an object's or a run's: rw_render's (variant)
        Uniforms u{};
        UniformCache cache;
        int variant = 0;
    };
    uint64_t specObjectDraws = 0, generalObjectDraws = 0; // PS2X_GS_SPEC=2: object passes drawn specialised, or not
    std::unordered_map<uint32_t, std::unique_ptr<SpecProgram>> specPrograms;
    GLuint specBound = 0;
    uint64_t specLinkFailures = 0;

    struct RenderTarget
    {
        uint32_t fbp = 0, fbw = 0;
        uint8_t psm = 0;
        GLuint tex = 0;
        uint32_t width = 0, height = 1024u, used = 0; // rows drawn so far (for write-backs and overlap tests)
        uint32_t dirtyY0 = 1024u, dirtyY1 = 0u; // rows modified since the last write-back
        bool gpuNewer = false;                        // drawn since the last write-back
        bool vramNewer = false;                       // VRAM written since the last upload
        uint32_t vramY0 = 1024u, vramY1 = 0u;
        uint32_t pageFirst = 0, pageEnd = 0;
        bool halfLine = false; // last drawn with a half-pixel OFY (the second field of an interlaced pair)
    };
    struct DepthTarget
    {
        uint32_t zbp = 0, fbw = 0;
        uint8_t psm = 0;
        GLuint tex = 0;
        uint32_t width = 0, height = 1024u, used = 0;
        bool gpuNewer = false;
    };
    std::vector<RenderTarget> targets;
    std::vector<DepthTarget> depths;
    std::unordered_map<uint64_t, GLuint> framebuffers; // (color tex, depth tex) -> FBO

    struct TextureKey
    {
        uint32_t tbp0, tbw, psm, tw, th, cpsm, csm, csa, texa;
        uint64_t clutHash;
        uint64_t contentHash; // hashes of the VRAM pages it is decoded from
        bool operator==(const TextureKey &o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }
    };
    struct TextureKeyHash
    {
        size_t operator()(const TextureKey &k) const { return static_cast<size_t>(hashBytes(reinterpret_cast<const uint8_t *>(&k), sizeof(k))); }
    };
    struct CachedTexture
    {
        GLuint tex = 0;
        uint32_t pageFirst = 0, pageEnd = 0;
        std::vector<uint32_t> gens;
        uint64_t lastUse = 0;
        uint32_t bytes = 0;
        uint8_t alphaLo = 0, alphaHi = 255; // range of the decoded alpha (PS2X_GPU_MERGE=2, else the full range)
    };
    std::unordered_map<TextureKey, CachedTexture, TextureKeyHash> textures;
    // decoded textures are content-addressed, so stale contents stay until evicted: least recently used first, past
    // 4096 entries or PS2X_GS_TEX_BUDGET_MB of texels (128 by default, for the memory of mobile GPUs)
    uint64_t textureBytes = 0;
    const uint64_t textureBudget = []
    {
        const char *env = std::getenv("PS2X_GS_TEX_BUDGET_MB");
        const long mb = env ? std::atol(env) : 128;
        return static_cast<uint64_t>(mb > 0 ? mb : 128) << 20;
    }();
    uint64_t evictedTextures = 0;
    std::array<uint32_t, 512> pageGen{};
    std::array<uint64_t, 512> pageHash{};
    std::array<uint8_t, 512> pageDirty{};
    uint64_t useCounter = 0;
    std::vector<uint32_t> decodeBuffer;
    bool texturesDirty = true;

    // ---- the batch being built ----
    struct DrawKey
    {
        uint32_t fbp, fbw, fpsm, fbmsk, zbp, zpsm, zmask;
        uint16_t sx0, sx1, sy0, sy1;
        uint64_t test, alpha, clamp;
        uint32_t tme, fst, iip, abe, fge, pabe, fba, linear, tfx, tcc;
        uint32_t texName, texW, texH, limitW, limitH, texScale, texa;
        uint32_t fogRgb, colclamp;
        uint32_t texAlpha; // PS2X_GPU_MERGE >= 2: alpha range of the decoded texture (lo | hi << 8)
        bool operator==(const DrawKey &o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }
    };
    DrawKey key{};
    bool haveKey = false;
    std::array<GLuint, 4096> timerQueries{}; // buzz::g_gsGpuTimer: a ring of queries, [timerDone, timerNext) pending (a mobile GPU runs far behind)
    uint64_t timerNext = 0, timerDone = 0;
    // PS2X_GS_GPU_TIMER=1 (GLES too, by EXT_disjoint_timer_query): the GPU time of each draw filed by its kind (batch,
    // object, run of objects) and state (texture, blending, alpha test, destination alpha test), "[gs-gpu] gpu time" with
    // the per-second statistics. On a tiler the queries split the work, so the shares are what to read, not the sum
    std::array<uint8_t, 4096> timerCat{};
    std::array<uint32_t, 4096> timerPixels{};
    std::array<uint64_t, 64> catNs{}, catDraws{}, catPixels{};
    static bool gpuTimerEnv()
    {
        static const bool on = std::getenv("PS2X_GS_GPU_TIMER") && std::atoi(std::getenv("PS2X_GS_GPU_TIMER")) != 0;
        return on;
    }
    uint64_t timerDropped = 0;
    void collectTimers(uint64_t upTo)
    {
        for (; timerDone < upTo; ++timerDone)
        {
            uint64_t ns = 0;
            const size_t slot = timerDone % timerQueries.size();
            if (es)
            {
                // never wait: Mali gives no result before the render pass is submitted, and blocked here for good
                uint64_t available = 0;
                gl.GetQueryObjectui64v(timerQueries[slot], 0x8867, &available); // GL_QUERY_RESULT_AVAILABLE
                if (!available)
                {
                    if (timerNext - timerDone < timerQueries.size())
                        break; // kept for a later collection
                    ++timerDropped; // the ring is full: this draw's time is lost
                    continue;
                }
            }
            gl.GetQueryObjectui64v(timerQueries[slot], 0x8866, &ns); // GL_QUERY_RESULT
            buzz::g_gsGpuTimeNs.fetch_add(ns, std::memory_order_relaxed);
            buzz::g_gsGpuTimeStretches.fetch_add(1u, std::memory_order_relaxed);
            catNs[timerCat[slot]] += ns;
            ++catDraws[timerCat[slot]];
            catPixels[timerCat[slot]] += timerPixels[slot];
        }
    }
    void reportGpuTime(double sec)
    {
        if (!gpuTimerEnv())
            return;
        uint64_t total = 0;
        std::vector<std::pair<uint64_t, size_t>> rows;
        for (size_t c = 0; c < catNs.size(); ++c)
            if (catNs[c])
                rows.emplace_back(catNs[c], c), total += catNs[c];
        std::sort(rows.rbegin(), rows.rend());
        static const char *kKinds[4] = {"batch", "object", "run", "?"};
        std::string out;
        for (size_t k = 0; k < rows.size() && k < 10u; ++k)
        {
            const size_t c = rows[k].second;
            char cell[160];
            std::snprintf(cell, sizeof(cell), " %s%s%s%s%s=%.1fms/s(%.0f%%,%.0f draws/s,%.1f ns/px)", kKinds[c >> 4], c & 8 ? "+tex" : "",
                          c & 4 ? "+blend" : "", c & 2 ? "+atest" : "", c & 1 ? "+date" : "", catNs[c] / 1e6 / sec, 100.0 * catNs[c] / total,
                          catDraws[c] / sec, catPixels[c] ? static_cast<double>(catNs[c]) / catPixels[c] : 0.0);
            out += cell;
        }
        std::fprintf(stderr, "[gs-gpu] gpu time %.1f ms/s (%llu draws not timed):%s\n", total / 1e6 / sec, (unsigned long long)timerDropped, out.c_str());
        timerDropped = 0;
        catNs.fill(0);
        catDraws.fill(0);
        catPixels.fill(0);
    }
    // buzz-native: what ended each draw (PS2X_GS_GPU_STATS, "[gs-gpu] breaks" per frame); a key change is filed under
    // the first differing group, and counted again under "only" when no other group differs
    enum Break : uint32_t
    {
        BrTarget, BrScissor, BrTexture, BrBlend, BrDepth, BrAlpha, BrPrim, // the draw key
        BrDate, BrObject, BrObjectDraw, BrPass2, BrFeedback, BrTransfer, BrSync, BrCall, BrIdle, BrFrame,
        BrOverlap, BrSelf, BrLimit, // PS2X_GPU_MERGE: a batch of the state was open but covered (by a later batch, by
                                    // itself in two passes), too many open
        BrPass2Object, BrCount      // the second pass of an object's alpha test (pass2: of a batch)
    };
    static constexpr uint32_t kKeyGroups = BrPrim + 1u;
    uint64_t breaks[BrCount]{}, breaksOnly[kKeyGroups]{};
    uint64_t runDrawsSeen = 0, runTokensSeen = 0; // PS2X_GPU_MERGE=3's runs at the last report
    bool objPrev = false; // the last draw was a token's (no batch drawn since)
    std::map<uint32_t, uint64_t> breakMasks; // key changes by set of differing groups (bit 31: the texture's name only)

    // PS2X_GPU_MERGE=1: several batches of one frame and depth target stay open, drawn in their order at the next flush;
    // a primitive joins the last open batch of its key when it touches none of the batches after it (draw_merge.h),
    // nor that batch itself when its alpha test draws in two passes (the passes would reorder overlapping primitives).
    // A batch sampling its own target (texScale) or testing destination alpha closes the group: nothing moves before it.
    const int mergeLevel = []
    {
        const char *env = std::getenv("PS2X_GPU_MERGE");
        return env ? std::atoi(env) : 0;
    }();
    const bool merge = mergeLevel != 0;
    // PS2X_GPU_MERGE=2: a batch whose alpha test cannot change result over its range of alpha (vertices and texture)
    // skips the pass that would draw nothing, so the two passes of the GS's alpha test cost one draw (same image).
    // Not per primitive in the draw key: its primitives would then leave the two passes of a mixed batch, which do
    // not keep the GS's order where they overlap (m1rw 66.9 dB, for 3 % fewer draws)
    const bool mergeAlpha = mergeLevel >= 2;
    // PS2X_GPU_MERGE=3: consecutive tokens of one draw key (and alpha test result, screen offset) wait in a run of
    // rw_render's, drawn as one draw (its triangles in their order) by the next flush, batch or token that does not join.
    // Two runs: an additive pass right after its opaque base token (Gem: same mesh and placement) waits in run 1, drawn
    // after run 0, and the opaque tokens that follow join run 0 before it: they commute (see opaqueToken)
    const bool mergeRuns = mergeLevel >= 3;
    // PS2X_GPU_LEAN=1: CPU of the GPU thread: CLUT loads from cached source addresses and reused
    // while their pages keep their content (gs_cpu_backend.cpp), the CLUT's hash only after a load, page hashes on four
    // lanes, texture rows for every format, vertices in a ring, redundant fixed-function state skipped (GlShadow), at
    // most one idle flush per 2 ms
    const bool lean = []
    {
        const char *env = std::getenv("PS2X_GPU_LEAN");
        return env && std::atoi(env) > 0;
    }();
    bool clutHashValid = false;
    size_t ringSize = 0, ringHead = 0; // vertex ring (PS2X_GPU_LEAN)
    uint64_t texResolves = 0, texForced = 0, wakes = 0, idleFlushes = 0;
    std::chrono::steady_clock::time_point lastIdleFlush{};
    uint64_t vertexBytes = 0;
    uint64_t clutHashValue = 0;
    struct PendingRun
    {
        bool pending = false;
        DrawKey key{};
        int known = -1;
        float ofx = 0.0f, ofy = 0.0f;
    } runs[2];
    bool prevOpaque = false;           // the previous token (objPrev: nothing drawn since) is an opaque base
    std::vector<uint8_t> prevPacket;   // and its packet
    struct OpenBatch
    {
        DrawKey key;
        std::vector<Vertex> vertices;
        buzz::merge::Coverage coverage;
        bool fence; // nothing moves before it
    };
    static constexpr size_t kMaxOpen = 32;
    std::vector<OpenBatch> openPool; // [0, openCount) open, in drawing order; the rest keep their allocations
    size_t openCount = 0;
    std::vector<Vertex> *batchOut = &vertices; // where push() appends
    static bool twoPass(const DrawKey &k)
    {
        return (k.test & 1u) != 0u && ((k.test >> 1) & 7u) != 1u && ((k.test >> 12) & 3u) != 0u;
    }
    static bool sameAttachments(const DrawKey &a, const DrawKey &b)
    {
        return a.fbp == b.fbp && a.fbw == b.fbw && a.fpsm == b.fpsm && a.zbp == b.zbp && a.zpsm == b.zpsm;
    }

    // statistics of a key change ending the batch of prev; the cause (first differing group)
    Break keyChange(const DrawKey &k, const DrawKey &prev, size_t verts)
    {
        const uint32_t g = keyGroups(k, prev);
        const uint32_t first = static_cast<uint32_t>(__builtin_ctz(g | (1u << BrSync)));
        if (first < kKeyGroups && (g & (g - 1u)) == 0u)
            ++breaksOnly[first];
        ++breakMasks[g | ((g & (1u << BrTexture)) && k.texName != prev.texName ? 1u << 31 : 0u)];
        static long s_keyLog = std::getenv("PS2X_GS_GPU_KEYLOG") ? std::atol(std::getenv("PS2X_GS_GPU_KEYLOG")) : 0;
        if (s_keyLog > 0 && s_keyLog--) // PS2X_GS_GPU_KEYLOG=N: the first N key changes (and the batch they end)
            std::fprintf(stderr, "[gs-gpu-key] verts=%zu fbp=%u zbp=%u zmask=%u test=%llx abe=%u alpha=%llx pabe=%u fba=%u tme=%u tex=%u %ux%u clamp=%llx tfx=%u tcc=%u fst=%u iip=%u fge=%u\n",
                         verts, prev.fbp, prev.zbp, prev.zmask, (unsigned long long)prev.test, prev.abe, (unsigned long long)prev.alpha,
                         prev.pabe, prev.fba, prev.tme, prev.texName, prev.texW, prev.texH, (unsigned long long)prev.clamp, prev.tfx, prev.tcc, prev.fst, prev.iip, prev.fge);
        return static_cast<Break>(first);
    }

    // PS2X_GPU_MERGE: the open batch a primitive of key k covering r joins (opened when needed); push() appends to it
    void selectBatch(const DrawKey &k, const buzz::merge::Rect &r)
    {
        const bool fence = (k.tme && k.texScale) || (((k.test >> 14) & 1u) != 0u && k.fpsm != GS_PSM_CT24);
        if (openCount && !sameAttachments(k, openPool[0].key))
            flushBatch(keyChange(k, openPool[openCount - 1].key, openPool[openCount - 1].vertices.size()));
        Break cause = BrSync;
        if (openCount)
        {
            OpenBatch &last = openPool[openCount - 1];
            key = k;
            haveKey = true;
            if (last.key == k)
            {
                last.coverage.add(r);
                batchOut = &last.vertices;
                return;
            }
            // the latest open batch of k, if no batch after it covers r
            if (!fence)
                for (size_t i = openCount - 1; i-- > 0;)
                {
                    const OpenBatch &after = openPool[i + 1];
                    if (after.fence || after.coverage.touches(r))
                    {
                        static long s_log = std::getenv("PS2X_GPU_MERGE_LOG") ? std::atol(std::getenv("PS2X_GPU_MERGE_LOG")) : 0;
                        if (s_log > 0 && s_log--)
                        {
                            std::string rs;
                            for (const auto &q : after.coverage.rects)
                                if (buzz::merge::overlap(q, r))
                                    rs += " [" + std::to_string(q.x0) + "," + std::to_string(q.y0) + "-" + std::to_string(q.x1) + "," + std::to_string(q.y1) + ")";
                            std::fprintf(stderr, "[gpu-merge] tex %u [%d,%d-%d,%d) blocked by batch %zu/%zu tex %u fence %d:%s\n", k.texName, r.x0, r.y0, r.x1, r.y1,
                                         i + 1, openCount, after.key.texName, after.fence ? 1 : 0, rs.c_str());
                        }
                        for (size_t j = i + 1; j-- > 0;)
                            if (openPool[j].key == k)
                            {
                                cause = BrOverlap;
                                break;
                            }
                        break;
                    }
                    OpenBatch &b = openPool[i];
                    if (b.key == k)
                    {
                        if (twoPass(k) && b.coverage.touches(r))
                        {
                            cause = BrSelf;
                            break;
                        }
                        b.coverage.add(r);
                        batchOut = &b.vertices;
                        return;
                    }
                }
            if (cause == BrSync)
                cause = keyChange(k, last.key, last.vertices.size());
            if (openCount == kMaxOpen)
                cause = BrLimit;
            if (cause == BrLimit)
                flushBatch(BrLimit);
            else
                ++breaks[cause];
        }
        key = k; // after the flushes above, which leave the last batch's key
        haveKey = true;
        if (openPool.size() == openCount)
            openPool.emplace_back();
        OpenBatch &b = openPool[openCount++];
        b.key = k;
        b.vertices.clear();
        b.coverage.clear();
        b.coverage.add(r);
        b.fence = fence;
        batchOut = &b.vertices;
    }
    static const char *breakName(uint32_t b)
    {
        static const char *const names[BrCount] = {"target", "scissor", "texture", "blend", "depth", "alpha", "prim", "date",
                                                   "object", "objectDraw", "pass2", "feedback", "transfer", "sync", "call", "idle", "frame",
                                                   "overlap", "self", "limit", "pass2obj"};
        return names[b];
    }
    // the groups of the draw key in which a and b differ (bit per Break)
    static uint32_t keyGroups(const DrawKey &a, const DrawKey &b)
    {
        uint32_t g = 0;
        if (a.fbp != b.fbp || a.fbw != b.fbw || a.fpsm != b.fpsm || a.fbmsk != b.fbmsk || a.zbp != b.zbp || a.zpsm != b.zpsm || a.zmask != b.zmask)
            g |= 1u << BrTarget;
        if (a.sx0 != b.sx0 || a.sx1 != b.sx1 || a.sy0 != b.sy0 || a.sy1 != b.sy1)
            g |= 1u << BrScissor;
        if (a.tme != b.tme || a.texName != b.texName || a.texW != b.texW || a.texH != b.texH || a.limitW != b.limitW ||
            a.limitH != b.limitH || a.texScale != b.texScale || a.texa != b.texa || a.clamp != b.clamp || a.linear != b.linear ||
            a.tfx != b.tfx || a.tcc != b.tcc)
            g |= 1u << BrTexture;
        if (a.abe != b.abe || a.alpha != b.alpha || a.pabe != b.pabe || a.fba != b.fba || a.colclamp != b.colclamp)
            g |= 1u << BrBlend;
        if (((a.test ^ b.test) >> 16) & 7u)
            g |= 1u << BrDepth;
        if ((a.test ^ b.test) & 0xFFFFu)
            g |= 1u << BrAlpha;
        if (a.fst != b.fst || a.iip != b.iip || a.fge != b.fge || a.fogRgb != b.fogRgb)
            g |= 1u << BrPrim;
        return g;
    }
    // the causes per frame since the last report, largest first
    std::array<uint64_t, 16> pass2Kinds{}, areaPixels{}, areaDraws{}, samplesPassed{};
    GLuint sampleQuery = 0;
    uint32_t sampleCat = 0;
    struct SampleDraw
    {
        GLuint query;
        uint32_t cat, fbp, fbw, psm, tme, texName, count, atPass;
        buzz::merge::Rect rect;
    };
    std::vector<SampleDraw> pendingSamples;
    uint32_t sampleReports = 0;
    std::vector<GLuint> freeSampleQueries;
    void reportBreaks(uint64_t frames)
    {
        if (frames)
        {
            std::string out;
            uint64_t total = 0;
            for (uint64_t n : areaPixels)
                total += n;
            for (size_t i = 0; i < areaPixels.size(); ++i)
                if (areaDraws[i])
                    out += std::string(" ") + (i & 8 ? "object" : "batch") + (i & 4 ? "+blend" : "") + (i & 2 ? "+atest" : "") +
                           (i & 1 ? "+big" : "") + "=" + std::to_string(areaPixels[i] / frames / 1000u) + "k px(" +
                           std::to_string(areaDraws[i] / frames) + ")";
            std::fprintf(stderr, "[gs-gpu] bounding pixels per frame (%.0fk, %.1f screens):%s\n", total / 1000.0 / frames,
                         static_cast<double>(total) / frames / (640.0 * 448.0), out.c_str());
            if (!pendingSamples.empty())
            {
                ++sampleReports;
                for (const SampleDraw &d : pendingSamples)
                {
                    uint64_t n = 0;
                    gl.GetQueryObjectui64v(d.query, 0x8866, &n); // GL_QUERY_RESULT
                    samplesPassed[d.cat] += n;
                    freeSampleQueries.push_back(d.query);
                    static std::set<std::string> s_seen;
                    char sig[96];
                    std::snprintf(sig, sizeof(sig), "%x/%u/%u/%u/%u/%u/%u", d.fbp, d.fbw, d.tme, d.count, d.atPass, d.cat, static_cast<unsigned>(n >> 16));
                    if (n >= 100000u && s_seen.insert(sig).second) // the large draws, each sort once
                        std::fprintf(stderr, "[gs-gpu] large draw: %llu fragments, fbp %x fbw %u psm %x tme %u tex %u verts %u pass %u cat %u rect %d,%d-%d,%d\n",
                                     (unsigned long long)n, d.fbp, d.fbw, d.psm, d.tme, d.texName, d.count, d.atPass, d.cat, d.rect.x0, d.rect.y0, d.rect.x1, d.rect.y1);
                }
                pendingSamples.clear();
                uint64_t sum = 0;
                out.clear();
                for (size_t i = 0; i < samplesPassed.size(); ++i)
                    if (samplesPassed[i])
                    {
                        sum += samplesPassed[i];
                        out += std::string(" ") + (i & 8 ? "object" : "batch") + (i & 4 ? "+blend" : "") + (i & 2 ? "+atest" : "") +
                               (i & 1 ? "+big" : "") + "=" + std::to_string(samplesPassed[i] / frames / 1000u) + "k";
                    }
                const double px = scale * scaleY * 640.0 * 448.0; // samples are counted at the internal scale
                std::fprintf(stderr, "[gs-gpu] fragments written per frame (%.0fk, %.1f screens):%s\n", sum / 1000.0 / frames,
                             static_cast<double>(sum) / frames / px, out.c_str());
                samplesPassed.fill(0);
            }
            areaPixels.fill(0);
            areaDraws.fill(0);
        }
        {
            static const char *kAfail[4] = {"keep", "fb", "zb", "rgb"};
            std::string out;
            for (size_t i = 0; i < pass2Kinds.size(); ++i)
                if (pass2Kinds[i])
                    out += std::string(" ") + kAfail[i / 4] + (i & 2 ? "+z" : "") + (i & 1 ? "+a" : "") + "=" + std::to_string(pass2Kinds[i]);
            if (!out.empty())
                std::fprintf(stderr, "[gs-gpu] second passes over the period:%s\n", out.c_str());
            pass2Kinds.fill(0);
        }
        uint64_t total = 0;
        for (uint64_t n : breaks)
            total += n;
        if (!total)
            return;
        const double f = static_cast<double>(std::max<uint64_t>(frames, 1u));
        uint32_t order[BrCount];
        for (uint32_t i = 0; i < BrCount; ++i)
            order[i] = i;
        std::sort(order, order + BrCount, [&](uint32_t a, uint32_t b) { return breaks[a] > breaks[b]; });
        std::string out;
        char buf[96];
        for (uint32_t i : order)
        {
            if (!breaks[i])
                break;
            if (i < kKeyGroups)
                std::snprintf(buf, sizeof(buf), " %s=%.1f(only %.1f)", breakName(i), breaks[i] / f, breaksOnly[i] / f);
            else
                std::snprintf(buf, sizeof(buf), " %s=%.1f", breakName(i), breaks[i] / f);
            out += buf;
        }
        std::fprintf(stderr, "[gs-gpu] breaks per frame (%.1f draws, %llu frames):%s\n", total / f, (unsigned long long)frames, out.c_str());
        std::vector<std::pair<uint64_t, uint32_t>> masks;
        for (const auto &[m, n] : breakMasks)
            masks.emplace_back(n, m);
        std::sort(masks.rbegin(), masks.rend());
        out.clear();
        for (size_t i = 0; i < masks.size() && i < 8u; ++i)
        {
            std::string name;
            for (uint32_t b = 0; b < kKeyGroups; ++b)
                if (masks[i].second & (1u << b))
                    name += std::string(name.empty() ? "" : "+") + breakName(b);
            if (masks[i].second >> 31)
                name += "(name)";
            std::snprintf(buf, sizeof(buf), " %s=%.1f", name.c_str(), masks[i].first / f);
            out += buf;
        }
        std::fprintf(stderr, "[gs-gpu] key changes per frame:%s\n", out.c_str());
        if (objects && mergeRuns)
        {
            uint64_t rd = 0, rt = 0;
            objects->runStats(rd, rt);
            std::fprintf(stderr, "[gs-gpu] runs per frame: %.1f draws of %.1f tokens\n", (rd - runDrawsSeen) / f, (rt - runTokensSeen) / f);
            runDrawsSeen = rd, runTokensSeen = rt;
        }
        breakMasks.clear();
        std::fill(std::begin(breaks), std::end(breaks), 0u);
        std::fill(std::begin(breaksOnly), std::end(breaksOnly), 0u);
    }
    std::vector<Vertex> vertices;
    GLuint currentTexture = 0;
    GLuint feedbackTexture = 0;
    uint32_t feedbackWidth = 0, feedbackHeight = 0;
    // Internal resolution (PS2X_GS_SCALE, 1-8, 2 by default): render targets, depth buffers and their copies are scale times larger
    // than the GS's; vertices stay in GS pixels (the viewport scales them). VRAM keeps native pixels: write-backs
    // sample one pixel of each scale x scale block, uploads replicate each pixel.
    // `scale` is the horizontal factor, `scaleV` the vertical one before PS2X_GS_PROGRESSIVE (the same by default).
    static uint32_t scaleFromEnv(const char *name, uint32_t fallback)
    {
        const char *env = std::getenv(name);
        return env && env[0] ? std::min<uint32_t>(8u, std::max<uint32_t>(1u, static_cast<uint32_t>(std::atoi(env)))) : fallback;
    }
    const uint32_t scaleV = scaleFromEnv("PS2X_GS_SCALE", 2u);
    // PS2X_GS_SCALE_X: the horizontal scale alone, e.g. 6 with PS2X_GS_SCALE=4
    // for 3840-wide targets (a 16:9 frame on a 4K screen without horizontal resampling) and 1792 presented lines
    const uint32_t scale = scaleFromEnv("PS2X_GS_SCALE_X", scaleV);
    // PS2X_GS_PROGRESSIVE (on by default, =0 disables): twice the vertical scale. Buzz renders a 640x512 frame and filters it down into a
    // 640x256 field (a 2:1 bilinear copy) that the display line-doubles: with twice the rows, the field keeps every
    // line of the frame and is presented at full height.
    const uint32_t scaleY = scaleV * (std::getenv("PS2X_GS_PROGRESSIVE") && std::atoi(std::getenv("PS2X_GS_PROGRESSIVE")) == 0 ? 1u : 2u);
    // PS2X_GS_HWLINEAR=1 (off by default): bilinear filtering by a GL_LINEAR sampler object instead
    // of four texelFetch, when the GS state allows it (see flushBatch)
    const bool hwLinear = std::getenv("PS2X_GS_HWLINEAR") && std::atoi(std::getenv("PS2X_GS_HWLINEAR")) != 0;
    GLuint linearSamplers[4] = {};
    GLuint boundSampler = 0;
    uint64_t hwLinearDraws = 0;
    // native-size copies for write-backs and uploads when scale > 1
    GLuint nativeTex = 0, nativeFbo = 0;
    uint32_t nativeW = 0, nativeH = 0;
    void bindNative(uint32_t width, uint32_t height)
    {
        if (!nativeTex || nativeW < width || nativeH < height)
        {
            if (!nativeTex)
            {
                gl.GenTextures(1, &nativeTex);
                gl.GenFramebuffers(1, &nativeFbo);
            }
            nativeW = std::max(nativeW, width);
            nativeH = std::max(nativeH, height);
            gl.BindTexture(GL_TEXTURE_2D, nativeTex);
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, nativeW, nativeH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            bindFbo(GL_FRAMEBUFFER, nativeFbo);
            gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, nativeTex, 0);
            currentTexture = 0;
        }
    }
    // rows [y0, y0 + rows) of a colour target at native size into pixels (RGBA8)
    void readTargetRows(GLuint tex, uint32_t width, uint32_t y0, uint32_t rows, void *pixels)
    {
        bindFramebuffer(tex, 0);
        if (scale != 1u || scaleY != 1u)
        {
            bindNative(width, rows);
            bindFbo(GL_DRAW_FRAMEBUFFER, nativeFbo);
            shadow.valid = false; // PS2X_GPU_LEAN: the draws set their state again
            gl.Disable(GL_SCISSOR_TEST);
            static const bool s_blit = std::getenv("PS2X_GS_PICK") && std::atoi(std::getenv("PS2X_GS_PICK")) == 0;
            if (pickProgram && !s_blit)
            {
                // pixel (scale - 1) / 2 of each block (the one radeonsi's blit takes: the reference captures keep
                // their image), on every driver (PS2X_GS_PICK=0: the former nearest blit)
                bindFbo(GL_FRAMEBUFFER, nativeFbo);
                gl.Viewport(0, 0, static_cast<GLint>(width), static_cast<GLint>(rows));
                gl.Disable(GL_BLEND);
                gl.Disable(GL_DEPTH_TEST);
                gl.ColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                gl.UseProgram(pickProgram);
                gl.ActiveTexture(GL_TEXTURE0);
                gl.BindTexture(GL_TEXTURE_2D, tex);
                if (boundSampler)
                    gl.BindSampler(0, boundSampler = 0);
                currentTexture = 0;
                gl.Uniform1i(pickSource, 0);
                gl.Uniform4i(pickParams, static_cast<GLint>(scale), static_cast<GLint>(scaleY), static_cast<GLint>((scale - 1u) / 2u),
                             static_cast<GLint>(y0 * scaleY + (scaleY - 1u) / 2u));
                gl.BindVertexArray(presentVao);
                gl.DrawArrays(GL_TRIANGLES, 0, 3);
                gl.BindVertexArray(vao);
                gl.BindTexture(GL_TEXTURE_2D, 0);
            }
            else
            {
                gl.BlitFramebuffer(0, static_cast<GLint>(y0 * scaleY), static_cast<GLint>(width * scale),
                                   static_cast<GLint>((y0 + rows) * scaleY), 0, 0, static_cast<GLint>(width),
                                   static_cast<GLint>(rows), GL_COLOR_BUFFER_BIT, GL_NEAREST);
                bindFbo(GL_FRAMEBUFFER, nativeFbo);
            }
            y0 = 0u;
        }
        gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
        gl.ReadPixels(0, static_cast<GLint>(y0), static_cast<GLint>(width), static_cast<GLint>(rows), GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    }
    // native pixels (RGBA8) into rows [y0, y0 + rows) of a colour target
    void writeTargetRows(GLuint tex, uint32_t width, uint32_t y0, uint32_t rows, const void *pixels)
    {
        if (scale == 1u && scaleY == 1u)
        {
            gl.BindTexture(GL_TEXTURE_2D, tex);
            gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, static_cast<GLint>(y0), static_cast<GLint>(width), static_cast<GLint>(rows),
                             GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            currentTexture = 0;
            return;
        }
        bindNative(width, rows);
        gl.BindTexture(GL_TEXTURE_2D, nativeTex);
        gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLint>(width), static_cast<GLint>(rows), GL_RGBA,
                         GL_UNSIGNED_BYTE, pixels);
        currentTexture = 0;
        bindFramebuffer(tex, 0);
        bindFbo(GL_READ_FRAMEBUFFER, nativeFbo);
        shadow.valid = false; // PS2X_GPU_LEAN: the draws set their state again
        gl.Disable(GL_SCISSOR_TEST);
        gl.BlitFramebuffer(0, 0, static_cast<GLint>(width), static_cast<GLint>(rows), 0, static_cast<GLint>(y0 * scaleY),
                           static_cast<GLint>(width * scale), static_cast<GLint>((y0 + rows) * scaleY), GL_COLOR_BUFFER_BIT,
                           GL_NEAREST);
        bindFbo(GL_FRAMEBUFFER, 0);
    }
    uint32_t currentLimitW = 1, currentLimitH = 1;

    std::atomic<uint64_t> drawCalls{0}, prims{0}, decodes{0}, writeBacks{0}, decodedTexels{0}, rtUploads{0}, missNew{0}, missGen{0}, feedbackCopies{0};

    Impl()
    {
        worker = std::thread([this] { workerLoop(); });
    }
    ~Impl()
    {
        call([this]
        {
            if (glReady) flushBatch(BrFrame);
            if (std::getenv("PS2X_GS_GPU_STATS"))
                reportBreaks(gpuPresents); // a replay's draws (gsreplay, rwrender)
            if (feedbackTexture) gl.DeleteTextures(1, &feedbackTexture);
            feedbackTexture = 0;
            if (objects && std::getenv("PS2X_GS_GPU_STATS"))
            {
                const auto &st = objects->stats();
                std::fprintf(stderr, "[gs-gpu] RenderWare objects: %llu drawn natively (%llu meshes, %llu hits, %.1f KB uploaded), %llu from their vertices\n",
                             (unsigned long long)objectDraws, (unsigned long long)st.meshes, (unsigned long long)st.meshHits,
                             st.uploadBytes / 1024.0, (unsigned long long)objectFallbacks);
            }
            objects.reset(); // GL objects: on this thread
        });
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            stop = true;
        }
        queueCv.notify_all();
        if (worker.joinable())
            worker.join();
        if (hwLinear && std::getenv("PS2X_GS_GPU_STATS"))
            std::fprintf(stderr, "[gs-gpu] hardware bilinear draws: %llu\n", (unsigned long long)hwLinearDraws);
        if (std::getenv("PS2X_GS_GPU_STATS"))
            std::fprintf(stderr, "[gs-gpu] texture misses: new %llu, changed pages %llu, decodes %llu\n",
                         (unsigned long long)missNew.load(), (unsigned long long)missGen.load(), (unsigned long long)decodes.load());
    }

    // ---------------------------------------------------------------- producer side
    // buzz-native: draws (one per primitive) are grouped on the producer side and handed over 64 at a time, or
    // before any other command (drain, call and every synchronous path go through one): one lock of the queue the
    // worker also takes per group instead of per primitive, in the same global order
    std::mutex pendingMutex;
    std::vector<Command> pending;
    void enqueue(Command &&command)
    {
        std::lock_guard<std::mutex> producer(pendingMutex);
        if (command.kind == Command::Kind::Draw)
        {
            pending.push_back(std::move(command));
            if (pending.size() >= 64u)
                handOver(nullptr);
            return;
        }
        handOver(&command);
    }
    void enqueueDraw(const GSPrimitiveBatch &batch) // as enqueue, built in place
    {
        std::lock_guard<std::mutex> producer(pendingMutex);
        Command &command = pending.emplace_back();
        command.kind = Command::Kind::Draw;
        command.batch = batch;
        if (pending.size() >= 64u)
            handOver(nullptr);
    }
    // a triangle list: one command, handed over once the pending commands hold about 64 primitives
    uint32_t pendingListPrims = 0;
    void enqueueList(const GSDrawState &state, const GSVertex *vertices, uint32_t count)
    {
        std::vector<uint8_t> data = takeSpare();
        data.assign(reinterpret_cast<const uint8_t *>(vertices), reinterpret_cast<const uint8_t *>(vertices + count));
        std::lock_guard<std::mutex> producer(pendingMutex);
        Command &command = pending.emplace_back();
        command.kind = Command::Kind::DrawList;
        command.batch.state = state;
        command.data = std::move(data);
        pendingListPrims += count / 3u;
        if (pending.size() + pendingListPrims >= 64u)
            handOver(nullptr);
    }
    void enqueueObject(const GSDrawState &state, const uint8_t *packet, uint32_t bytes)
    {
        std::vector<uint8_t> data = takeSpare();
        data.assign(packet, packet + bytes);
        std::lock_guard<std::mutex> producer(pendingMutex);
        Command &command = pending.emplace_back();
        command.kind = Command::Kind::DrawObject;
        command.batch.state = state;
        command.data = std::move(data);
        pendingListPrims += 16u;
        if (pending.size() + pendingListPrims >= 64u)
            handOver(nullptr);
    }
    // pendingMutex held
    void handOver(Command *last)
    {
        std::unique_lock<std::mutex> lock(queueMutex);
        // backpressure: the producers must not run arbitrarily far ahead
        idleCv.wait(lock, [&] { return queue.size() < 50000u || stop; });
        // the worker only sleeps on an empty queue: whoever made it non-empty has already woken it
        const bool wake = queue.empty();
        if (queue.empty())
            queue.swap(pending); // the common case: no command moves
        else
            for (Command &command : pending)
                queue.push_back(std::move(command));
        pending.clear();
        pendingListPrims = 0;
        if (last)
            queue.push_back(std::move(*last));
        const bool any = !queue.empty();
        lock.unlock();
        if (wake && any)
            queueCv.notify_one();
    }
    void drain()
    {
        // Wait for commands submitted before this call, not for global idleness:
        // the EE/VU producers can keep the queue nonempty indefinitely. In
        // particular, waiting for idleness here starves host presentation.
        call([] {});
    }
    // run fn on the GL worker after everything queued, wait for it
    void call(std::function<void()> fn)
    {
        std::promise<void> done;
        auto future = done.get_future();
        Command command;
        command.kind = Command::Kind::Call;
        command.fn = [&]
        {
            fn();
            done.set_value();
        };
        enqueue(std::move(command));
        future.wait();
    }

    // ---------------------------------------------------------------- worker
    void workerLoop()
    {
        pthread_setname_np(pthread_self(), "GsGpu");
        std::vector<Command> work;
        for (;;)
        {
            {
                std::unique_lock<std::mutex> lock(queueMutex);
                busy = false;
                idleCv.notify_all();
                queueCv.wait(lock, [&] { return !queue.empty() || stop; });
                if (stop && queue.empty())
                    return;
                busy = true;
                work.clear();
                work.swap(queue); // everything queued, in order
            }
            idleCv.notify_all(); // room in the queue
            if (!glReady && !initGl())
            {
                // no context (yet): keep the VRAM side right at least
                for (Command &command : work)
                    processWithoutGl(command);
                giveBackSpares(work);
                continue;
            }
            const auto start = std::chrono::steady_clock::now();
            ++wakes;
            for (Command &command : work)
                process(command);
            giveBackSpares(work);
            // buzz-native: PS2X_RWONLY=1 (rw/rw_only.h): the queues circulate by swap and keep the capacity of their
            // peak (50 000 commands of 448 bytes, 2 x 28 MiB, reached while loading): given back once it has passed
            if (buzz::rwonly::enabled() && work.capacity() > 8192u && work.size() < 1024u)
            {
                work.clear();
                work.shrink_to_fit();
            }
            bool more;
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                more = !queue.empty();
            }
            if (!more)
            {
                if (!merge || std::getenv("PS2X_GPU_MERGE_IDLE"))
                    flushBatch(BrIdle); // merging: the open batches wait for the next flush (every read path flushes)
                collectTimers(timerNext);
                // PS2X_GPU_LEAN: at most one flush per 2 ms (the worker wakes many times per frame; each flush also
                // wakes Mesa's threads); the presentation flushes its fence itself
                const auto now = std::chrono::steady_clock::now();
                if (!lean || now - lastIdleFlush >= std::chrono::milliseconds(2))
                {
                    gl.Flush();
                    lastIdleFlush = now;
                    ++idleFlushes;
                }
            }
            static const bool s_stats = std::getenv("PS2X_GS_GPU_STATS") != nullptr || buzz::glcount::enabled() || gpuTimerEnv();
            if (s_stats)
            {
                static auto s_last = std::chrono::steady_clock::now();
                static uint64_t s_busy = 0;
                s_busy += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
                const auto now = std::chrono::steady_clock::now();
                const double sec = std::chrono::duration<double>(now - s_last).count();
                if (sec >= 2.0)
                {
                    std::fprintf(stderr, "[gs-gpu] per s: prims=%.0f draws=%.0f decodes=%.0f decodedTexels=%.0f writebacks=%.0f rtUploads=%.0f feedback=%.0f textures=%zu texMB=%.1f evicted=%llu gpuPresents=%.0f busy=%.0f%% vtxKB=%.0f texResolves=%.0f texForced=%.0f wakes=%.0f flushes=%.0f\n",
                                 prims.exchange(0) / sec, drawCalls.exchange(0) / sec, decodes.exchange(0) / sec,
                                 decodedTexels.exchange(0) / sec, writeBacks.exchange(0) / sec, rtUploads.exchange(0) / sec,
                                 feedbackCopies.exchange(0) / sec, textures.size(), textureBytes / 1048576.0,
                                 static_cast<unsigned long long>(evictedTextures), static_cast<double>(gpuPresents) / sec,
                                 100.0 * s_busy / 1e9 / sec, vertexBytes / 1024.0 / sec, texResolves / sec, texForced / sec, wakes / sec, idleFlushes / sec);
                    vertexBytes = texResolves = texForced = wakes = idleFlushes = 0;
                    const uint64_t frames = gpuPresents;
                    gpuPresents = 0;
                    std::string causes = " weaves=" + std::to_string(weaves);
                    weaves = 0;
                    for (const auto &[tag, n] : wbCount)
                        causes += " wb[" + tag + "]=" + std::to_string(n);
                    for (const auto &[tag, n] : upCount)
                        causes += " up[" + tag + "]=" + std::to_string(n);
                    wbCount.clear();
                    upCount.clear();
                    std::fprintf(stderr, "[gs-gpu] causes over %.1f s:%s\n", sec, causes.c_str());
                    reportBreaks(frames);
                    buzz::glcount::report(sec);
                    reportGpuTime(sec);
                    s_last = now;
                    s_busy = 0;
                }
            }
            buzz::g_gsBusyNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                                std::chrono::steady_clock::now() - start)
                                                                .count()),
                                       std::memory_order_relaxed);
        }
    }

    void processWithoutGl(Command &command)
    {
        switch (command.kind)
        {
        case Command::Kind::LoadClut: cpu.LoadClut(command.tex0, command.texclut); clutHashValid = false; break;
        case Command::Kind::BeginTransfer:
            transfer = command.transfer;
            rasterRecording = -1;
            cpu.BeginTransfer(command.transfer);
            break;
        case Command::Kind::Upload:
            cpu.UploadImage(command.data.data(), static_cast<uint32_t>(command.data.size()));
            if (rasterRecording >= 0)
                rasterData(command.data);
            break;
        case Command::Kind::RasterMarker: rasterMarker(command.marker); break;
        case Command::Kind::Call: command.fn(); break;
        default: break;
        }
    }

    bool initGl()
    {
        boundDraw = boundRead = ~0u; // a new context: nothing bound yet
        {
            std::unique_lock<std::mutex> lock(g_contextMutex);
            if (!contextReady())
                g_contextCv.wait_for(lock, std::chrono::milliseconds(50), [] { return contextReady(); });
            if (!contextReady())
                return false;
        }
        if (!makeWorkerCurrent())
        {
            std::fprintf(stderr, "[gs-gpu] cannot make the GS context current\n");
            return false;
        }
        if (!gl.load())
            return false;
        const char *version = reinterpret_cast<const char *>(gl.GetString(GL_VERSION));
        es = version && std::strncmp(version, "OpenGL ES", 9) == 0;
        if (es)
        {
            const char *extensions = reinterpret_cast<const char *>(gl.GetString(GL_EXTENSIONS));
            dual = extensions && std::strstr(extensions, "GL_EXT_blend_func_extended") != nullptr;
            if (const char *env = std::getenv("PS2X_GL_ES_DUAL"); env && std::atoi(env) == 0)
                dual = false; // test of the fallback
            std::fprintf(stderr, "[gs-gpu] %s, %s\n", version,
                         dual ? "EXT_blend_func_extended" : "no dual-source blending: blend factor As / 128 stored as alpha");
        }
        const auto compile = [this](GLenum type, const char *body) -> GLuint
        {
            const GLuint shader = gl.CreateShader(type);
            const std::string text = shaderSource(body, es, dual);
            const char *source = text.c_str();
            gl.ShaderSource(shader, 1, &source, nullptr);
            gl.CompileShader(shader);
            GLint ok = 0;
            gl.GetShaderiv(shader, GL_COMPILE_STATUS, &ok);
            if (!ok)
            {
                char log[2048];
                gl.GetShaderInfoLog(shader, sizeof(log), nullptr, log);
                std::fprintf(stderr, "[gs-gpu] shader: %s\n", log);
            }
            return shader;
        };
        program = gl.CreateProgram();
        gl.AttachShader(program, compile(GL_VERTEX_SHADER, kVertexShader));
        gl.AttachShader(program, compile(GL_FRAGMENT_SHADER, kFragmentShader));
        gl.LinkProgram(program);
        GLint linked = 0;
        gl.GetProgramiv(program, GL_LINK_STATUS, &linked);
        if (!linked)
        {
            char log[2048];
            gl.GetProgramInfoLog(program, sizeof(log), nullptr, log);
            std::fprintf(stderr, "[gs-gpu] link: %s\n", log);
            return false;
        }
        presentProgram = gl.CreateProgram();
        gl.AttachShader(presentProgram, compile(GL_VERTEX_SHADER, kPresentVertexShader));
        gl.AttachShader(presentProgram, compile(GL_FRAGMENT_SHADER, kPresentFragmentShader));
        gl.LinkProgram(presentProgram);
        gl.GetProgramiv(presentProgram, GL_LINK_STATUS, &linked);
        if (!linked)
        {
            char log[2048];
            gl.GetProgramInfoLog(presentProgram, sizeof(log), nullptr, log);
            std::fprintf(stderr, "[gs-gpu] present link: %s\n", log);
            presentProgram = 0;
        }
        else
        {
            gl.UseProgram(presentProgram);
            gl.Uniform1i(gl.GetUniformLocation(presentProgram, "uTop"), 0);
            gl.Uniform1i(gl.GetUniformLocation(presentProgram, "uBottom"), 1);
            pu.topOrigin = gl.GetUniformLocation(presentProgram, "uTopOrigin");
            pu.bottomOrigin = gl.GetUniformLocation(presentProgram, "uBottomOrigin");
            pu.scale = gl.GetUniformLocation(presentProgram, "uScale");
            pu.mode = gl.GetUniformLocation(presentProgram, "uMode");
            gl.GenVertexArrays(1, &presentVao);
        }
        gl.UseProgram(program);
#define BUZZ_UNIFORM(field, name) u.field = gl.GetUniformLocation(program, name);
        BUZZ_UNIFORM(viewport, "uViewport") BUZZ_UNIFORM(tex, "uTex") BUZZ_UNIFORM(tme, "uTme") BUZZ_UNIFORM(fst, "uFst")
        BUZZ_UNIFORM(tfx, "uTfx") BUZZ_UNIFORM(tcc, "uTcc") BUZZ_UNIFORM(iip, "uIip") BUZZ_UNIFORM(linear, "uLinear")
        BUZZ_UNIFORM(fge, "uFge") BUZZ_UNIFORM(fba, "uFba") BUZZ_UNIFORM(pabe, "uPabe") BUZZ_UNIFORM(atst, "uAtst")
        BUZZ_UNIFORM(aref, "uAref") BUZZ_UNIFORM(atPass, "uAtPass") BUZZ_UNIFORM(texSize, "uTexSize")
        BUZZ_UNIFORM(texLimit, "uTexLimit") BUZZ_UNIFORM(texScale, "uTexScale") BUZZ_UNIFORM(wrap, "uWrap") BUZZ_UNIFORM(region, "uRegion") BUZZ_UNIFORM(texa, "uTexa") BUZZ_UNIFORM(fix, "uFix")
        BUZZ_UNIFORM(fogColor, "uFogColor")
        BUZZ_UNIFORM(dest, "uDest") BUZZ_UNIFORM(date, "uDate") BUZZ_UNIFORM(datm, "uDatm")
        BUZZ_UNIFORM(factorInAlpha, "uFactorInAlpha")
#undef BUZZ_UNIFORM
        gl.Uniform1i(u.tex, 0);
        gl.Uniform1i(u.dest, 1);
        {
            // default 2 on Android (Mali-G52, a round: batches +22 % VBlank, then objects -31 % GPU cycles), off elsewhere
            const char *env = std::getenv("PS2X_GS_SPEC");
#if defined(__ANDROID__)
            specWanted = env ? std::clamp(std::atoi(env), 0, 2) : 2;
#else
            specWanted = env ? std::clamp(std::atoi(env), 0, 2) : 0;
#endif
        }
        specAbSeconds = std::getenv("PS2X_GS_SPEC_AB") ? std::max(0, std::atoi(std::getenv("PS2X_GS_SPEC_AB"))) : 0;
        specAbFrom = std::getenv("PS2X_GS_SPEC_AB_FROM") ? std::clamp(std::atoi(std::getenv("PS2X_GS_SPEC_AB_FROM")), 0, 2) : 0;
        if (specAbSeconds > 0 && specWanted <= specAbFrom)
            specWanted = std::min(2, specAbFrom + 1);
        specLevel = specWanted;
        for (size_t i = 0; i < kUniformFields; ++i)
            reinterpret_cast<GLint *>(&recU)[i] = static_cast<GLint>(i);
        if (specLevel)
            std::fprintf(stderr, "[gs-gpu] specialised fragment programs for %s (PS2X_GS_SPEC=%d)\n", specLevel >= 2 ? "batches and objects" : "batches", specLevel);
        if (std::getenv("PS2X_RWGPU") && std::atoi(std::getenv("PS2X_RWGPU")) != 0)
        {
            objects = std::make_unique<buzz::rwrender::ObjectRenderer>();
            objectProgram = objects->initDraw(es, shaderSource(kFragmentShader, es, dual));
            if (!objectProgram)
            {
                std::fprintf(stderr, "[gs-gpu] native vertex stage unavailable: RenderWare objects drawn from their vertices\n");
                objects.reset();
            }
            else
            {
                const auto locate = [&](GLuint p, Uniforms &uo)
                {
                gl.UseProgram(p);
#define BUZZ_UNIFORM(field, name) uo.field = gl.GetUniformLocation(p, name);
                BUZZ_UNIFORM(viewport, "uViewport") BUZZ_UNIFORM(tex, "uTex") BUZZ_UNIFORM(tme, "uTme") BUZZ_UNIFORM(fst, "uFst")
                BUZZ_UNIFORM(tfx, "uTfx") BUZZ_UNIFORM(tcc, "uTcc") BUZZ_UNIFORM(iip, "uIip") BUZZ_UNIFORM(linear, "uLinear")
                BUZZ_UNIFORM(fge, "uFge") BUZZ_UNIFORM(fba, "uFba") BUZZ_UNIFORM(pabe, "uPabe") BUZZ_UNIFORM(atst, "uAtst")
                BUZZ_UNIFORM(aref, "uAref") BUZZ_UNIFORM(atPass, "uAtPass") BUZZ_UNIFORM(texSize, "uTexSize")
                BUZZ_UNIFORM(texLimit, "uTexLimit") BUZZ_UNIFORM(texScale, "uTexScale") BUZZ_UNIFORM(wrap, "uWrap") BUZZ_UNIFORM(region, "uRegion") BUZZ_UNIFORM(texa, "uTexa") BUZZ_UNIFORM(fix, "uFix")
                BUZZ_UNIFORM(fogColor, "uFogColor")
                BUZZ_UNIFORM(dest, "uDest") BUZZ_UNIFORM(date, "uDate") BUZZ_UNIFORM(datm, "uDatm")
                BUZZ_UNIFORM(factorInAlpha, "uFactorInAlpha")
#undef BUZZ_UNIFORM
                gl.Uniform1i(uo.tex, 0);
                gl.Uniform1i(uo.dest, 1);
                };
                locate(objectProgram, uo);
                runProgram = objects->runProgram();
                if (runProgram)
                    locate(runProgram, ur);
                gl.UseProgram(program);
            }
        }
        gl.GenVertexArrays(1, &vao);
        gl.BindVertexArray(vao);
        gl.GenBuffers(1, &vbo);
        gl.BindBuffer(GL_ARRAY_BUFFER, vbo);
        gl.VertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void *>(offsetof(Vertex, x)));
        gl.VertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Vertex), reinterpret_cast<void *>(offsetof(Vertex, r)));
        gl.VertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void *>(offsetof(Vertex, s)));
        gl.VertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void *>(offsetof(Vertex, fog)));
        for (GLuint i = 0; i < 4; ++i)
            gl.EnableVertexAttribArray(i);
        if (gl.ProvokingVertex)
            gl.ProvokingVertex(GL_LAST_VERTEX_CONVENTION);
        if (scale != 1u || scaleY != 1u)
        {
            pickProgram = gl.CreateProgram();
            gl.AttachShader(pickProgram, compile(GL_VERTEX_SHADER, kPresentVertexShader));
            gl.AttachShader(pickProgram, compile(GL_FRAGMENT_SHADER, kPickFragmentShader));
            gl.LinkProgram(pickProgram);
            gl.GetProgramiv(pickProgram, GL_LINK_STATUS, &linked);
            if (!linked)
            {
                std::fprintf(stderr, "[gs-gpu] pick link failed: write-backs by a nearest blit (driver dependent)\n");
                pickProgram = 0;
            }
            else
            {
                pickSource = gl.GetUniformLocation(pickProgram, "uSource");
                pickParams = gl.GetUniformLocation(pickProgram, "uPick");
                if (!presentVao)
                    gl.GenVertexArrays(1, &presentVao);
            }
            gl.UseProgram(program);
        }
        if (es)
        {
            depthPackProgram = gl.CreateProgram();
            gl.AttachShader(depthPackProgram, compile(GL_VERTEX_SHADER, kPresentVertexShader));
            gl.AttachShader(depthPackProgram, compile(GL_FRAGMENT_SHADER, kDepthPackFragmentShader));
            gl.LinkProgram(depthPackProgram);
            gl.GetProgramiv(depthPackProgram, GL_LINK_STATUS, &linked);
            if (!linked)
            {
                std::fprintf(stderr, "[gs-gpu] depth pack link failed\n");
                depthPackProgram = 0;
            }
            else
                depthPackSource = gl.GetUniformLocation(depthPackProgram, "uDepth");
            gl.UseProgram(program);
        }
        gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
        glReady = true;
        std::fprintf(stderr, "[gs-gpu] OpenGL GS backend ready\n");
        return true;
    }

    void process(Command &command)
    {
        switch (command.kind)
        {
        case Command::Kind::Draw:
            draw(command.batch.state, command.batch.vertices.data(), command.batch.vertexCount);
            break;
        case Command::Kind::DrawList:
            drawList(command.batch.state, reinterpret_cast<const GSVertex *>(command.data.data()),
                     static_cast<uint32_t>(command.data.size() / sizeof(GSVertex)));
            break;
        case Command::Kind::DrawObject:
            drawObject(command.batch.state, command.data.data(), static_cast<uint32_t>(command.data.size()));
            break;
        case Command::Kind::LoadClut:
            cpu.LoadClut(command.tex0, command.texclut);
            clutHashValid = false;
            if (textureCaptureLeft)
                if (FILE *f = std::fopen((textureCapturePrefix + "-transfers.log").c_str(), "a"))
                {
                    const auto &t = command.tex0;
                    std::fprintf(f, "clut tbp=%u cbp=%u cld=%u psm=%u colors=", t.tbp0,t.cbp,t.cld,t.psm);
                    for (unsigned i=0;i<16;++i) std::fprintf(f,"%08x ",unsigned(cpu.ClutData()[i])|(unsigned(cpu.ClutData()[i+256])<<16));
                    std::fprintf(f,"\n"); std::fclose(f);
                }
            texturesDirty = true;
            break;
        case Command::Kind::BeginTransfer:
            beginTransfer(command.transfer);
            break;
        case Command::Kind::Upload:
            upload(command.data);
            break;
        case Command::Kind::TextureFlush:
            cpu.TextureFlush();
            texturesDirty = true;
            break;
        case Command::Kind::RasterMarker:
            rasterMarker(command.marker);
            break;
        case Command::Kind::Call:
            flushBatch(BrCall);
            command.fn();
            break;
        }
    }

    // ---------------------------------------------------------------- VRAM side
    GSTransferCommand transfer{};
    uint32_t transferFirst = 0, transferEnd = 0;

    void beginTransfer(const GSTransferCommand &command)
    {
        transfer = command;
        rasterRecording = -1; // a record whose data stopped short stays incomplete (never replayed)
        if (textureCaptureLeft)
            if (FILE *f = std::fopen((textureCapturePrefix + "-transfers.log").c_str(), "a"))
            {
                std::fprintf(f,"transfer dir=%u dbp=%u dbw=%u psm=%u x=%u y=%u w=%u h=%u\n",command.direction,command.bitbltbuf.dbp,command.bitbltbuf.dbw,command.bitbltbuf.dpsm,command.trxpos.dsax,command.trxpos.dsay,command.trxreg.rrw,command.trxreg.rrh);
                std::fclose(f);
            }
        // TRXDIR selects host/local transfer direction. TRXPOS.dir only
        // controls the pixel traversal order for a local copy.
        const uint32_t dir = command.direction;
        if (dir == 0u) // host -> local: pages written by the coming uploads
        {
            pageRange(command.bitbltbuf.dbp, command.bitbltbuf.dbw, command.bitbltbuf.dpsm,
                      command.trxpos.dsay + command.trxreg.rrh, transferFirst, transferEnd);
            if (overlapsTargets(transferFirst, transferEnd))
            {
                flushBatch(BrTransfer);
                wbTag = "host->local";
                writeBackOverlapping(transferFirst, transferEnd);
            }
            cpu.BeginTransfer(command);
            return;
        }
        // local -> host or local -> local: the CPU side reads VRAM now
        flushBatch(BrTransfer);
        uint32_t sf, se;
        pageRange(command.bitbltbuf.sbp, command.bitbltbuf.sbw, command.bitbltbuf.spsm, command.trxpos.ssay + command.trxreg.rrh,
                  sf, se);
        wbTag = dir == 2u ? "local->local src" : "local->host";
        writeBackOverlapping(sf, se);
        if (dir == 2u)
        {
            pageRange(command.bitbltbuf.dbp, command.bitbltbuf.dbw, command.bitbltbuf.dpsm,
                      command.trxpos.dsay + command.trxreg.rrh, transferFirst, transferEnd);
            wbTag = "local->local dst";
            writeBackOverlapping(transferFirst, transferEnd);
        }
        cpu.BeginTransfer(command);
        if (dir == 2u)
            vramChanged(transferFirst, transferEnd);
    }

    void upload(const std::vector<uint8_t> &data)
    {
        if (textureCaptureLeft)
            if (FILE *f = std::fopen((textureCapturePrefix + "-transfers.log").c_str(), "a"))
            {
                std::fprintf(f,"upload bytes=%zu data=",data.size());
                for (unsigned i=0;i<std::min<size_t>(64,data.size());++i) std::fprintf(f,"%02x",data[i]);
                std::fprintf(f,"\n"); std::fclose(f);
            }
        cpu.UploadImage(data.data(), static_cast<uint32_t>(data.size()));
        vramChanged(transferFirst, transferEnd);
        if (rasterRecording >= 0)
            rasterData(data);
    }

    // ---- texture uploads by RwRaster (rw/rw_raster.h, PS2X_RWRASTER=1) ----
    // A record keeps the IMAGE data of one upload. A transfer that fills whole pages of its format (the buffer's full
    // width from (0, 0), a whole number of page rows; not the formats that keep part of each word) writes exactly the
    // VRAM bytes [dbp × 256, + pages × 8192), whatever dbp: the record keeps those bytes and a replay of the same shape
    // copies them to its own dbp (no swizzle; the hashes of the VRAM pages they fill are reused at the same offset in a
    // page, the texture cache of sky2 moves rasters around). Other replays upload the kept data again.
    struct RasterRecord
    {
        GSTransferCommand transfer{};
        std::vector<uint8_t> bytes;
        uint32_t expected = 0;
        bool complete = false;
        std::vector<uint8_t> image;   // the VRAM bytes the transfer wrote (empty: not whole pages)
        uint32_t imageOffset = 0;     // dbp % 32 when the hashes were taken
        std::vector<uint64_t> hashes; // of the VRAM pages entirely inside the image, in order
    };
    std::vector<RasterRecord> rasterRecords; // by id (dense, given by the EE side)
    int rasterRecording = -1;
    bool rasterVerifying = false;
    std::vector<uint8_t> rasterVerifyBytes;
    uint64_t rasterCount[6] = {}; // recorded, replayed as VRAM bytes, uploaded again, missing, verify mismatches (data, VRAM)
    uint64_t rasterImageBytes = 0, rasterMarkers = 0, rasterCompared = 0;
    const uint64_t rasterDebug = std::getenv("PS2X_RWRASTER_DEBUG") ? std::strtoull(std::getenv("PS2X_RWRASTER_DEBUG"), nullptr, 10) : 0;

    static uint32_t transferBytes(const GSTransferCommand &t)
    {
        uint32_t bits;
        switch (t.bitbltbuf.dpsm)
        {
        case GS_PSM_CT32: case GS_PSM_Z32: bits = 32u; break;
        case GS_PSM_CT24: case GS_PSM_Z24: bits = 24u; break;
        case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S: bits = 16u; break;
        case GS_PSM_T8: case GS_PSM_T8H: bits = 8u; break;
        case GS_PSM_T4: case GS_PSM_T4HL: case GS_PSM_T4HH: bits = 4u; break;
        default: return 0u;
        }
        return static_cast<uint32_t>(static_cast<uint64_t>(t.trxreg.rrw) * t.trxreg.rrh * bits / 8u);
    }

    static bool sameShape(const GSTransferCommand &a, const GSTransferCommand &b)
    {
        return a.bitbltbuf.dbw == b.bitbltbuf.dbw && a.bitbltbuf.dpsm == b.bitbltbuf.dpsm && a.trxpos.dsax == b.trxpos.dsax &&
               a.trxpos.dsay == b.trxpos.dsay && a.trxreg.rrw == b.trxreg.rrw && a.trxreg.rrh == b.trxreg.rrh;
    }

    // VRAM bytes written by a transfer that fills whole pages of its format (0: it does not)
    static uint32_t imageBytes(const GSTransferCommand &t)
    {
        const uint8_t psm = t.bitbltbuf.dpsm;
        if (psm == GS_PSM_CT24 || psm == GS_PSM_Z24 || psm == GS_PSM_T8H || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH)
            return 0u;
        uint32_t pw, ph;
        pageSize(psm, pw, ph);
        const uint32_t width = std::max<uint32_t>(1u, t.bitbltbuf.dbw) * 64u;
        if (t.trxpos.dsax || t.trxpos.dsay || t.trxreg.rrw != width || width % pw || !t.trxreg.rrh || t.trxreg.rrh % ph)
            return 0u;
        const uint64_t bytes = static_cast<uint64_t>(width / pw) * (t.trxreg.rrh / ph) * 8192u;
        return t.bitbltbuf.dbp * 256ull + bytes <= 512u * 8192u ? static_cast<uint32_t>(bytes) : 0u;
    }

    void keepImage(RasterRecord &r)
    {
        r.image.clear();
        r.hashes.clear();
        const uint32_t n = imageBytes(r.transfer), start = r.transfer.bitbltbuf.dbp * 256u;
        if (!n)
            return;
        r.image.assign(vram + start, vram + start + n);
        r.imageOffset = r.transfer.bitbltbuf.dbp & 31u;
        for (uint32_t page = (start + 8191u) / 8192u; page < (start + n) / 8192u; ++page)
        {
            refreshPage(page);
            r.hashes.push_back(pageHash[page]);
        }
    }

    void rasterData(const std::vector<uint8_t> &data)
    {
        const int id = rasterRecording;
        RasterRecord &r = rasterRecords[id];
        std::vector<uint8_t> &into = rasterVerifying ? rasterVerifyBytes : r.bytes;
        into.insert(into.end(), data.begin(), data.end());
        if (into.size() < r.expected)
            return;
        into.resize(r.expected);
        rasterRecording = -1;
        if (rasterVerifying)
        {
            if (rasterVerifyBytes != r.bytes && ++rasterCount[4] <= rasterDebug)
                std::fprintf(stderr, "[gs-gpu] rwraster: mismatch id %d dbp %u psm %u %ux%u\n", id, transfer.bitbltbuf.dbp,
                             transfer.bitbltbuf.dpsm, transfer.trxreg.rrw, transfer.trxreg.rrh);
            // what a replay would have written: the kept image at this dbp, and the hashes at the same page offset
            if (!r.image.empty() && sameShape(r.transfer, transfer))
            {
                const uint32_t start = transfer.bitbltbuf.dbp * 256u, end = start + static_cast<uint32_t>(r.image.size());
                bool same = std::memcmp(vram + start, r.image.data(), r.image.size()) == 0;
                if ((transfer.bitbltbuf.dbp & 31u) == r.imageOffset)
                    for (uint32_t page = (start + 8191u) / 8192u, i = 0; page < end / 8192u; ++page, ++i)
                    {
                        refreshPage(page);
                        same = same && pageHash[page] == r.hashes[i];
                    }
                ++rasterCompared;
                if (!same && ++rasterCount[5] <= rasterDebug)
                    std::fprintf(stderr, "[gs-gpu] rwraster: VRAM mismatch id %d dbp %u (recorded at %u)\n", id, transfer.bitbltbuf.dbp,
                                 r.transfer.bitbltbuf.dbp);
            }
            r.bytes.swap(rasterVerifyBytes);
            r.transfer = transfer;
        }
        r.complete = true;
        keepImage(r);
    }

    void rasterMarker(uint64_t value)
    {
        const uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFu), op = static_cast<uint32_t>((value >> 24) & 0xFFu);
        rasterRecording = -1;
        if (id >= rasterRecords.size())
            rasterRecords.resize(id + 1u);
        RasterRecord &r = rasterRecords[id];
        if (++rasterMarkers % 20000u == 0u)
            reportRasters();
        if (rasterMarkers <= rasterDebug)
            std::fprintf(stderr, "[gs-gpu] rwraster: marker %u id %u (%s) dbp %u psm %u %ux%u\n", op, id,
                         r.complete ? "recorded" : "missing", transfer.bitbltbuf.dbp, transfer.bitbltbuf.dpsm, transfer.trxreg.rrw,
                         transfer.trxreg.rrh);
        if (op == buzz::rwraster::kRecord || op == buzz::rwraster::kVerify)
        {
            rasterVerifying = op == buzz::rwraster::kVerify && r.complete;
            rasterVerifyBytes.clear();
            if (!rasterVerifying)
            {
                r = RasterRecord{};
                r.transfer = transfer;
                r.expected = transferBytes(transfer);
                ++rasterCount[0];
            }
            if (transfer.direction == 0u && r.expected)
                rasterRecording = static_cast<int>(id);
            return;
        }
        if (op != buzz::rwraster::kReplay)
            return;
        if (!r.complete || transfer.direction != 0u)
        {
            ++rasterCount[3]; // the EE side replays only what it recorded: a capture started after the record
            return;
        }
        if (!r.image.empty() && sameShape(r.transfer, transfer))
        {
            const uint32_t start = transfer.bitbltbuf.dbp * 256u, end = start + static_cast<uint32_t>(r.image.size());
            const uint32_t first = start / 8192u, last = (end + 8191u) / 8192u;
            std::memcpy(vram + start, r.image.data(), r.image.size());
            const bool sameOffset = (transfer.bitbltbuf.dbp & 31u) == r.imageOffset;
            for (uint32_t page = first, i = 0; page < last; ++page)
            {
                const bool whole = page * 8192u >= start && (page + 1u) * 8192u <= end;
                if (whole && sameOffset)
                {
                    if (pageHash[page] != r.hashes[i])
                        pageHash[page] = r.hashes[i], ++pageGen[page];
                    pageDirty[page] = 0u;
                }
                else
                    pageDirty[page] = 1u;
                i += whole;
            }
            cpu.VramWritten();
            texturesDirty = true;
            for (RenderTarget &rt : targets)
                markTargetVram(rt, first, last);
            rasterImageBytes += r.image.size();
            ++rasterCount[1];
            return;
        }
        cpu.UploadImage(r.bytes.data(), static_cast<uint32_t>(r.bytes.size()));
        vramChanged(transferFirst, transferEnd);
        r.transfer = transfer;
        keepImage(r);
        ++rasterCount[2];
    }

    void reportRasters()
    {
        uint64_t kept = 0;
        for (const RasterRecord &r : rasterRecords)
            kept += r.bytes.size() + r.image.size();
        std::fprintf(stderr, "[gs-gpu] rwraster: %zu records (%.1f MiB), recorded %llu, replayed into VRAM %llu "
                             "(%.0f MiB copied), resent %llu, missing %llu, mismatches checked %llu (VRAM %llu of %llu)\n",
                     rasterRecords.size(), kept / 1048576.0, static_cast<unsigned long long>(rasterCount[0]),
                     static_cast<unsigned long long>(rasterCount[1]), rasterImageBytes / 1048576.0,
                     static_cast<unsigned long long>(rasterCount[2]), static_cast<unsigned long long>(rasterCount[3]),
                     static_cast<unsigned long long>(rasterCount[4]), static_cast<unsigned long long>(rasterCount[5]),
                     static_cast<unsigned long long>(rasterCompared));
    }

    // VRAM pages [first, end) may have new content: their hash is checked (and generation bumped) when a texture
    // reading them is next validated; render targets on them are refreshed from VRAM before their next GPU use
    void vramChanged(uint32_t first, uint32_t end)
    {
        for (uint32_t page = first; page < end && page < 512u; ++page)
            pageDirty[page] = 1u;
        texturesDirty = true;
        for (RenderTarget &rt : targets)
            markTargetVram(rt, first, end);
    }
    void markTargetVram(RenderTarget &rt, uint32_t first, uint32_t end)
    {
        uint32_t pw, ph;
        pageSize(rt.psm, pw, ph);
        const uint32_t perRow = std::max(1u, (rt.fbw*64u + pw-1u)/pw);
        const uint32_t base = rt.fbp;
        const uint32_t limit = std::min(512u, base + ((rt.height+ph-1u)/ph)*perRow);
        first = std::max(first, base);
        end = std::min(end, limit);
        if (first >= end) return;
        rt.vramY0 = std::min(rt.vramY0, ((first-base)/perRow)*ph);
        rt.vramY1 = std::max(rt.vramY1, std::min(rt.height, ((end-base+perRow-1u)/perRow)*ph));
        rt.vramNewer = true;
    }
    // PS2X_GPU_LEAN: the CPU backend's CLUT loads reuse their entries while their source pages keep this stamp
    static uint64_t pagesStamp(void *ctx, uint32_t first, uint32_t end)
    {
        Impl &self = *static_cast<Impl *>(ctx);
        if (!self.glReady || first >= end || end > 512u)
            return 0u;
        uint64_t stamp = 0x84222325CBF29CE4ull;
        for (uint32_t page = first; page < end; ++page)
        {
            self.refreshPage(page);
            stamp = (stamp ^ self.pageHash[page]) * 0x100000001B3ull + page;
        }
        return stamp | 1u;
    }
    void refreshPage(uint32_t page)
    {
        if (!pageDirty[page])
            return;
        pageDirty[page] = 0u;
        const uint64_t h = lean ? hashPage(vram + page * 8192u, 8192u) : hashBytes(vram + page * 8192u, 8192u);
        if (h != pageHash[page])
        {
            pageHash[page] = h;
            ++pageGen[page];
        }
    }

    bool dirtyRange(const RenderTarget &rt, uint32_t &first, uint32_t &end) const
    {
        if (!rt.gpuNewer || rt.dirtyY0 >= rt.dirtyY1)
            return false;
        uint32_t pw, ph;
        pageSize(rt.psm, pw, ph);
        const uint32_t perRow = std::max<uint32_t>(1u, (rt.fbw * 64u + pw - 1u) / pw);
        pageRange(GSInternal::framePageBaseToBlock(rt.fbp), rt.fbw, rt.psm, rt.dirtyY1, first, end);
        first = std::min<uint32_t>(512u, first + (rt.dirtyY0 / ph) * perRow);
        return first < end;
    }

    bool overlapsTargets(uint32_t first, uint32_t end) const
    {
        for (const RenderTarget &rt : targets)
        {
            uint32_t dirtyFirst, dirtyEnd;
            if (dirtyRange(rt, dirtyFirst, dirtyEnd) && dirtyFirst < end && first < dirtyEnd)
                return true;
        }
        return false;
    }

    void writeBack(RenderTarget &rt)
    {
        if (!rt.gpuNewer || rt.used == 0u)
            return;
        flushBatch();
        uint32_t dirtyFirst, dirtyEnd;
        if (!dirtyRange(rt, dirtyFirst, dirtyEnd))
            return;
        const uint32_t rows = rt.dirtyY1 - rt.dirtyY0;
        std::vector<uint32_t> pixels(static_cast<size_t>(rt.width) * rows);
        readTargetRows(rt.tex, rt.width, rt.dirtyY0, rows, pixels.data());
        if (color16(rt.psm))
            for (uint32_t &p : pixels) p=packColor16(p);
        cpu.WriteRect(rt.psm, GSInternal::framePageBaseToBlock(rt.fbp), rt.fbw, 0, rt.dirtyY0, rt.width, rows, pixels.data());
        rt.dirtyY0 = rt.height;
        rt.dirtyY1 = 0;
        // Different GPU textures can represent the same PS2 VRAM (another
        // base, stride or format). They must observe this write on reuse.
        for (RenderTarget &other : targets)
            if (&other != &rt)
                markTargetVram(other, dirtyFirst, dirtyEnd);
        rt.gpuNewer = false;
        writeBacks.fetch_add(1u, std::memory_order_relaxed);
        ++wbCount[std::string(wbTag) + " fbp=" + std::to_string(rt.fbp) + "/" + std::to_string(rt.fbw) + "/" + std::to_string(rt.psm) +
                  " rows " + std::to_string(rows)];
        wbTag = "?";
        // the write-back is VRAM content too (textures reading it are decoded again)
        for (uint32_t page = dirtyFirst; page < dirtyEnd; ++page)
            pageDirty[page] = 1u;
        texturesDirty = true;
    }

    void writeBackOverlapping(uint32_t first, uint32_t end)
    {
        for (RenderTarget &rt : targets)
        {
            uint32_t dirtyFirst, dirtyEnd;
            if (dirtyRange(rt, dirtyFirst, dirtyEnd) && dirtyFirst < end && first < dirtyEnd)
                writeBack(rt);
        }
    }

    void uploadTarget(RenderTarget &rt, uint32_t y0, uint32_t y1)
    {
        flushBatch();
        const uint32_t rows = y1-y0;
        std::vector<uint32_t> pixels(static_cast<size_t>(rt.width)*rows);
        cpu.ReadRect(rt.psm, GSInternal::framePageBaseToBlock(rt.fbp), rt.fbw, 0, y0, rt.width, rows, pixels.data());
        if (color16(rt.psm))
            for (uint32_t &p : pixels) p=unpackColor16(p);
        rtUploads.fetch_add(1u, std::memory_order_relaxed);
        ++upCount[std::string(upTag) + " fbp=" + std::to_string(rt.fbp) + "/" + std::to_string(rt.fbw) + "/" + std::to_string(rt.psm) +
                  " rows " + std::to_string(y0) + "-" + std::to_string(y1)];
        upTag = "?";
        writeTargetRows(rt.tex, rt.width, y0, rows, pixels.data());
        if (y0 == rt.vramY0) rt.vramY0 = y1;
        else if (y1 == rt.vramY1) rt.vramY1 = y0;
        // A middle interval can leave two dirty ranges. Keep their enclosing
        // interval conservatively; a subsequent sync will retain GPU writes.
        rt.vramNewer = rt.vramY0 < rt.vramY1;
        if (!rt.vramNewer) { rt.vramY0=rt.height; rt.vramY1=0u; }
    }

    void syncTarget(RenderTarget &rt, uint32_t y0=0u, uint32_t y1=1024u)
    {
        y0=std::min(y0,rt.height); y1=std::min(y1,rt.height);
        if (y0 >= y1) return;
        uint32_t first, end, pw, ph;
        pageSize(rt.psm,pw,ph);
        const uint32_t perRow=std::max(1u,(rt.fbw*64u+pw-1u)/pw);
        pageRange(GSInternal::framePageBaseToBlock(rt.fbp), rt.fbw, rt.psm, y1, first, end);
        first=std::min(512u,first+(y0/ph)*perRow);
        for (RenderTarget &other : targets)
        {
            uint32_t dirtyFirst, dirtyEnd;
            if (&other != &rt && dirtyRange(other, dirtyFirst, dirtyEnd) && dirtyFirst < end && first < dirtyEnd)
            {
                wbTag = "sync other target";
                writeBack(other);
            }
        }
        const uint32_t uploadY0=std::max(y0,rt.vramY0), uploadY1=std::min(y1,rt.vramY1);
        if (rt.vramNewer && uploadY0 < uploadY1)
        {
            // Palette uploads commonly touch unused rows of a cached target.
            // Preserve unrelated GPU rows in place, without a full readback.
            if (rt.gpuNewer && rt.dirtyY0 < uploadY1 && uploadY0 < rt.dirtyY1)
            {
                wbTag = "sync self";
                writeBack(rt);
            }
            upTag = "sync";
            uploadTarget(rt,uploadY0,uploadY1);
        }
    }

    // ---------------------------------------------------------------- targets
    RenderTarget &target(uint32_t fbp, uint32_t fbw, uint8_t psm)
    {
        for (RenderTarget &rt : targets)
            if (rt.fbp == fbp && rt.fbw == fbw && rt.psm == psm)
                return rt;
        RenderTarget rt;
        rt.fbp = fbp;
        rt.fbw = std::max<uint32_t>(fbw, 1u);
        rt.psm = psm;
        rt.width = std::min<uint32_t>(rt.fbw * 64u, 2048u);
        rt.height = rtRows(rt.height);
        gl.GenTextures(1, &rt.tex);
        gl.BindTexture(GL_TEXTURE_2D, rt.tex);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, rt.width * scale, rt.height * scaleY, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        currentTexture = 0;
        pageRange(GSInternal::framePageBaseToBlock(fbp), rt.fbw, psm, 1u, rt.pageFirst, rt.pageEnd);
        rt.vramNewer = true;
        rt.vramY0 = 0u; rt.vramY1 = rt.height;
        targets.push_back(rt);
        syncTarget(targets.back());
        return targets.back();
    }

    // PS2X_GS_RT_ROWS=N (measurement only, wrong picture where the game draws lower): targets of N rows instead of
    // 1024, to see what a tiler pays for the rows of a target no frame shows
    static uint32_t rtRows(uint32_t rows)
    {
        static const int s_rows = std::getenv("PS2X_GS_RT_ROWS") ? std::atoi(std::getenv("PS2X_GS_RT_ROWS")) : 0;
        return s_rows > 0 ? std::min<uint32_t>(rows, static_cast<uint32_t>(s_rows)) : rows;
    }
    DepthTarget &depthTarget(uint32_t zbp, uint32_t fbw, uint8_t psm)
    {
        for (DepthTarget &d : depths)
            if (d.zbp == zbp && d.fbw == fbw && d.psm == psm)
                return d;
        DepthTarget d;
        d.zbp = zbp;
        d.fbw = std::max<uint32_t>(fbw, 1u);
        d.psm = psm;
        d.width = std::min<uint32_t>(d.fbw * 64u, 2048u);
        d.height = rtRows(d.height);
        std::vector<uint32_t> raw(static_cast<size_t>(d.width) * d.height);
        cpu.ReadRect(psm, GSInternal::framePageBaseToBlock(zbp), d.fbw, 0, 0, d.width, d.height, raw.data());
        std::vector<float> depth(raw.size() * scale * scaleY);
        const double unit = 1.0 / static_cast<double>(zMax(psm));
        for (uint32_t y = 0; y < d.height * scaleY; ++y)
            for (uint32_t x = 0; x < d.width * scale; ++x)
                depth[static_cast<size_t>(y) * d.width * scale + x] = static_cast<float>(
                    static_cast<double>(raw[static_cast<size_t>(y / scaleY) * d.width + x / scale] & zMax(psm)) * unit);
        gl.GenTextures(1, &d.tex);
        gl.BindTexture(GL_TEXTURE_2D, d.tex);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        // PS2X_GS_DEPTH24=1 (measurement only, inexact for 32-bit Z): a 24-bit integer depth buffer instead of the
        // 32-bit float one, which a mobile GPU may test and store at a lower rate
        static const bool s_depth24 = std::getenv("PS2X_GS_DEPTH24") && std::atoi(std::getenv("PS2X_GS_DEPTH24")) != 0;
        if (s_depth24)
        {
            std::vector<uint32_t> ints(depth.size());
            for (size_t i = 0; i < depth.size(); ++i)
                ints[i] = static_cast<uint32_t>(std::min(1.0, static_cast<double>(depth[i])) * 4294967295.0);
            gl.TexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, d.width * scale, d.height * scaleY, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, ints.data());
        }
        else
            gl.TexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, d.width * scale, d.height * scaleY, 0, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
        currentTexture = 0;
        depths.push_back(d);
        return depths.back();
    }

    // buzz-native: framebuffer bindings cached (PS2X_GL_FBO_CACHE=0 to bind always). On a tiler (Mali-G52 of the TCL
    // TV) binding the framebuffer again, even the same one, ended the render pass at nearly every draw: 80 % of the
    // GsGpu's time in glBindFramebuffer
    GLuint boundDraw = ~0u, boundRead = ~0u;
    void bindFbo(GLenum target, GLuint fbo)
    {
        static const bool s_cache = !(std::getenv("PS2X_GL_FBO_CACHE") && std::atoi(std::getenv("PS2X_GL_FBO_CACHE")) == 0);
        const bool draw = target != GL_READ_FRAMEBUFFER, read = target != GL_DRAW_FRAMEBUFFER;
        if (s_cache && (!draw || boundDraw == fbo) && (!read || boundRead == fbo))
            return;
        gl.BindFramebuffer(target, fbo);
        if (draw)
            boundDraw = fbo;
        if (read)
            boundRead = fbo;
    }
    void bindFramebuffer(GLuint color, GLuint depth)
    {
        const uint64_t id = (static_cast<uint64_t>(color) << 32) | depth;
        auto found = framebuffers.find(id);
        GLuint fbo;
        if (found == framebuffers.end())
        {
            gl.GenFramebuffers(1, &fbo);
            bindFbo(GL_FRAMEBUFFER, fbo);
            gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
            if (depth)
                gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
            const GLenum status = gl.CheckFramebufferStatus(GL_FRAMEBUFFER);
            if (status != GL_FRAMEBUFFER_COMPLETE)
                std::fprintf(stderr, "[gs-gpu] incomplete framebuffer 0x%x\n", status);
            framebuffers.emplace(id, fbo);
        }
        else
        {
            fbo = found->second;
            bindFbo(GL_FRAMEBUFFER, fbo);
        }
    }

    unsigned textureCaptureLeft = 0, textureCaptureIndex = 0;
    std::unordered_map<uint64_t, bool> textureCaptureSeen;
    std::string textureCapturePrefix;

    void armTextureCapture()
    {
        const char *prefix = std::getenv("PS2X_GS_TEX_CAPTURE");
        if (!prefix) return;
        if (FILE *f = std::fopen(prefix, "r"))
        {
            unsigned count = 64;
            std::fscanf(f, "%u", &count);
            std::fclose(f);
            std::remove(prefix);
            textureCaptureLeft = std::min(count, 1000u);
            textureCaptureSeen.clear();
            textureCapturePrefix = prefix;
            std::fprintf(stderr, "[texture-capture] armed %u textures: %s\n", textureCaptureLeft, prefix);
        }
    }

    void captureTexture(const GSDrawState &state, const TextureKey &key)
    {
        if (!textureCaptureLeft) return;
        const uint64_t hash = hashBytes(reinterpret_cast<const uint8_t *>(&key), sizeof(key));
        if (!textureCaptureSeen.emplace(hash, true).second) return;
        --textureCaptureLeft;
        const auto &t = state.context.tex0;
        const uint32_t w = 1u << std::min<unsigned>(t.tw, 10), h = 1u << std::min<unsigned>(t.th, 10);
        std::vector<uint32_t> pixels(static_cast<size_t>(w)*h);
        cpu.DecodeTexture(state, pixels.data());
        char suffix[180];
        std::snprintf(suffix, sizeof(suffix), "_%04u_tbp%u_psm%u_%ux%u_cb%u",
                      textureCaptureIndex++, t.tbp0, t.psm, w, h, t.cbp);
        const std::string base = textureCapturePrefix + suffix;
        if (FILE *f = std::fopen((base + ".ppm").c_str(), "wb"))
        {
            std::fprintf(f, "P6\n%u %u\n255\n", w*2, h);
            for (uint32_t y = 0; y < h; ++y)
            {
                for (uint32_t x = 0; x < w; ++x)
                {
                    const uint32_t p = pixels[y*w+x];
                    const uint8_t rgb[] = {uint8_t(p),uint8_t(p>>8),uint8_t(p>>16)};
                    std::fwrite(rgb, 3, 1, f);
                }
                for (uint32_t x = 0; x < w; ++x)
                {
                    const uint8_t a = std::min(255u, (pixels[y*w+x]>>24)*2u);
                    const uint8_t rgb[] = {a,a,a};
                    std::fwrite(rgb, 3, 1, f);
                }
            }
            std::fclose(f);
        }
        if (FILE *f = std::fopen((base + ".vram").c_str(), "wb"))
        {
            uint32_t first, end;
            pageRange(t.tbp0, t.tbw, t.psm, h, first, end);
            const uint32_t range[] = {first*8192u, (end-first)*8192u};
            std::fwrite(range, sizeof(range), 1, f);
            std::fwrite(vram + range[0], range[1], 1, f);
            std::fclose(f);
        }
        if (FILE *f = std::fopen((base + ".state").c_str(), "wb"))
        {
            std::fwrite(&state, sizeof(state), 1, f);
            std::fwrite(cpu.ClutData(), 1024, 1, f);
            std::fclose(f);
        }
    }

    // Reading from the colour attachment being rendered is undefined in GL 3.3.
    // Copy on the GPU after earlier primitives have been flushed, before binding
    // the attachment for the next draw. No framebuffer readback is needed.
    GLuint snapshotFeedback(const RenderTarget &rt, uint32_t x0=0u, uint32_t y0=0u,
                            uint32_t x1=UINT32_MAX, uint32_t y1=UINT32_MAX)
    {
        bindFramebuffer(rt.tex, 0);
        gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
        gl.ActiveTexture(GL_TEXTURE0);
        if (!feedbackTexture) gl.GenTextures(1, &feedbackTexture);
        gl.BindTexture(GL_TEXTURE_2D, feedbackTexture);
        if (feedbackWidth != rt.width || feedbackHeight != rt.height)
        {
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, rt.width * scale, rt.height * scaleY, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            feedbackWidth = rt.width; feedbackHeight = rt.height;
        }
        x0=std::min(x0,rt.width); x1=std::min(x1,rt.width);
        y0=std::min(y0,rt.height); y1=std::min(y1,rt.height);
        if (x0 < x1 && y0 < y1)
        {
            gl.CopyTexSubImage2D(GL_TEXTURE_2D, 0, x0 * scale, y0 * scaleY, x0 * scale, y0 * scaleY, (x1 - x0) * scale, (y1 - y0) * scaleY);
            feedbackCopies.fetch_add(1u, std::memory_order_relaxed);
        }
        return feedbackTexture;
    }

    // ---------------------------------------------------------------- textures
    // texture for the draw's TEX0: a render target sampled in place, or a decoded (cached) copy of VRAM
    GLuint resolveTexture(const GSDrawState &state, uint32_t &limitW, uint32_t &limitH)
    {
        const GSTex0Reg &tex = state.context.tex0;
        const uint32_t tw = std::min<uint32_t>(tex.tw, 10u), th = std::min<uint32_t>(tex.th, 10u);
        uint32_t first, end;
        pageRange(tex.tbp0, tex.tbw, tex.psm, 1u << th, first, end);
        lastTexTarget = -1;
        lastTexTexa = 0u;
        lastTexAlphaLo = 0u;
        lastTexAlphaHi = 255u;
        for (RenderTarget &rt : targets)
        {
            if (!(rt.pageFirst < end && first < rt.pageEnd))
                continue;
            if (tex.psm == rt.psm && (tex.tbp0 & 31u) == 0u && tex.tbp0 / 32u == rt.fbp && tex.tbw == rt.fbw)
            {
                syncTarget(rt, sampleY0, sampleY1);
                // RGB16 / RGB24: the shader quantizes and applies TEXA, which a CPU decode would do after a write-back
                if (tex.psm != GS_PSM_CT32)
                    lastTexTexa = (color16(tex.psm) ? 2u : 1u) | (static_cast<uint32_t>(state.texa.ta0) << 8) |
                                  (static_cast<uint32_t>(state.texa.ta1) << 16) | (state.texa.aem ? 1u << 24 : 0u);
                limitW = rt.width;
                limitH = rt.height;
                if (rt.fbp == state.context.frame.fbp && rt.fbw == std::max<uint32_t>(1u, state.context.frame.fbw) &&
                    rt.psm == state.context.frame.psm)
                {
                    syncTarget(rt);
                    flushBatch(BrFeedback);
                    return snapshotFeedback(rt);
                }
                lastTexTarget = static_cast<int>(&rt - targets.data());
                return rt.tex;
            }
            // reinterpreted: decoded from VRAM, which needs the target's GPU rows only where the texture lies
            uint32_t dirtyFirst, dirtyEnd;
            if (!dirtyRange(rt, dirtyFirst, dirtyEnd) || !(dirtyFirst < end && first < dirtyEnd))
                continue;
            wbTag = "texture reinterpreted";
            writeBack(rt);
        }
        const bool indexed = tex.psm == GS_PSM_T8 || tex.psm == GS_PSM_T8H || tex.psm == GS_PSM_T4 ||
                             tex.psm == GS_PSM_T4HL || tex.psm == GS_PSM_T4HH;
        TextureKey k{};
        k.tbp0 = tex.tbp0;
        k.tbw = tex.tbw;
        k.psm = tex.psm;
        k.tw = tw;
        k.th = th;
        if (indexed)
        {
            k.cpsm = tex.cpsm;
            k.csm = tex.csm;
            k.csa = tex.csa;
            const bool four = tex.psm == GS_PSM_T4 || tex.psm == GS_PSM_T4HL || tex.psm == GS_PSM_T4HH;
            const bool clut16 = tex.cpsm == GS_PSM_CT16 || tex.cpsm == GS_PSM_CT16S;
            const uint16_t *clut = cpu.ClutData();
            // the whole CLUT buffer: entries used depend on CSA/CSM (cheap to hash, 1 KiB)
            if (!lean || !clutHashValid)
            {
                clutHashValue = lean ? hashPage(reinterpret_cast<const uint8_t *>(clut), 1024u) : hashBytes(reinterpret_cast<const uint8_t *>(clut), 1024u);
                clutHashValid = true;
            }
            k.clutHash = clutHashValue ^ (four ? 1u : 0u) ^ (clut16 ? 2u : 0u);
        }
        const bool usesTexa = tex.psm == GS_PSM_CT24 || tex.psm == GS_PSM_CT16 || tex.psm == GS_PSM_CT16S ||
                              (indexed && tex.cpsm != GS_PSM_CT32);
        if (usesTexa)
            k.texa = static_cast<uint32_t>(state.texa.ta0) | (static_cast<uint32_t>(state.texa.ta1) << 8) |
                     (state.texa.aem ? 0x10000u : 0u);
        // content-addressed: RenderWare cycles several textures through the same VRAM within a frame, so a texture is
        // found again by the hashes of its pages rather than invalidated by their changes
        uint64_t content = 0x84222325CBF29CE4ull;
        for (uint32_t page = first; page < end; ++page)
        {
            refreshPage(page);
            content = (content ^ pageHash[page]) * 0x100000001B3ull + page;
        }
        k.contentHash = content;
        captureTexture(state, k);
        CachedTexture &entry = textures[k];
        const bool valid = entry.tex != 0;
        if (!valid)
            missNew.fetch_add(1u, std::memory_order_relaxed);
        entry.lastUse = ++useCounter;
        limitW = 1u << tw;
        limitH = 1u << th;
        if (valid)
        {
            lastTexAlphaLo = entry.alphaLo;
            lastTexAlphaHi = entry.alphaHi;
            return entry.tex;
        }
        decodeBuffer.resize(static_cast<size_t>(limitW) * limitH);
        cpu.DecodeTexture(state, decodeBuffer.data());
        // only for a draw whose alpha test has two passes (not the video's frames): others keep the full range
        const uint64_t test = state.context.test;
        if (mergeAlpha && (test & 1u) && ((test >> 1) & 7u) != 1u && ((test >> 12) & 3u) != 0u)
        {
            uint32_t lo = 255u, hi = 0u;
            for (uint32_t texel : decodeBuffer)
            {
                lo = std::min(lo, texel >> 24);
                hi = std::max(hi, texel >> 24);
            }
            entry.alphaLo = static_cast<uint8_t>(lo);
            entry.alphaHi = static_cast<uint8_t>(hi);
            lastTexAlphaLo = entry.alphaLo;
            lastTexAlphaHi = entry.alphaHi;
        }
        decodes.fetch_add(1u, std::memory_order_relaxed);
        decodedTexels.fetch_add(static_cast<uint64_t>(limitW) * limitH, std::memory_order_relaxed);
        if (!entry.tex)
        {
            gl.GenTextures(1, &entry.tex);
            gl.BindTexture(GL_TEXTURE_2D, entry.tex);
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, limitW, limitH, 0, GL_RGBA, GL_UNSIGNED_BYTE, decodeBuffer.data());
            entry.bytes = limitW * limitH * 4u;
            textureBytes += entry.bytes;
        }
        else
        {
            gl.BindTexture(GL_TEXTURE_2D, entry.tex);
            gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, limitW, limitH, GL_RGBA, GL_UNSIGNED_BYTE, decodeBuffer.data());
        }
        currentTexture = 0;
        if (textures.size() > 4096u || textureBytes > textureBudget)
            evictTextures();
        return entry.tex;
    }

    void evictTextures()
    {
        drawRuns(); // its texture may go
        std::vector<std::pair<uint64_t, TextureKey>> byAge;
        for (const auto &[k, e] : textures)
            byAge.emplace_back(e.lastUse, k);
        std::sort(byAge.begin(), byAge.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        // down to half the entries and three quarters of the budget; the newest (the texture just returned) stays
        for (size_t i = 0; i + 1u < byAge.size() && (textures.size() > 2048u || textureBytes > textureBudget / 4u * 3u); ++i)
        {
            auto found = textures.find(byAge[i].second);
            if (found->second.tex)
                gl.DeleteTextures(1, &found->second.tex);
            textureBytes -= found->second.bytes;
            textures.erase(found);
            ++evictedTextures;
        }
    }

    // ---------------------------------------------------------------- drawing
    // a triangle list with one state: the key, the texture and the target rows once for all of them, except with
    // DATE (each triangle tests the destination alpha the previous ones leave)
    void drawList(const GSDrawState &state, const GSVertex *v, uint32_t count)
    {
        count -= count % 3u;
        if (((state.context.test >> 14) & 1u) != 0u && state.context.frame.psm != GS_PSM_CT24)
        {
            for (uint32_t i = 0; i < count; i += 3u)
                draw(state, v + i, 3u);
            return;
        }
        if (count != 0u)
            draw(state, v, count);
    }

    // one sprite (n = 2) or n / 3 triangles
    void draw(const GSDrawState &state, const GSVertex *verts, uint32_t n)
    {
        const GSContext &ctx = state.context;
        const GSPrimType type = state.prim.type;
        const bool sprite = type == GS_PRIM_SPRITE;
        const uint32_t used = sprite ? 2u : n;
        if (!sprite && n < 3u)
        {
            unsupported(0);
            return;
        }
        // DATE observes destination alpha before each primitive. A preceding
        // primitive may have changed it, even when every draw register matches.
        if (((ctx.test >> 14) & 1u) != 0u && ctx.frame.psm != GS_PSM_CT24)
            flushBatch(BrDate);

        RenderTarget &rt = prepare(state, verts, used);
        const DrawKey &k = key;
        const int ofx = ctx.xyoffset.ofx >> 4, ofy = ctx.xyoffset.ofy >> 4;
        const double zscale = 1.0 / static_cast<double>(zMax(static_cast<uint8_t>(k.zpsm)));
        push(state, verts, n, rt, ofx, ofy, zscale);
    }

    // PS2X_GPU_MERGE >= 2: the result of the alpha test of k (enabled, not ALWAYS) for fragments of vertex alpha in
    // [clo, chi], from the decoded texture's alpha range (k.texAlpha; as the shader, each texture function is
    // monotonic in both): 1 always passes, 0 always fails, -1 either
    static int alphaTestResult(const DrawKey &k, uint32_t clo, uint32_t chi)
    {
        uint32_t lo = 0u, hi = 0u;
        alphaRange(k, clo, chi, lo, hi);
        const uint32_t atst = static_cast<uint32_t>((k.test >> 1) & 7u), aref = static_cast<uint32_t>((k.test >> 4) & 0xFFu);
        return alphaTestOf(atst, aref, lo, hi);
    }
    // the alpha range of k's fragments for vertex alpha in [clo, chi]
    static void alphaRange(const DrawKey &k, uint32_t clo, uint32_t chi, uint32_t &lo, uint32_t &hi)
    {
        lo = clo, hi = chi;
        if (k.tme && k.tcc)
        {
            const uint32_t tlo = k.texAlpha & 0xFFu, thi = k.texAlpha >> 8;
            switch (k.tfx)
            {
            case 0: // MODULATE
                lo = std::min(tlo * clo / 128u, 255u);
                hi = std::min(thi * chi / 128u, 255u);
                break;
            case 2: // HIGHLIGHT
                lo = std::min(tlo + clo, 255u);
                hi = std::min(thi + chi, 255u);
                break;
            default: // DECAL, HIGHLIGHT2
                lo = tlo;
                hi = thi;
                break;
            }
        }
    }
    static int alphaTestOf(uint32_t atst, uint32_t aref, uint32_t lo, uint32_t hi)
    {
        const auto passes = [&](uint32_t a)
        {
            switch (atst)
            {
            case 0: return false;
            case 2: return a < aref;
            case 3: return a <= aref;
            case 4: return a == aref;
            case 5: return a >= aref;
            case 6: return a > aref;
            case 7: return a != aref;
            default: return true;
            }
        };
        const bool pl = passes(lo), ph = passes(hi);
        // EQUAL and NOTEQUAL are not monotonic: constant only on a single value, or with aref outside the range
        if (pl != ph || ((atst == 4u || atst == 7u) && lo != hi && aref >= lo && aref <= hi))
            return -1;
        return pl ? 1 : 0;
    }

    // the draw key of a primitive (flushing the batch when it changes), its frame target and the rows its used
    // vertices can touch (synchronized with VRAM, marked dirty)
    RenderTarget &prepare(const GSDrawState &state, const GSVertex *verts, uint32_t used, bool batch = true)
    {
        if (batch)
            drawRuns();
        const GSContext &ctx = state.context;
        const bool sprite = state.prim.type == GS_PRIM_SPRITE;
        DrawKey k{};
        k.fbp = ctx.frame.fbp;
        k.fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
        k.fpsm = ctx.frame.psm;
        k.fbmsk = ctx.frame.fbmsk;
        k.zbp = ctx.zbuf.zbp;
        k.zpsm = ctx.zbuf.psm;
        k.zmask = ctx.zbuf.zmask ? 1u : 0u;
        k.sx0 = ctx.scissor.x0;
        k.sx1 = ctx.scissor.x1;
        k.sy0 = ctx.scissor.y0;
        k.sy1 = ctx.scissor.y1;
        k.test = ctx.test & 0x7FFFFull;
        if (merge)
        {
            // PS2X_GPU_MERGE: the fields of an alpha test without effect leave the key (disabled or always passing).
            // FB_ONLY without Z writes would also draw in one pass, the GS's order, but not the image of the two
            // passes (overlapping translucent primitives of a batch swap): not done
            if (!(k.test & 1u) || ((k.test >> 1) & 7u) == 1u)
                k.test &= ~0x3FFFull;
        }
        k.abe = state.prim.abe ? 1u : 0u;
        k.alpha = k.abe ? ctx.alpha : 0ull;
        k.tme = state.prim.tme ? 1u : 0u;
        k.fst = state.prim.fst ? 1u : 0u;
        k.iip = state.prim.iip ? 1u : 0u;
        k.fge = state.prim.fge ? 1u : 0u;
        k.pabe = state.pabe ? 1u : 0u;
        k.fba = (ctx.fba & 1u) ? 1u : 0u;
        k.fogRgb = k.fge ? (static_cast<uint32_t>(state.fogR) | (state.fogG << 8) | (state.fogB << 16)) : 0u;
        k.colclamp = static_cast<uint32_t>(state.colclamp & 1u);
        if (k.tme)
        {
            // evictTextures (after a new texture of at most 4 << (tw + th) bytes) may delete a texture an open batch
            // draws with: draw them before it can run
            if (openCount && (textures.size() >= 4096u ||
                              textureBytes + (4ull << (std::min<uint32_t>(ctx.tex0.tw, 10u) + std::min<uint32_t>(ctx.tex0.th, 10u))) > textureBudget))
                flushBatch(BrSync);
            sampledRows(state, verts, used, sampleY0, sampleY1);
            const bool forced = !haveKey || !key.tme || (feedbackTexture && lastTexName == feedbackTexture) ||
                                std::memcmp(&lastTex0, &ctx.tex0, sizeof(lastTex0)) != 0 ||
                                std::memcmp(&lastTexa, &state.texa, sizeof(lastTexa)) != 0;
            if (texturesDirty || forced)
            {
                ++texResolves;
                texForced += forced;
                lastTexName = resolveTexture(state, lastLimitW, lastLimitH);
                lastTexScale = 0u; // decoded textures are native, render targets (and their copies) upscaled
                if (lastTexName == feedbackTexture)
                    lastTexScale = 1u;
                for (const RenderTarget &candidate : targets)
                    if (candidate.tex == lastTexName)
                        lastTexScale = 1u;
                lastTex0 = ctx.tex0;
                lastTexa = state.texa;
                texturesDirty = false;
            }
            else if (lastTexTarget >= 0 && static_cast<size_t>(lastTexTarget) < targets.size())
                syncTarget(targets[static_cast<size_t>(lastTexTarget)], sampleY0, sampleY1); // rows this draw samples
            k.texName = lastTexName;
            k.limitW = lastLimitW;
            k.texScale = lastTexScale;
            k.texa = lastTexTexa;
            k.limitH = lastLimitH;
            k.texW = 1u << std::min<uint32_t>(ctx.tex0.tw, 10u);
            k.texH = 1u << std::min<uint32_t>(ctx.tex0.th, 10u);
            k.clamp = ctx.clamp;
            k.linear = state.linearFilter ? 1u : 0u;
            k.tfx = ctx.tex0.tfx;
            k.tcc = ctx.tex0.tcc;
        }
        if (k.tme)
            k.texAlpha = lastTexAlphaLo | (lastTexAlphaHi << 8);
        const bool merged = merge && batch;
        if (!merged && (!haveKey || !(k == key)))
        {
            if (haveKey && !vertices.empty())
                flushBatch(keyChange(k, key, vertices.size()));
            key = k;
            haveKey = true;
        }

        // frame and depth targets (created on first use, from VRAM)
        RenderTarget &rt = target(k.fbp, k.fbw, static_cast<uint8_t>(k.fpsm));

        const int ofy = ctx.xyoffset.ofy >> 4;
        if ((ctx.xyoffset.ofy & 15u) == 8u)
            rt.halfLine = true;
        else if ((ctx.xyoffset.ofy & 15u) == 0u && !sprite)
            rt.halfLine = false;
        // rows the primitive can touch (bottom vertex, clipped by the scissor): the target's extent in VRAM
        buzz::merge::Rect covered{};
        {
            float minY = static_cast<float>(rt.height), maxY = 0.0f;
            float minX = static_cast<float>(rt.width), maxX = 0.0f;
            const float ofx = sprite ? static_cast<float>(ctx.xyoffset.ofx >> 4) : static_cast<float>(ctx.xyoffset.ofx) / 16.0f;
            for (uint32_t i = 0; i < used; ++i)
            {
                const float y = verts[i].y - (sprite ? static_cast<float>(ofy) : static_cast<float>(ctx.xyoffset.ofy) / 16.0f);
                minY = std::min(minY, y);
                maxY = std::max(maxY, y);
                minX = std::min(minX, verts[i].x - ofx);
                maxX = std::max(maxX, verts[i].x - ofx);
            }
            // the pixels for PS2X_GPU_MERGE: the vertices' extent, a pixel more on each side, within the scissor
            const auto clampTo = [](float v, int lo, int hi) { return std::max(lo, std::min(hi, static_cast<int>(std::max(-1e6f, std::min(1e6f, v))))); };
            covered.x0 = clampTo(std::floor(minX) - 1.0f, k.sx0, k.sx1 + 1);
            covered.x1 = clampTo(std::ceil(maxX) + 2.0f, k.sx0, k.sx1 + 1);
            covered.y0 = clampTo(std::floor(minY) - 1.0f, k.sy0, k.sy1 + 1);
            covered.y1 = clampTo(std::ceil(maxY) + 2.0f, k.sy0, k.sy1 + 1);
            // Integer bottom edges are exclusive, as in the emitted triangles.
            // Counting an extra row crosses a whole GS page at a buffer boundary
            // and needlessly invalidates the next frame buffer.
            const float bottom = sprite ? std::max(float(static_cast<int>(maxY)), float(static_cast<int>(minY) + 1))
                                        : std::ceil(maxY);
            const uint32_t rows = std::min<uint32_t>(
                std::min<uint32_t>(static_cast<uint32_t>(std::max(0.0f, bottom)), static_cast<uint32_t>(k.sy1) + 1u), rt.height);
            const uint32_t firstRow = std::max<uint32_t>(static_cast<uint32_t>(std::max(0.0f, minY)), k.sy0);
            // Synchronize only these rows: a primitive reads and writes its own pixels (blending, destination alpha
            // test), textures are synchronized when resolved. Syncing the whole scissor (Buzz draws with rows
            // 0-2047) reached into the other frame buffer at every draw and forced a write-back and an upload of
            // both buffers each frame.
            if (firstRow < rows)
                syncTarget(rt, firstRow, rows);
            if (firstRow < rows)
            {
                // Dirty GPU rows are kept as one enclosing interval. Growing
                // it across a pending VRAM upload would later write stale
                // pixels from the gap over that upload. Synchronize the gap
                // before including it, even when it is outside this scissor.
                if (rt.vramNewer && rt.gpuNewer)
                    syncTarget(rt, std::min(rt.dirtyY0, firstRow), std::max(rt.dirtyY1, rows));
                rt.dirtyY0 = std::min(rt.dirtyY0, firstRow);
                rt.dirtyY1 = std::max(rt.dirtyY1, rows);
                rt.gpuNewer = true;
            }
            if (rows > rt.used)
            {
                rt.used = rows;
                pageRange(GSInternal::framePageBaseToBlock(rt.fbp), rt.fbw, rt.psm, rt.used, rt.pageFirst, rt.pageEnd);
            }
        }
        lastCovered = covered;
        // after the synchronizations above (they draw the open batches first)
        if (merged)
            selectBatch(k, covered);
        return rt;
    }

    buzz::merge::Rect lastCovered{}; // pixels of the last prepare()
    uint64_t presentsTotal = 0;
    Break lastCause = BrSync;
    // PS2X_GPU_DRAWLOG=F: every draw of frames F, F + 1500, ... (diagnostic)
    bool drawLogOn() const
    {
        static const long s_f = std::getenv("PS2X_GPU_DRAWLOG") ? std::atol(std::getenv("PS2X_GPU_DRAWLOG")) : 0;
        return s_f > 0 && presentsTotal >= static_cast<uint64_t>(s_f) && (presentsTotal - s_f) % 1500u == 0u;
    }
    void push(const GSDrawState &state, const GSVertex *verts, uint32_t n, RenderTarget &rt, int ofx, int ofy, double zscale)
    {
        const GSContext &ctx = state.context;
        const bool sprite = state.prim.type == GS_PRIM_SPRITE;
        const DrawKey &k = key;
        const auto depthOf = [&](double z) -> float
        { return static_cast<float>(std::min(std::max(z, 0.0), static_cast<double>(zMax(static_cast<uint8_t>(k.zpsm)))) * zscale); };
        prims.fetch_add(sprite ? 1u : n / 3u, std::memory_order_relaxed);
        if (!sprite)
        {
            for (uint32_t i = 0; i < n; ++i)
            {
                const GSVertex &v = verts[i];
                Vertex out;
                // the offset with its 1/16 pixel fraction (as GSCpuBackend's triangles)
                out.x = v.x - static_cast<float>(ctx.xyoffset.ofx) / 16.0f;
                out.y = v.y - static_cast<float>(ctx.xyoffset.ofy) / 16.0f;
                out.z = depthOf(v.z);
                out.r = v.r;
                out.g = v.g;
                out.b = v.b;
                out.a = v.a;
                if (!k.tme)
                {
                    // Unused STQ can contain arbitrary floats. Do not feed
                    // them into the hardware interpolator for a solid draw.
                    out.s=out.t=0.0f; out.q=1.0f;
                }
                else if (k.fst)
                {
                    out.s = static_cast<float>(v.u) / 16.0f;
                    out.t = static_cast<float>(v.v) / 16.0f;
                    out.q = 1.0f;
                }
                else
                {
                    out.s = v.s;
                    out.t = v.t;
                    out.q = v.q;
                }
                out.fog = static_cast<float>(v.fog) / 255.0f;
                batchOut->push_back(out);
            }
            return;
        }

        // sprite: the rectangle GSCpuBackend::DrawSprite fills, texture coordinates from its left/top to right/bottom
        const GSVertex &v0 = verts[0], &v1 = verts[1];
        int x0 = static_cast<int>(v0.x) - ofx, y0 = static_cast<int>(v0.y) - ofy;
        int x1 = static_cast<int>(v1.x) - ofx, y1 = static_cast<int>(v1.y) - ofy;
        if (x0 > x1)
            std::swap(x0, x1);
        if (y0 > y1)
            std::swap(y0, y1);
        const int spanX = std::max(1, x1 - x0), spanY = std::max(1, y1 - y0);
        if (state.prim.tme && spanX >= 512 && k.fbp == 0u)
            buzz::g_gsFinishCount.fetch_add(1u, std::memory_order_relaxed); // one game frame (PS2X_VSYNC_LOG)
        float u0 = 0, vv0 = 0, u1 = 0, vv1 = 0;
        if (k.tme)
        {
            if (k.fst)
            {
                u0 = static_cast<float>(v0.u >> 4);
                vv0 = static_cast<float>(v0.v >> 4);
                u1 = static_cast<float>(v1.u >> 4);
                vv1 = static_cast<float>(v1.v >> 4);
            }
            else
            {
                const float q0 = std::fabs(v0.q) > 1e-8f ? v0.q : 1.0f;
                const float q1 = std::fabs(v1.q) > 1e-8f ? v1.q : 1.0f;
                u0 = v0.s / q0;
                vv0 = v0.t / q0;
                u1 = v1.s / q1;
                vv1 = v1.t / q1;
            }
        }
        // Progressive presentation (scaleY = 2 scaleV): a 2:1 vertical bilinear copy of a render target (Buzz filters
        // its 640x512 frame into the 640x256 field this way) alternates its first source row between fields, the
        // interlaced output's flicker filter; on a progressive display that is a one-line jitter. The first row is
        // snapped to an even one, the same for both phases.
        if (scaleY == 2u * scaleV && k.tme && k.texScale && k.linear && spanY > 0)
        {
            const float texH = static_cast<float>(k.texH);
            const float unit = k.fst ? 1.0f : texH; // texels per t unit
            const float rows = (vv1 - vv0) * unit;
            if (std::fabs(std::fabs(rows) - 2.0f * static_cast<float>(spanY)) < 1.0f)
            {
                const float first = vv0 * unit;
                const float delta = (std::round(first * 0.5f) * 2.0f - first) / unit;
                vv0 += delta;
                vv1 += delta;
            }
        }
        const float z = depthOf(static_cast<double>(static_cast<uint32_t>(v1.z)));
        const auto corner = [&](int x, int y, float s, float t)
        {
            Vertex out;
            out.x = static_cast<float>(x);
            out.y = static_cast<float>(y);
            out.z = z;
            out.r = v1.r;
            out.g = v1.g;
            out.b = v1.b;
            out.a = v1.a;
            out.s = s;
            out.t = t;
            out.q = 1.0f;
            out.fog = static_cast<float>(v1.fog) / 255.0f;
            return out;
        };
        const int X1 = x0 + spanX, Y1 = y0 + spanY;
        const Vertex a = corner(x0, y0, u0, vv0), b = corner(X1, y0, u1, vv0), c = corner(x0, Y1, u0, vv1),
                     d = corner(X1, Y1, u1, vv1);
        batchOut->insert(batchOut->end(), {a, b, c, b, d, c});
    }

    // texture rows a primitive can sample (bilinear margin included; all of them when the texture repeats and the
    // coordinates leave it): a render target used as a texture only needs these rows in step with VRAM
    uint32_t sampleY0 = 0u, sampleY1 = 1024u;
    int lastTexTarget = -1; // index of the render target the current texture is, -1 for a decoded texture
    void sampledRows(const GSDrawState &state, const GSVertex *verts, uint32_t count, uint32_t &y0, uint32_t &y1) const
    {
        const GSTex0Reg &tex = state.context.tex0;
        const uint32_t texH = 1u << std::min<uint32_t>(tex.th, 10u);
        y0 = 0u;
        y1 = texH;
        float lo = 1e30f, hi = -1e30f;
        for (uint32_t i = 0; i < count; ++i)
        {
            const GSVertex &v = verts[i];
            float t;
            if (state.prim.fst)
                t = static_cast<float>(v.v) / 16.0f;
            else
            {
                if (!(v.q > 1e-8f)) // a vertex behind the eye: its t / q says nothing of the interior
                    return;
                t = v.t / v.q * static_cast<float>(texH);
            }
            if (!std::isfinite(t))
                return;
            lo = std::min(lo, t);
            hi = std::max(hi, t);
        }
        if (lo > hi)
            return;
        const uint32_t wmt = static_cast<uint32_t>((state.context.clamp >> 2) & 3u);
        if (wmt == 1u) // CLAMP
        {
            lo = std::min(std::max(lo, 0.0f), static_cast<float>(texH));
            hi = std::min(std::max(hi, 0.0f), static_cast<float>(texH));
        }
        else if (wmt == 2u) // REGION_CLAMP
        {
            const float minv = static_cast<float>((state.context.clamp >> 24) & 0x3FFu);
            const float maxv = static_cast<float>((state.context.clamp >> 34) & 0x3FFu) + 1.0f;
            lo = std::min(std::max(lo, minv), maxv);
            hi = std::min(std::max(hi, minv), maxv);
        }
        else if (lo < 0.0f || hi > static_cast<float>(texH)) // REPEAT, REGION_REPEAT outside the texture
            return;
        y0 = static_cast<uint32_t>(std::max(0.0f, std::floor(lo) - 2.0f));
        y1 = std::min(texH, static_cast<uint32_t>(std::max(0.0f, std::ceil(hi) + 2.0f)));
        if (y0 >= y1)
        {
            y0 = 0u;
            y1 = texH;
        }
    }

    GSTex0Reg lastTex0{};
    GSTexaReg lastTexa{};
    uint32_t lastTexTexa = 0; // uTexa of the current texture: nonzero for an RGB16 / RGB24 render target sampled in place
    GLuint lastTexName = 0;
    uint32_t lastTexAlphaLo = 0, lastTexAlphaHi = 255; // alpha range of a decoded texture (render targets: unknown)
    uint32_t lastLimitW = 1, lastLimitH = 1, lastTexScale = 0; // texScale: 1 when the texture is upscaled

    // GS blend (A - B) * C + D onto dual-source blending; false when not expressible
    // PS2X_GPU_LEAN: the fixed-function state the draws set, to skip the calls that would not change it (each one is
    // marshalled by Mesa's glthread). Only executeDraw and setBlend use it; the other functions that set this state
    // (target row copies, ES depth read, presentation) forget it, rw_render does not touch it
    struct GlShadow
    {
        bool valid = false;
        GLint viewport[4]{}, scissor[4]{};
        GLenum depthFunc = 0, blendSrc = 0, blendDst = 0, blendEq = 0;
        GLboolean colorMask[4]{}, depthMask = 0;
        int blend = -1; // -1 unknown
        float blendAlpha = -1.0f;
    } shadow;
    void shadowViewport(GLint w, GLint h)
    {
        if (!lean || !shadow.valid || shadow.viewport[2] != w || shadow.viewport[3] != h)
            gl.Viewport(0, 0, w, h);
        shadow.viewport[2] = w, shadow.viewport[3] = h;
    }
    void shadowScissor(GLint x, GLint y, GLint w, GLint h)
    {
        // PS2X_GS_GPU_TINY=N (measurement only, wrong picture): from N seconds after the first draw (1: at once), every
        // draw cut to 16 x 16 pixels: what the GPU costs without its fragments (vertices, draws, passes)
        static const int s_tiny = std::getenv("PS2X_GS_GPU_TINY") ? std::atoi(std::getenv("PS2X_GS_GPU_TINY")) : 0;
        static const auto s_start = std::chrono::steady_clock::now();
        if (s_tiny && (s_tiny == 1 || std::chrono::steady_clock::now() - s_start >= std::chrono::seconds(s_tiny)))
            w = std::min<GLint>(w, 16), h = std::min<GLint>(h, 16);
        if (!lean || !shadow.valid || shadow.scissor[0] != x || shadow.scissor[1] != y || shadow.scissor[2] != w || shadow.scissor[3] != h)
            gl.Scissor(x, y, w, h);
        shadow.scissor[0] = x, shadow.scissor[1] = y, shadow.scissor[2] = w, shadow.scissor[3] = h;
    }
    void shadowDepthFunc(GLenum f)
    {
        if (!lean || !shadow.valid || shadow.depthFunc != f)
            gl.DepthFunc(f);
        shadow.depthFunc = f;
    }
    void shadowMasks(GLboolean r, GLboolean g, GLboolean b, GLboolean a, GLboolean depth)
    {
        if (!lean || !shadow.valid || shadow.colorMask[0] != r || shadow.colorMask[1] != g || shadow.colorMask[2] != b ||
            shadow.colorMask[3] != a)
            gl.ColorMask(r, g, b, a);
        if (!lean || !shadow.valid || shadow.depthMask != depth)
            gl.DepthMask(depth);
        shadow.colorMask[0] = r, shadow.colorMask[1] = g, shadow.colorMask[2] = b, shadow.colorMask[3] = a;
        shadow.depthMask = depth;
    }
    void shadowBlend(bool on, GLenum src = 0, GLenum dst = 0, GLenum eq = 0)
    {
        const bool known = lean && shadow.valid;
        if (!on)
        {
            if (!known || shadow.blend != 0)
                gl.Disable(GL_BLEND);
            shadow.blend = 0;
            return;
        }
        if (!known || shadow.blend != 1)
            gl.Enable(GL_BLEND);
        if (!known || shadow.blend != 1 || shadow.blendSrc != src || shadow.blendDst != dst)
            gl.BlendFuncSeparate(src, dst, GL_ONE, GL_ZERO);
        if (!known || shadow.blend != 1 || shadow.blendEq != eq)
            gl.BlendEquationSeparate(eq, GL_FUNC_ADD);
        shadow.blend = 1, shadow.blendSrc = src, shadow.blendDst = dst, shadow.blendEq = eq;
    }
    void shadowBlendAlpha(float a)
    {
        if (!lean || !shadow.valid || shadow.blendAlpha != a)
            gl.BlendColor(0.0f, 0.0f, 0.0f, a);
        shadow.blendAlpha = a;
    }

    bool setBlend(const DrawKey &k)
    {
        if (!k.abe)
        {
            if (!dual)
                setI(cu->factorInAlpha, 0);
            shadowBlend(false);
            return true;
        }
        const uint32_t A = k.alpha & 3u, B = (k.alpha >> 2) & 3u, C = (k.alpha >> 4) & 3u, D = (k.alpha >> 6) & 3u;
        if (C == 1u)
            unsupported(6);
        // 0 = Cs, 1 = Cd, 2 = 0
        GLenum src = GL_ONE, dst = GL_ZERO, eq = GL_FUNC_ADD;
        // without dual-source blending: FIX through the constant colour (exact), As through the source alpha, which
        // then stores As / 128 instead of As (wrong only where the frame's alpha is read again)
        const bool fix = C == 2u;
        GLenum X = GL_SRC1_ALPHA, IX = GL_ONE_MINUS_SRC1_ALPHA;
        if (!dual)
        {
            X = fix ? GL_CONSTANT_ALPHA : GL_SRC_ALPHA;
            IX = fix ? GL_ONE_MINUS_CONSTANT_ALPHA : GL_ONE_MINUS_SRC_ALPHA;
            if (fix)
                shadowBlendAlpha(std::min(1.0f, static_cast<float>((k.alpha >> 32) & 0xFFu) / 128.0f));
            setI(cu->factorInAlpha, fix ? 0 : 1);
        }
        bool ok = true;
        if (A == B)
        {
            src = D == 0u ? GL_ONE : GL_ZERO;
            dst = D == 1u ? GL_ONE : GL_ZERO;
        }
        else if (A == 0u && B == 1u)
        {
            if (D == 1u) { src = X; dst = IX; }
            else if (D == 2u) { src = X; dst = X; eq = GL_FUNC_SUBTRACT; }
            else ok = false;
        }
        else if (A == 0u && B == 2u)
        {
            if (D == 1u) { src = X; dst = GL_ONE; }
            else if (D == 2u) { src = X; dst = GL_ZERO; }
            else ok = false;
        }
        else if (A == 1u && B == 0u)
        {
            if (D == 0u) { src = IX; dst = X; }
            else if (D == 2u) { src = X; dst = X; eq = GL_FUNC_REVERSE_SUBTRACT; }
            else ok = false;
        }
        else if (A == 1u && B == 2u)
        {
            if (D == 0u) { src = GL_ONE; dst = X; }
            else if (D == 2u) { src = GL_ZERO; dst = X; }
            else ok = false;
        }
        else if (A == 2u && B == 0u)
        {
            if (D == 1u) { src = X; dst = GL_ONE; eq = GL_FUNC_REVERSE_SUBTRACT; }
            else if (D == 0u) { src = IX; dst = GL_ZERO; }
            else { src = GL_ZERO; dst = GL_ZERO; }
        }
        else // A == 2, B == 1
        {
            if (D == 1u) { src = GL_ZERO; dst = IX; }
            else if (D == 0u) { src = GL_ONE; dst = X; eq = GL_FUNC_SUBTRACT; }
            else { src = GL_ZERO; dst = GL_ZERO; }
        }
        if (!ok)
        {
            unsupported(3);
            src = X;
            dst = IX;
            eq = GL_FUNC_ADD;
        }
        if (k.pabe && !(A == 0u && B == 1u && D == 1u))
            unsupported(7);
        shadowBlend(true, src, dst, eq);
        return true;
    }

    void flushBatch(Break cause = BrSync)
    {
        drawRuns(); // the tokens came before the open batches
        lastCause = cause;
        if (openCount)
        {
            ++breaks[cause];
            const size_t n = openCount;
            openCount = 0;
            batchOut = &vertices;
            for (size_t i = 0; i < n; ++i)
            {
                OpenBatch &b = openPool[i];
                key = b.key;
                vertices.swap(b.vertices);
                execute(nullptr);
                vertices.clear();
                vertices.swap(b.vertices);
            }
            return;
        }
        if (vertices.empty() || !haveKey)
            return;
        ++breaks[cause];
        execute(nullptr);
        vertices.clear();
    }

    // buzz-native: a RenderWare object drawn by the native vertex stage (rw/rw_render.cpp, PS2X_RWGPU) from its
    // persistent mesh, in place of the batch's vertices
    struct ObjectDraw
    {
        const uint8_t *packet;
        const rwobj::RwObjectHeader *header;
        float originX, originY; // XYOFFSET in pixels
        int run = -1;           // rw_render's run (packet and header unused)
    };

    void drawRun(int i)
    {
        if (!runs[i].pending)
            return;
        runs[i].pending = false;
        const DrawKey saved = key;
        const bool had = haveKey;
        key = runs[i].key;
        haveKey = true;
        const ObjectDraw run{nullptr, nullptr, runs[i].ofx, runs[i].ofy, i};
        execute(&run);
        key = saved;
        haveKey = had;
        objects->runClear(i);
    }
    void drawRuns()
    {
        drawRun(0);
        drawRun(1);
    }
    // the token joins run i, or starts it when not pending
    bool joinRun(int i, const DrawKey &k, int known, float ofx, float ofy, const uint8_t *packet, const rwobj::RwObjectHeader &h)
    {
        PendingRun &r = runs[i];
        if (r.pending)
            return k == r.key && known == r.known && ofx == r.ofx && ofy == r.ofy && objects->runAdd(i, packet, h);
        if (!objects->runAdd(i, packet, h))
            return false;
        r.pending = true;
        r.key = k;
        r.known = known;
        r.ofx = ofx;
        r.ofy = ofy;
        return true;
    }
    // Deferring an additive pass A (after its opaque base, same mesh and placement: it draws where the base wrote its
    // depth, at the same depth) after later opaque tokens B: where B is in front, B covers A's pixels in both orders (A's
    // depth test fails after B); where B is behind, B fails in both orders. Additive passes commute with one another
    // (sums clamped at 255). Only equal depths differ (GEQUAL: B then A adds A's colour on B). Opaque: depth test GEQUAL
    // or GREATER, depth written, every fragment passes the alpha test, colour Cs (no blending, or Cs * 128 / 128),
    // no masked channel.
    static bool depthOrdered(const DrawKey &k)
    {
        const uint32_t ztst = static_cast<uint32_t>((k.test >> 17) & 3u);
        return ((k.test >> 16) & 1u) && (ztst == 2u || ztst == 3u) && !k.fbmsk;
    }
    bool opaqueToken(const DrawKey &k, const ObjectDraw &object, int known)
    {
        const bool ate = (k.test & 1u) && ((k.test >> 1) & 7u) != 1u;
        if (!depthOrdered(k) || k.zmask || (ate && known != 1))
            return false;
        if (!k.abe)
            return true;
        const uint32_t a = static_cast<uint32_t>(k.alpha & 3u), b = static_cast<uint32_t>((k.alpha >> 2) & 3u),
                       c = static_cast<uint32_t>((k.alpha >> 4) & 3u), d = static_cast<uint32_t>((k.alpha >> 6) & 3u);
        if (a != 0u || b != 1u || d != 1u) // (Cs - Cd) * C + Cd
            return false;
        if (c == 2u)
            return ((k.alpha >> 32) & 0xFFu) == 128u;
        if (c != 0u)
            return false;
        uint32_t clo = 255u, chi = 0u, lo = 0u, hi = 0u;
        if (!objectAlpha(object.packet, *object.header, clo, chi))
            return false;
        alphaRange(k, clo, chi, lo, hi);
        return lo == 128u && hi == 128u;
    }
    bool additiveToken(const DrawKey &k, int known)
    {
        const bool ate = (k.test & 1u) && ((k.test >> 1) & 7u) != 1u;
        const uint32_t a = static_cast<uint32_t>(k.alpha & 3u), b = static_cast<uint32_t>((k.alpha >> 2) & 3u),
                       c = static_cast<uint32_t>((k.alpha >> 4) & 3u), d = static_cast<uint32_t>((k.alpha >> 6) & 3u);
        return depthOrdered(k) && !(ate && known != 1) && k.abe && a == 0u && b == 2u && d == 1u && c != 1u; // Cs * (As | FIX) + Cd
    }
    // same mesh, transform, screen offset and bones
    bool samePlacement(const uint8_t *packet, const rwobj::RwObjectHeader &h) const
    {
        if (prevPacket.size() < 16u + sizeof(rwobj::RwObjectHeader))
            return false;
        const auto &p = *reinterpret_cast<const rwobj::RwObjectHeader *>(prevPacket.data() + 16u);
        if (p.source != h.source || p.nVerts != h.nVerts || ((p.flags ^ h.flags) & (rwobj::FMesh | rwobj::FSkin)) ||
            std::memcmp(p.m, h.m, sizeof(h.m)) || std::memcmp(p.off, h.off, sizeof(h.off)))
            return false;
        if (!(h.flags & rwobj::FSkin))
            return true;
        const rwobj::RwObjectBone *a = rwobj::bones(prevPacket.data(), p), *b = rwobj::bones(packet, h);
        return a && b && p.bones == h.bones && (a == b || !std::memcmp(a, b, h.bones * sizeof(rwobj::RwObjectBone)));
    }
    // PS2X_GPU_MERGE >= 2: the result of a token's alpha test over its alpha range, when constant (-1: either)
    int objectKnown(const DrawKey &k, const ObjectDraw &object)
    {
        const bool ate = (k.test & 1u) != 0u;
        if (!mergeAlpha || !ate || ((k.test >> 1) & 7u) == 1u)
            return -1;
        uint32_t clo = 255u, chi = 0u;
        return objectAlpha(object.packet, *object.header, clo, chi) ? alphaTestResult(k, clo, chi) : -1;
    }

    void locateUniforms(GLuint p, Uniforms &x)
    {
        gl.UseProgram(p);
#define BUZZ_UNIFORM(field, name) x.field = gl.GetUniformLocation(p, name);
        BUZZ_UNIFORM(viewport, "uViewport") BUZZ_UNIFORM(tex, "uTex") BUZZ_UNIFORM(tme, "uTme") BUZZ_UNIFORM(fst, "uFst")
        BUZZ_UNIFORM(tfx, "uTfx") BUZZ_UNIFORM(tcc, "uTcc") BUZZ_UNIFORM(iip, "uIip") BUZZ_UNIFORM(linear, "uLinear")
        BUZZ_UNIFORM(fge, "uFge") BUZZ_UNIFORM(fba, "uFba") BUZZ_UNIFORM(pabe, "uPabe") BUZZ_UNIFORM(atst, "uAtst")
        BUZZ_UNIFORM(aref, "uAref") BUZZ_UNIFORM(atPass, "uAtPass") BUZZ_UNIFORM(texSize, "uTexSize")
        BUZZ_UNIFORM(texLimit, "uTexLimit") BUZZ_UNIFORM(texScale, "uTexScale") BUZZ_UNIFORM(wrap, "uWrap") BUZZ_UNIFORM(region, "uRegion") BUZZ_UNIFORM(texa, "uTexa") BUZZ_UNIFORM(fix, "uFix")
        BUZZ_UNIFORM(fogColor, "uFogColor")
        BUZZ_UNIFORM(dest, "uDest") BUZZ_UNIFORM(date, "uDate") BUZZ_UNIFORM(datm, "uDatm")
        BUZZ_UNIFORM(factorInAlpha, "uFactorInAlpha")
#undef BUZZ_UNIFORM
        if (x.tex >= 0)
            gl.Uniform1i(x.tex, 0);
        if (x.dest >= 0)
            gl.Uniform1i(x.dest, 1);
    }
    // PS2X_GS_GPU_TRIVIAL (see kTrivialFragmentShader)
    void trivialFragmentsWhenDue()
    {
        static const int s_after = std::getenv("PS2X_GS_GPU_TRIVIAL") ? std::atoi(std::getenv("PS2X_GS_GPU_TRIVIAL")) : 0;
        static const auto s_start = std::chrono::steady_clock::now();
        static bool s_done = false;
        if (!s_after || s_done || std::chrono::steady_clock::now() - s_start < std::chrono::seconds(s_after))
            return;
        s_done = true;
        const auto shader = [&](GLenum type, const char *body)
        {
            const GLuint sh = gl.CreateShader(type);
            const std::string text = shaderSource(body, es, dual);
            const char *source = text.c_str();
            gl.ShaderSource(sh, 1, &source, nullptr);
            gl.CompileShader(sh);
            return sh;
        };
        const GLuint p = gl.CreateProgram();
        gl.AttachShader(p, shader(GL_VERTEX_SHADER, kVertexShader));
        gl.AttachShader(p, shader(GL_FRAGMENT_SHADER, kTrivialFragmentShader));
        gl.LinkProgram(p);
        GLint linked = 0;
        gl.GetProgramiv(p, GL_LINK_STATUS, &linked);
        if (!linked)
        {
            std::fprintf(stderr, "[gs-gpu] trivial fragment shader: link failed\n");
            return;
        }
        program = p;
        locateUniforms(program, u);
        if (objects)
            if (const GLuint o = objects->initDraw(es, shaderSource(kTrivialFragmentShader, es, dual)))
            {
                objectProgram = o;
                locateUniforms(objectProgram, uo);
                runProgram = objects->runProgram();
                if (runProgram)
                    locateUniforms(runProgram, ur);
            }
        uc = uco = urc = UniformCache{};
        specLevel = specWanted = 0;
        specAbSeconds = 0;
        std::fprintf(stderr, "[gs-gpu] trivial fragment shader from now on (PS2X_GS_GPU_TRIVIAL)\n");
    }
    // the current key's state, then the batch's vertices or the object
    void execute(const ObjectDraw *object)
    {
        trivialFragmentsWhenDue();
        const bool timed = (buzz::g_gsGpuTimer.load(std::memory_order_relaxed) && !es || gpuTimerEnv()) && gl.GetQueryObjectui64v;
        if (timed)
        {
            if (!timerQueries[0])
                gl.GenQueries(static_cast<GLsizei>(timerQueries.size()), timerQueries.data());
            if (timerNext - timerDone == timerQueries.size())
                collectTimers(timerDone + 1u);
            gl.BeginQuery(0x88BF, timerQueries[timerNext % timerQueries.size()]); // GL_TIME_ELAPSED
        }
        executeDraw(object);
        if (drawLogOn())
        {
            const DrawKey &k = key;
            if (object)
                std::fprintf(stderr, "[drawlog] %llu O src=%x n=%u fl=%x tex=%u alpha=%llx abe=%u test=%llx zm=%u rect=%d,%d-%d,%d\n",
                             (unsigned long long)presentsTotal, object->header->source, object->header->nVerts, object->header->flags, k.texName,
                             (unsigned long long)k.alpha, k.abe, (unsigned long long)k.test, k.zmask, lastCovered.x0, lastCovered.y0,
                             lastCovered.x1, lastCovered.y1);
            else
                std::fprintf(stderr, "[drawlog] %llu B %s v=%zu tex=%u alpha=%llx abe=%u test=%llx zm=%u\n", (unsigned long long)presentsTotal,
                             breakName(lastCause), vertices.size(), k.texName, (unsigned long long)k.alpha, k.abe, (unsigned long long)k.test, k.zmask);
        }
        if (!object)
            objPrev = false;
        if (timed)
        {
            gl.EndQuery(0x88BF);
            const size_t slot = timerNext % timerQueries.size();
            const DrawKey &k = key;
            const uint32_t kind = !object ? 0u : (object->run >= 0 && objects->runSize(object->run) > 1u) ? 2u : 1u;
            timerCat[slot] = static_cast<uint8_t>(kind << 4 | (k.tme ? 8u : 0u) | (k.abe ? 4u : 0u) | ((k.test & 1u) ? 2u : 0u) |
                                                  (((k.test >> 14) & 1u) ? 1u : 0u));
            timerPixels[slot] = lastCovered.x1 > lastCovered.x0 && lastCovered.y1 > lastCovered.y0
                                    ? static_cast<uint32_t>((lastCovered.x1 - lastCovered.x0) * (lastCovered.y1 - lastCovered.y0))
                                    : 0u;
            ++timerNext;
        }
    }
    void executeDraw(const ObjectDraw *object)
    {
        const DrawKey &k = key;
        RenderTarget &rt = target(k.fbp, k.fbw, static_cast<uint8_t>(k.fpsm));
        DepthTarget &dt = depthTarget(k.zbp, k.fbw, static_cast<uint8_t>(k.zpsm));
        dt.gpuNewer = dt.gpuNewer || !k.zmask;
        if (rt.psm != GS_PSM_CT32 && rt.psm != GS_PSM_CT24)
            unsupported(4);
        if (!k.colclamp)
            unsupported(5);
        // Also guard a cached texture when only FRAME changed since resolution.
        const bool date = ((k.test >> 14) & 1u) != 0u && rt.psm != GS_PSM_CT24;
        uint32_t copyX0=0u, copyY0=0u, copyX1=rt.width, copyY1=rt.height;
        if (date && !object && !(k.tme && (k.texName == rt.tex || (feedbackTexture && k.texName == feedbackTexture))))
        {
            // DATE fetches only the pixels covered by this primitive. A small
            // mask should not copy an entire 1024-row colour attachment.
            float x0=float(rt.width), y0=float(rt.height), x1=0.0f, y1=0.0f;
            for (const Vertex &v : vertices)
            {
                x0=std::min(x0,v.x); y0=std::min(y0,v.y);
                x1=std::max(x1,v.x); y1=std::max(y1,v.y);
            }
            copyX0=std::max<uint32_t>(k.sx0,uint32_t(std::max(0.0f,std::floor(x0))));
            copyY0=std::max<uint32_t>(k.sy0,uint32_t(std::max(0.0f,std::floor(y0))));
            copyX1=std::min<uint32_t>(uint32_t(k.sx1)+1u,uint32_t(std::max(0.0f,std::ceil(x1))));
            copyY1=std::min<uint32_t>(uint32_t(k.sy1)+1u,uint32_t(std::max(0.0f,std::ceil(y1))));
        }
        const GLuint destinationCopy = date ? snapshotFeedback(rt,copyX0,copyY0,copyX1,copyY1) : 0;
        const GLuint sampledTexture = k.tme && k.texName == rt.tex ?
            (destinationCopy ? destinationCopy : snapshotFeedback(rt)) : k.texName;
        bindFramebuffer(rt.tex, dt.tex);
        shadowViewport(rt.width * scale, rt.height * scaleY);
        if (!lean || !shadow.valid)
        {
            gl.Enable(GL_SCISSOR_TEST);
            gl.Enable(GL_DEPTH_TEST);
        }
        shadowScissor(k.sx0 * scale, k.sy0 * scaleY, std::max(0, static_cast<int>(k.sx1) - static_cast<int>(k.sx0) + 1) * scale,
                   std::max(0, static_cast<int>(k.sy1) - static_cast<int>(k.sy0) + 1) * scaleY);
        const bool runDraw = object && object->run >= 0 && objects->runSize(object->run) > 1u;
        if (specAbSeconds > 0) // PS2X_GS_SPEC_AB=N: on and off every N seconds (A/B within one scene)
        {
            static const auto s_start = std::chrono::steady_clock::now();
            const bool on = (std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - s_start).count() / specAbSeconds) % 2 != 0;
            specLevel = on ? specWanted : specAbFrom;
        }
        if (buzz::g_gsSpecActive.load(std::memory_order_relaxed) != specLevel && (specLevel || specAbSeconds > 0))
            buzz::g_gsSpecActive.store(specLevel, std::memory_order_relaxed);
        const bool specDraw = specLevel >= (object ? 2 : 1);
        if (object && !specDraw)
            objects->select(0);
        cu = specDraw ? &recU : runDraw ? &ur : object ? &uo : &u;
        cuc = runDraw ? &urc : object ? &uco : &uc;
        recording = specDraw;
        specBound = 0;
        if (!specDraw)
            gl.UseProgram(runDraw ? runProgram : object ? objectProgram : program);
        if (!object)
            setF2(cu->viewport, static_cast<float>(rt.width), static_cast<float>(rt.height));
        setI(cu->tme, k.tme);
        setI(cu->fst, k.fst);
        setI(cu->iip, k.iip);
        setI(cu->fge, k.fge);
        setI(cu->fba, k.fba);
        setI(cu->pabe, k.pabe);
        setI(cu->date, date);
        setI(cu->datm, (k.test >> 15) & 1u);
        if (date)
        {
            gl.ActiveTexture(GL_TEXTURE1);
            gl.BindTexture(GL_TEXTURE_2D, destinationCopy);
        }
        gl.ActiveTexture(GL_TEXTURE0);
        setF3(cu->fogColor, static_cast<float>(k.fogRgb & 0xFF), static_cast<float>((k.fogRgb >> 8) & 0xFF),
                     static_cast<float>((k.fogRgb >> 16) & 0xFF));
        if (k.tme)
        {
            gl.ActiveTexture(GL_TEXTURE0);
            gl.BindTexture(GL_TEXTURE_2D, sampledTexture);
            setI(cu->tfx, k.tfx);
            setI(cu->tcc, k.tcc);
            // hardware bilinear (PS2X_GS_HWLINEAR=1): linear filter, texels already RGBA (no TEXA decode in the
            // shader), and per axis a wrap mode GL has: REPEAT over the whole texture or CLAMP to its last texel
            int linearMode = static_cast<int>(k.linear);
            GLuint sampler = 0;
            if (hwLinear && k.linear && (k.texa & 3u) == 0u)
            {
                const uint32_t wms = k.clamp & 3u, wmt = (k.clamp >> 2) & 3u;
                const bool okS = wms == 0u ? k.texW == k.limitW : wms == 1u && k.texW >= k.limitW;
                const bool okT = wmt == 0u ? k.texH == k.limitH : wmt == 1u && k.texH >= k.limitH;
                if (okS && okT)
                {
                    GLuint &name = linearSamplers[wms | (wmt << 1)];
                    if (!name)
                    {
                        gl.GenSamplers(1, &name);
                        gl.SamplerParameteri(name, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                        gl.SamplerParameteri(name, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                        gl.SamplerParameteri(name, GL_TEXTURE_WRAP_S, wms == 0u ? GL_REPEAT : GL_CLAMP_TO_EDGE);
                        gl.SamplerParameteri(name, GL_TEXTURE_WRAP_T, wmt == 0u ? GL_REPEAT : GL_CLAMP_TO_EDGE);
                    }
                    sampler = name;
                    linearMode = 2;
                    ++hwLinearDraws;
                }
            }
            if (sampler != boundSampler)
                gl.BindSampler(0, boundSampler = sampler);
            setI(cu->linear, linearMode);
            setI2(cu->texSize, k.texW, k.texH);
            setI2(cu->texLimit, k.limitW, k.limitH);
            setI2(cu->texScale, k.texScale ? static_cast<GLint>(scale) : 1, k.texScale ? static_cast<GLint>(scaleY) : 1);
            setI4(cu->texa, static_cast<int>(k.texa & 3u), static_cast<int>((k.texa >> 8) & 0xFFu),
                  static_cast<int>((k.texa >> 16) & 0xFFu), static_cast<int>(k.texa >> 24));
            setI4(cu->wrap, static_cast<int>(k.clamp & 3u), static_cast<int>((k.clamp >> 2) & 3u), 0, 0);
            setI4(cu->region, static_cast<int>((k.clamp >> 4) & 0x3FFu), static_cast<int>((k.clamp >> 14) & 0x3FFu),
                         static_cast<int>((k.clamp >> 24) & 0x3FFu), static_cast<int>((k.clamp >> 34) & 0x3FFu));
        }
        else
        {
            gl.BindTexture(GL_TEXTURE_2D, 0); // no stale render-target binding for an untextured draw
            if (boundSampler)
                gl.BindSampler(0, boundSampler = 0);
        }
        const uint32_t C = (k.alpha >> 4) & 3u;
        setF(cu->fix, k.abe && C == 2u ? static_cast<float>((k.alpha >> 32) & 0xFFu) / 128.0f : -1.0f);
        setBlend(k);

        // colour write mask (whole channels only)
        const auto channel = [&](uint32_t shift) -> GLboolean
        {
            const uint32_t m = (k.fbmsk >> shift) & 0xFFu;
            if (m != 0u && m != 0xFFu)
                unsupported(2);
            return m == 0xFFu ? GL_FALSE : GL_TRUE;
        };
        const GLboolean wr = channel(0), wg = channel(8), wb = channel(16);
        GLboolean wa = rt.psm == GS_PSM_CT24 ? GL_FALSE : channel(24);

        const uint32_t ztst = static_cast<uint32_t>((k.test >> 17) & 3u);
        shadowDepthFunc(ztst == 0u ? GL_NEVER : ztst == 1u ? GL_ALWAYS : ztst == 2u ? GL_GEQUAL : GL_GREATER);
        const bool zwrite = !k.zmask;

        GLenum mode = GL_TRIANGLES;
        GLsizei count = static_cast<GLsizei>(vertices.size());
        GLint firstVertex = 0;
        if (object)
        {
            const float target[4] = {object->originX, object->originY, 2.0f / static_cast<float>(rt.width), 2.0f / static_cast<float>(rt.height)};
            const float zScale = static_cast<float>(1.0 / static_cast<double>(zMax(static_cast<uint8_t>(k.zpsm))));
            if (object->run >= 0)
            {
                uint32_t m = GL_TRIANGLES;
                count = static_cast<GLsizei>(objects->bindRun(object->run, target, zScale, m));
                mode = m;
            }
            else
            {
                count = static_cast<GLsizei>(objects->bindDraw(object->packet, *object->header, target, zScale));
                const uint32_t type = static_cast<uint32_t>(object->header->tagLo >> 47) & 7u;
                mode = type == GS_PRIM_TRISTRIP ? GL_TRIANGLE_STRIP : type == GS_PRIM_TRIFAN ? GL_TRIANGLE_FAN : GL_TRIANGLES;
            }
        }
        else
        {
            gl.BindBuffer(GL_ARRAY_BUFFER, vbo);
            const size_t bytes = vertices.size() * sizeof(Vertex);
            vertexBytes += bytes;
            if (lean)
            {
                // PS2X_GPU_LEAN: the batches follow each other in a ring, orphaned when full, instead of a new store each
                if (ringHead + bytes > ringSize)
                {
                    ringSize = std::max<size_t>(ringSize ? ringSize : (4u << 20), bytes);
                    gl.BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(ringSize), nullptr, GL_STREAM_DRAW);
                    ringHead = 0;
                }
                // PS2X_GL_MAP_UNSYNC (default on Android): the part of the ring past ringHead is unused until the next
                // orphaning, so it is written unsynchronised; glBufferSubData into a store the GPU still reads made the
                // Mali-G52 driver copy the whole ring (62 % of the GsGpu's time on the TCL TV)
                void *mapped = mapUnsync() ? gl.MapBufferRange(GL_ARRAY_BUFFER, static_cast<GLintptr>(ringHead), static_cast<GLsizeiptr>(bytes),
                                                               GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT)
                                           : nullptr;
                if (mapped)
                {
                    std::memcpy(mapped, vertices.data(), bytes);
                    gl.UnmapBuffer(GL_ARRAY_BUFFER);
                }
                else
                    gl.BufferSubData(GL_ARRAY_BUFFER, static_cast<GLintptr>(ringHead), static_cast<GLsizeiptr>(bytes), vertices.data());
                firstVertex = static_cast<GLint>(ringHead / sizeof(Vertex));
                ringHead += bytes;
            }
            else
                gl.BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(bytes), vertices.data(), GL_STREAM_DRAW);
            gl.BindVertexArray(vao);
        }

        const bool ate = (k.test & 1u) != 0u;
        const int atst = ate ? static_cast<int>((k.test >> 1) & 7u) : 1;
        setI(cu->atst, atst);
        setI(cu->aref, static_cast<int>((k.test >> 4) & 0xFFu));
        const uint32_t afail = static_cast<uint32_t>((k.test >> 12) & 3u);
        const auto pass = [&](int atPass, GLboolean r, GLboolean g, GLboolean b, GLboolean a, bool depth)
        {
            if (atPass == 2) // PS2X_GS_GPU_STATS: the second passes by AFAIL, depth written, alpha written
                ++pass2Kinds[afail * 4u + (zwrite ? 2u : 0u) + (wa ? 1u : 0u)];
            { // PS2X_GS_GPU_STATS: pixels of the bounding rectangles drawn, by sort of draw (step P: the fill rate)
                const uint64_t w = lastCovered.x1 > lastCovered.x0 ? static_cast<uint64_t>(lastCovered.x1 - lastCovered.x0) : 0u;
                const uint64_t h = lastCovered.y1 > lastCovered.y0 ? static_cast<uint64_t>(lastCovered.y1 - lastCovered.y0) : 0u;
                const uint64_t area = w * h;
                const uint32_t cat = (object ? 8u : 0u) | (k.abe ? 4u : 0u) | (atPass ? 2u : 0u) | (area >= 640u * 224u ? 1u : 0u);
                areaPixels[cat] += area;
                ++areaDraws[cat];
                // PS2X_GS_GPU_STATS=2, desktop GL: the fragments that passed every test, counted by GL_SAMPLES_PASSED
                static const bool s_samples = std::getenv("PS2X_GS_GPU_STATS") && std::atoi(std::getenv("PS2X_GS_GPU_STATS")) >= 2;
                if (s_samples && !es && gl.GenQueries && gl.GetQueryObjectui64v)
                {
                    GLuint q = 0;
                    if (!freeSampleQueries.empty())
                        q = freeSampleQueries.back(), freeSampleQueries.pop_back();
                    else
                        gl.GenQueries(1, &q);
                    gl.BeginQuery(0x8914, q); // GL_SAMPLES_PASSED
                    sampleQuery = q;
                    sampleCat = cat;
                }
            }
            setI(cu->atPass, atPass);
            if (specDraw)
                useSpecProgram(runDraw ? 2u : object ? 1u : 0u);
            shadowMasks(r, g, b, a, depth ? GL_TRUE : GL_FALSE);
            shadow.valid = true;
            if (object)
                objects->draw(mode, count);
            else
                gl.DrawArrays(mode, firstVertex, count);
            if (sampleQuery)
            {
                gl.EndQuery(0x8914);
                pendingSamples.push_back({sampleQuery, sampleCat, k.fbp, k.fbw, static_cast<uint32_t>(k.fpsm), k.tme, k.texName,
                                          static_cast<uint32_t>(count), static_cast<uint32_t>(atPass), lastCovered});
                sampleQuery = 0;
            }
            drawCalls.fetch_add(1u, std::memory_order_relaxed);
            if (atPass == 2)
                ++breaks[object ? BrPass2Object : BrPass2];
        };
        // PS2X_GPU_MERGE >= 2: the result of the test over the batch's alpha range, when constant (-1: either)
        int known = object && object->run >= 0 ? runs[object->run].known : -1;
        if (mergeAlpha && ate && atst != 1 && !(object && object->run >= 0))
        {
            uint32_t clo = 255u, chi = 0u;
            for (const Vertex &v : vertices)
            {
                clo = std::min<uint32_t>(clo, v.a);
                chi = std::max<uint32_t>(chi, v.a);
            }
            if (!object || objectAlpha(object->packet, *object->header, clo, chi))
                known = alphaTestResult(k, clo, chi);
        }
        // PS2X_GPU_ONEPASS=1 (off by default): when the fragments failing the test are written the same way as those
        // passing it (FB_ONLY without depth write, RGB_ONLY when alpha is not written either), one pass without the
        // test, in primitive order (65 % of the second passes of a round). Not neutral: the m1rw capture falls from
        // 99 to 44.6 dB against the two passes (overlapping fragments of one draw blended in another order; which order
        // the PS2 gives is not settled), and no gain measured on the TCL TV (VBlank 40.0 -> 40.8 Hz, one run each)
        static const bool s_onePass = std::getenv("PS2X_GPU_ONEPASS") && std::atoi(std::getenv("PS2X_GPU_ONEPASS")) != 0;
        const bool failSameAsPass = !zwrite && (afail == 1u || (afail == 3u && (!wa || rt.psm != GS_PSM_CT32)));
        if (!ate || atst == 1 || (s_onePass && failSameAsPass))
            pass(0, wr, wg, wb, wa, zwrite);
        else if (known == 1)
            pass(1, wr, wg, wb, wa, zwrite); // the fail pass would draw nothing
        else
        {
            if ((!merge || atst != 0) && known != 0) // NEVER: no fragment passes (PS2X_GPU_MERGE skips that pass)
                pass(1, wr, wg, wb, wa, zwrite); // fragments passing the test
            switch (afail)
            {
            case 1: // FB_ONLY
                pass(2, wr, wg, wb, wa, false);
                break;
            case 2: // ZB_ONLY
                if (zwrite)
                    pass(2, GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE, true);
                break;
            case 3: // RGB_ONLY (FB_ONLY for 24/16-bit frames)
                pass(2, wr, wg, wb, rt.psm == GS_PSM_CT32 ? GL_FALSE : wa, false);
                break;
            default: // KEEP
                break;
            }
        }
        if (object)
        {
            objects->endDraw();
            cu = &u;
            cuc = &uc;
            ++breaks[BrObjectDraw];
            ++objectDraws;
            reportObjects();
        }
        else
            watch(k, rt, count);
        if (specDraw)
        {
            recording = false;
            cu = &u;
            cuc = &uc;
        }
    }

    // PS2X_GS_SPEC=1: the program of the recorded state (compiled the first time), then the recorded uniforms it has
    void useSpecProgram(uint32_t kind) // 0 a batch, 1 an object, 2 a run of objects
    {
        const auto value = [&](GLint field) { return rec[field].kind ? static_cast<int>(rec[field].v[0]) : 0; };
        const int tme = value(recU.tme) != 0, atPass = value(recU.atPass), date = value(recU.date) != 0;
        const int texaMode = tme ? static_cast<int>(rec[recU.texa].v[0] & 3u) : 0;
        float fix = -1.0f;
        if (rec[recU.fix].kind)
            std::memcpy(&fix, &rec[recU.fix].v[0], sizeof(fix));
        const int c[14] = {tme, tme ? value(recU.fst) : 0, tme ? value(recU.tfx) & 3 : 0, tme ? value(recU.tcc) != 0 : 0,
                           value(recU.iip) != 0, tme ? value(recU.linear) & 3 : 0, value(recU.fge) != 0, value(recU.fba) != 0,
                           value(recU.pabe) != 0, atPass ? value(recU.atst) & 7 : 1, atPass & 3, date,
                           date ? value(recU.datm) != 0 : 0, texaMode};
        uint32_t key = fix >= 0.0f ? 1u : 0u;
        static const int bits[14] = {1, 1, 2, 1, 1, 2, 1, 1, 1, 3, 2, 1, 1, 2};
        for (int i = 0, shift = 1; i < 14; shift += bits[i++])
            key |= static_cast<uint32_t>(c[i]) << shift;
        const uint32_t state = key;
        key |= kind << 24;
        std::unique_ptr<SpecProgram> &slot = specPrograms[key];
        if (!slot)
        {
            slot = std::make_unique<SpecProgram>();
            char spec[512];
            std::snprintf(spec, sizeof(spec),
                          "#define BUZZ_SPEC 1\nconst int uTme = %d, uFst = %d, uTfx = %d, uTcc = %d, uIip = %d, uLinear = %d, "
                          "uFge = %d, uFba = %d, uPabe = %d, uAtst = %d, uAtPass = %d, uDate = %d, uDatm = %d, uTexaMode = %d;\n"
                          "const bool uFixOn = %s;\n",
                          c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[9], c[10], c[11], c[12], c[13], (key & 1u) ? "true" : "false");
            const auto shader = [&](GLenum type, const std::string &text)
            {
                const GLuint sh = gl.CreateShader(type);
                const char *source = text.c_str();
                gl.ShaderSource(sh, 1, &source, nullptr);
                gl.CompileShader(sh);
                return sh;
            };
            if (kind)
            {
                // an object or a run: rw_render's variant for the state (its draw and run programs, compiled together)
                auto found = objectVariants.find(state);
                if (found == objectVariants.end())
                {
                    const int v = objects->addVariant(shaderSource(kFragmentShader, es, dual, spec));
                    found = objectVariants.emplace(state, v).first;
                    if (v < 0 && specLinkFailures++ == 0)
                        std::fprintf(stderr, "[gs-gpu] specialised object program %x: link failed, general program instead\n", state);
                }
                slot->variant = found->second;
                if (found->second >= 0)
                {
                    slot->program = objects->variantProgram(found->second, kind == 2u);
                    locateUniforms(slot->program, slot->u);
                    std::fprintf(stderr, "[gs-gpu] specialised object program %zu (%s): state %x\n", specPrograms.size(), kind == 2u ? "run" : "draw", state);
                }
            }
            else
            {
            const GLuint p = gl.CreateProgram();
            gl.AttachShader(p, shader(GL_VERTEX_SHADER, shaderSource(kVertexShader, es, dual)));
            gl.AttachShader(p, shader(GL_FRAGMENT_SHADER, shaderSource(kFragmentShader, es, dual, spec)));
            gl.LinkProgram(p);
            GLint linked = 0;
            gl.GetProgramiv(p, GL_LINK_STATUS, &linked);
            if (linked)
            {
                slot->program = p;
                locateUniforms(p, slot->u);
                std::fprintf(stderr, "[gs-gpu] specialised program %zu: state %x\n", specPrograms.size(), key);
            }
            else if (specLinkFailures++ == 0)
            {
                char log[2048];
                gl.GetProgramInfoLog(p, sizeof(log), nullptr, log);
                std::fprintf(stderr, "[gs-gpu] specialised program %x: link failed, general program instead: %s\n", key, log);
            }
            }
            specBound = 0;
        }
        SpecProgram general{kind == 2u ? runProgram : kind ? objectProgram : program, kind == 2u ? ur : kind ? uo : u, {}};
        SpecProgram &sp = slot->program ? *slot : general;
        UniformCache &cache = slot->program ? slot->cache : kind == 2u ? urc : kind ? uco : uc;
        if (kind)
        {
            objects->select(slot->program ? slot->variant : 0);
            ++(slot->program ? specObjectDraws : generalObjectDraws);
        }
        if (sp.program != specBound)
            gl.UseProgram(specBound = sp.program);
        recording = false;
        cu = &sp.u;
        cuc = &cache;
        const GLint *locations = reinterpret_cast<const GLint *>(&sp.u);
        for (size_t i = 0; i < kUniformFields; ++i)
        {
            const Recorded &r = rec[i];
            float f[3];
            std::memcpy(f, r.v.data(), sizeof(f));
            switch (r.kind)
            {
            case 1: setI(locations[i], static_cast<int>(r.v[0])); break;
            case 2: setI2(locations[i], static_cast<int>(r.v[0]), static_cast<int>(r.v[1])); break;
            case 3: setI4(locations[i], static_cast<int>(r.v[0]), static_cast<int>(r.v[1]), static_cast<int>(r.v[2]), static_cast<int>(r.v[3])); break;
            case 4: setF(locations[i], f[0]); break;
            case 5: setF2(locations[i], f[0], f[1]); break;
            case 6: setF3(locations[i], f[0], f[1], f[2]); break;
            default: break;
            }
        }
        cu = &recU;
        cuc = &uc;
        recording = true;
    }

    // PS2X_GPU_MERGE >= 2: the vertex alpha range of a token as the vertex stage of rw/rw_render.cpp computes it
    // (base alpha, at most 255 when lit, times the colour scale when lit or a token; the lights add only to RGB), from
    // the base alphas of its mesh or of the packet's vertices; false when unknown or when the GIF's 8-bit wrap could apply
    std::unordered_map<uint64_t, std::pair<float, float>> meshAlpha; // (source, nVerts): base alpha range
    bool objectAlpha(const uint8_t *packet, const rwobj::RwObjectHeader &h, uint32_t &lo, uint32_t &hi)
    {
        const auto range = [](const rwobj::RwObjectVertex *v, uint32_t n)
        {
            float a0 = v[0].col[3], a1 = v[0].col[3];
            for (uint32_t i = 1; i < n; ++i)
            {
                a0 = std::min(a0, v[i].col[3]);
                a1 = std::max(a1, v[i].col[3]);
            }
            return std::make_pair(a0, a1);
        };
        if (!h.nVerts)
            return false;
        if (h.flags & rwobj::FXd)
        {
            // A4D: min(base + the lights' whole steps, cap), then the environment pass min(floor(K + a * A), cap); no
            // colour scale. A light with a negative alpha could lower it: unknown
            const rwobj::RwObjectXd *x = rwobj::xd(packet, h);
            if (!x)
                return false;
            for (int l = 0; l < 4; ++l)
                if (!(x->light[l][3] >= 0.0f))
                    return false;
            float a0 = std::min(x->base[3], x->cap[3]), a1 = x->cap[3];
            if (h.flags & rwobj::FXdEnv)
            {
                if (!(x->envA >= 0.0f))
                    return false;
                a0 = std::min(std::floor(x->envK[3] + a0 * x->envA), x->cap[3]);
                a1 = std::min(std::floor(x->envK[3] + a1 * x->envA), x->cap[3]);
            }
            if (!(a0 >= 0.0f) || !(a1 < 256.0f))
                return false;
            lo = static_cast<uint32_t>(a0);
            hi = static_cast<uint32_t>(a1);
            return true;
        }
        std::pair<float, float> base;
        if (h.flags & rwobj::FMesh)
        {
            if (!rwobj::g_mesh)
                return false;
            const uint64_t id = (static_cast<uint64_t>(h.source) << 32) | h.nVerts;
            auto found = meshAlpha.find(id);
            if (found == meshAlpha.end())
            {
                const rwobj::RwObjectVertex *v = rwobj::g_mesh(h.source, h.nVerts);
                if (!v)
                    return false;
                found = meshAlpha.emplace(id, range(v, h.nVerts)).first;
            }
            base = found->second;
        }
        else
            base = range(reinterpret_cast<const rwobj::RwObjectVertex *>(rwobj::vertexData(packet, h)), h.nVerts);
        float a0 = base.first, a1 = base.second;
        if (h.flags & rwobj::FLit)
            a0 = std::min(a0, 255.0f), a1 = std::min(a1, 255.0f);
        const float sa = (h.flags & (rwobj::FLit | rwobj::FMesh)) ? h.scale[3] : 1.0f;
        if (!(sa >= 0.0f) || !(a0 >= 0.0f))
            return false;
        const float t0 = std::trunc(a0 * sa), t1 = std::trunc(a1 * sa);
        if (!(t1 < 256.0f))
            return false;
        lo = static_cast<uint32_t>(t0);
        hi = static_cast<uint32_t>(t1);
        return true;
    }

    // coverage of the native path, every PS2X_RWGPU_REPORT objects (100000; 0: never)
    void reportObjects()
    {
        static const uint64_t s_every = std::getenv("PS2X_RWGPU_REPORT") ? std::strtoull(std::getenv("PS2X_RWGPU_REPORT"), nullptr, 10) : 100000u;
        if (!s_every || !objects || (objectDraws + objectFallbacks) % s_every != 0u)
            return;
        const auto &st = objects->stats();
        std::fprintf(stderr, "[rwgpu] objects: %llu native (%llu tokens), %llu from their vertices | %llu meshes, %.1f%% hits, %.1f MB uploaded\n",
                     (unsigned long long)objectDraws, (unsigned long long)objectTokens, (unsigned long long)objectFallbacks, (unsigned long long)st.meshes,
                     100.0 * st.meshHits / std::max<uint64_t>(1, st.meshHits + st.meshMisses), st.uploadBytes / 1048576.0);
        if (specObjectDraws || generalObjectDraws)
            std::fprintf(stderr, "[rwgpu] specialised object passes (PS2X_GS_SPEC=2): %llu, general %llu, %zu variants\n",
                         (unsigned long long)specObjectDraws, (unsigned long long)generalObjectDraws, objectVariants.size());
    }

    // the object of a carrier packet (gs_rw_object.h) from its persistent mesh: the rows it can touch and sample come
    // from the projected corners of the mesh's extent; with DATE, or without the object program, its triangles
    void drawObject(const GSDrawState &state, const uint8_t *packet, uint32_t bytes)
    {
        const rwobj::RwObjectHeader *h = rwobj::match(packet, bytes);
        if (!h)
            return;
        const GSContext &ctx = state.context;
        const bool date = ((ctx.test >> 14) & 1u) != 0u && ctx.frame.psm != GS_PSM_CT24;
        const buzz::rwrender::MeshBounds *b = objects && !date ? objects->prepare(packet, *h) : nullptr;
        if (!b)
        {
            static thread_local std::vector<GSVertex> verts, list;
            list.clear();
            rwobj::vertices(packet, *h, verts);
            rwobj::triangles(*h, verts, list, packet);
            drawList(state, list.data(), static_cast<uint32_t>(list.size()));
            prevOpaque = false;
            ++objectFallbacks;
            reportObjects();
            return;
        }
        GSVertex proxy[8]{};
        bool behind = false;
        for (uint32_t c = 0; c < 8u; ++c)
        {
            const float p[3] = {(c & 1u) ? b->hi[0] : b->lo[0], (c & 2u) ? b->hi[1] : b->lo[1], (c & 4u) ? b->hi[2] : b->lo[2]};
            float v[4];
            for (int i = 0; i < 4; ++i)
                v[i] = h->m[3][i] + h->m[0][i] * p[0] + h->m[1][i] * p[1] + h->m[2][i] * p[2];
            behind = behind || !(v[3] > 1e-6f);
            const float q = v[3] > 1e-6f ? 1.0f / v[3] : 0.0f;
            proxy[c].x = v[0] * q + h->off[0];
            proxy[c].y = v[1] * q + h->off[1];
            proxy[c].s = (c & 1u) ? b->uvHi[0] : b->uvLo[0];
            proxy[c].t = (c & 2u) ? b->uvHi[1] : b->uvLo[1];
            proxy[c].q = 1.0f;
        }
        const float ofx = static_cast<float>(ctx.xyoffset.ofx) / 16.0f, ofy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;
        if (behind) // a corner behind the eye: every row of the scissor, every texture row
            for (uint32_t c = 0; c < 8u; ++c)
            {
                proxy[c].x = ofx + static_cast<float>((c & 1u) ? ctx.scissor.x1 + 1u : ctx.scissor.x0);
                proxy[c].y = ofy + static_cast<float>((c & 2u) ? ctx.scissor.y1 + 1u : ctx.scissor.y0);
                proxy[c].q = 0.0f;
            }
        if (openCount || !vertices.empty())
            flushBatch(BrObject); // the triangles before it, in stream order (a pending run stays open)
        prepare(state, proxy, 8u, false);
        objectTokens += (h->flags & rwobj::FMesh) != 0u;
        const uint32_t type = static_cast<uint32_t>(h->tagLo >> 47) & 7u;
        prims.fetch_add(type == GS_PRIM_TRIANGLE ? h->nVerts / 3u : h->nVerts > 2u ? h->nVerts - 2u : 0u, std::memory_order_relaxed);
        const bool afterObject = objPrev;
        const ObjectDraw object{packet, h, ofx, ofy};
        objPrev = true;
        if (mergeRuns && !(key.tme && (key.texScale || key.texName == feedbackTexture)))
        {
            const int known = objectKnown(key, object);
            const bool opaque = opaqueToken(key, object, known);
            const bool deferred = afterObject && prevOpaque && additiveToken(key, known) && samePlacement(packet, *h);
            prevOpaque = opaque;
            prevPacket.assign(packet, packet + bytes);
            if (deferred)
            {
                if (joinRun(1, key, known, ofx, ofy, packet, *h))
                    return;
                drawRuns();
                if (joinRun(1, key, known, ofx, ofy, packet, *h))
                    return;
            }
            else if (opaque && runs[1].pending) // before the deferred passes
            {
                if (joinRun(0, key, known, ofx, ofy, packet, *h))
                    return;
                drawRun(0);
                if (joinRun(0, key, known, ofx, ofy, packet, *h))
                    return;
                execute(&object);
                return;
            }
            else
            {
                if (!runs[1].pending && joinRun(0, key, known, ofx, ofy, packet, *h))
                    return;
                drawRuns();
                if (joinRun(0, key, known, ofx, ofy, packet, *h))
                    return;
            }
        }
        else
            prevOpaque = false;
        drawRuns();
        execute(&object);
    }

    // PS2X_GS_GPU_WATCH=<ms>: wait for every batch on the GPU and describe the ones slower than that (GPU hang hunt;
    // a hung batch is reported before the driver resets the context)
    void watch(const DrawKey &k, const RenderTarget &rt, GLsizei count)
    {
        static const int s_watchMs = std::getenv("PS2X_GS_GPU_WATCH") ? std::atoi(std::getenv("PS2X_GS_GPU_WATCH")) : 0;
        if (s_watchMs <= 0)
            return;
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f, smin = 1e30f, smax = -1e30f, qmin = 1e30f, qmax = -1e30f;
        uint32_t bad = 0;
        for (const Vertex &v : vertices)
        {
            if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z) || !std::isfinite(v.s) ||
                !std::isfinite(v.t) || !std::isfinite(v.q))
                ++bad;
            x0 = std::min(x0, v.x), x1 = std::max(x1, v.x), y0 = std::min(y0, v.y), y1 = std::max(y1, v.y);
            smin = std::min({smin, v.s, v.t}), smax = std::max({smax, v.s, v.t});
            qmin = std::min(qmin, v.q), qmax = std::max(qmax, v.q);
        }
        const auto describe = [&](const char *what, double ms)
        {
            std::fprintf(stderr,
                         "[gs-gpu-watch] %s %.1f ms: verts=%d nonfinite=%u bbox=(%.1f,%.1f)-(%.1f,%.1f) st=[%g,%g] q=[%g,%g] "
                         "rt fbp=%u fbw=%u psm=%u %ux%u scissor=(%u,%u)-(%u,%u) test=%llx alpha=%llx tme=%u fst=%u tex=%u %ux%u "
                         "limit=%ux%u clamp=%llx linear=%u tfx=%u zbp=%u zpsm=%u zmask=%u gl_error=%x\n",
                         what, ms, static_cast<int>(count), bad, x0, y0, x1, y1, smin, smax, qmin, qmax, k.fbp, k.fbw, k.fpsm,
                         rt.width, rt.height, k.sx0, k.sy0, k.sx1, k.sy1, static_cast<unsigned long long>(k.test),
                         static_cast<unsigned long long>(k.alpha), k.tme, k.fst, k.texName, k.texW, k.texH, k.limitW, k.limitH,
                         static_cast<unsigned long long>(k.clamp), k.linear, k.tfx, k.zbp, k.zpsm, k.zmask, gl.GetError());
        };
        if (bad)
            describe("non-finite", 0.0);
        const auto start = std::chrono::steady_clock::now();
        GLsync fence = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        const GLenum r = gl.ClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, static_cast<GLuint64>(s_watchMs) * 1000000ull);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (r == GL_TIMEOUT_EXPIRED || r == GL_WAIT_FAILED)
        {
            describe(r == GL_TIMEOUT_EXPIRED ? "SLOW (still running)" : "WAIT FAILED", ms);
            std::fflush(stderr);
            gl.ClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 30000000000ull);
            describe("finished after", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        }
        gl.DeleteSync(fence);
    }

    // ---------------------------------------------------------------- presentation and readbacks
    // GLES 3.0 cannot read a depth buffer: the depth texture is drawn into an RGBA8 target, each float's bits as bytes
    void readDepthEs(GLuint depthTex, uint32_t w, uint32_t h, float *out)
    {
        if (!depthPackProgram)
        {
            std::fill(out, out + static_cast<size_t>(w) * h, 0.0f);
            return;
        }
        if (!depthPackTex)
        {
            gl.GenTextures(1, &depthPackTex);
            gl.GenFramebuffers(1, &depthPackFbo);
        }
        gl.BindTexture(GL_TEXTURE_2D, depthPackTex);
        if (depthPackW != w || depthPackH != h)
        {
            gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            depthPackW = w;
            depthPackH = h;
        }
        bindFbo(GL_FRAMEBUFFER, depthPackFbo);
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, depthPackTex, 0);
        gl.Viewport(0, 0, static_cast<GLint>(w), static_cast<GLint>(h));
        gl.Disable(GL_BLEND);
        gl.Disable(GL_DEPTH_TEST);
        shadow.valid = false; // PS2X_GPU_LEAN: the draws set their state again
        gl.Disable(GL_SCISSOR_TEST);
        gl.ColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        gl.UseProgram(depthPackProgram);
        gl.BindTexture(GL_TEXTURE_2D, depthTex);
        currentTexture = 0;
        gl.Uniform1i(depthPackSource, 0);
        gl.BindVertexArray(presentVao);
        gl.DrawArrays(GL_TRIANGLES, 0, 3);
        gl.BindVertexArray(vao);
        std::vector<uint32_t> bits(static_cast<size_t>(w) * h);
        gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
        gl.ReadPixels(0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE, bits.data());
        std::memcpy(out, bits.data(), bits.size() * sizeof(float)); // little-endian: R holds the low byte
    }

    void writeBackAll()
    {
        wbTag = "all";
        flushBatch();
        for (RenderTarget &rt : targets)
            writeBack(rt);
        for (DepthTarget &d : depths)
        {
            if (!d.gpuNewer)
                continue;
            d.used = 1024u;
            std::vector<float> depth(static_cast<size_t>(d.width) * d.used * scale * scaleY);
            if (es)
                readDepthEs(d.tex, d.width * scale, d.used * scaleY, depth.data());
            else
            {
                bindFramebuffer(target(d.zbp, d.fbw, GS_PSM_CT32).tex, d.tex); // any colour attachment will do
                gl.ReadPixels(0, 0, d.width * scale, d.used * scaleY, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
            }
            std::vector<uint32_t> raw(static_cast<size_t>(d.width) * d.used);
            const double zmax = static_cast<double>(zMax(d.psm));
            for (uint32_t y = 0; y < d.used; ++y) // one sample (the block's centre) per native pixel
                for (uint32_t x = 0; x < d.width; ++x)
                    raw[static_cast<size_t>(y) * d.width + x] = static_cast<uint32_t>(
                        static_cast<double>(depth[(static_cast<size_t>(y) * scaleY + scaleY / 2u) * d.width * scale + x * scale + scale / 2u]) * zmax + 0.5);
            cpu.WriteRect(d.psm, GSInternal::framePageBaseToBlock(d.zbp), d.fbw, 0, 0, d.width, d.used, raw.data());
            d.gpuNewer = false;
        }
    }

    // Optional on-demand capture, performed on the GL worker after pending draws.
    // Create the file named by PS2X_GS_GPU_DIAG to request a dump with that prefix.
    void dumpPresentation(const GSPresentationRequest &request)
    {
        const char *prefix = std::getenv("PS2X_GS_GPU_DIAG");
        if (!prefix)
            return;
        static uint64_t lastTick = 0;
        if (request.vsyncTick < lastTick + 60u)
            return;
        lastTick = request.vsyncTick;
        FILE *trigger = std::fopen(prefix, "rb");
        if (!trigger)
            return;
        std::fclose(trigger);
        std::remove(prefix);
        const std::string base(prefix);
        FILE *meta = std::fopen((base + ".txt").c_str(), "w");
        if (!meta)
            return;
        std::fprintf(meta, "tick=%llu pmode=%llx smode2=%llx dispfb1=%llx display1=%llx dispfb2=%llx display2=%llx preferred=%u src=%u/%u/%u dest=%u\n",
                     (unsigned long long)request.vsyncTick, (unsigned long long)request.pmode,
                     (unsigned long long)request.smode2, (unsigned long long)request.dispfb1,
                     (unsigned long long)request.display1, (unsigned long long)request.dispfb2,
                     (unsigned long long)request.display2, request.hasPreferredSource,
                     request.preferredSource.fbp, request.preferredSource.fbw, request.preferredSource.psm,
                     request.preferredDestFbp);
        for (auto &rt : targets)
        {
            std::fprintf(meta, "target fbp=%u fbw=%u psm=%u used=%u gpuNewer=%u vramNewer=%u pages=%u..%u\n",
                         rt.fbp, rt.fbw, rt.psm, rt.used, rt.gpuNewer, rt.vramNewer, rt.pageFirst, rt.pageEnd);
            if (!rt.used)
                continue;
            std::vector<uint32_t> pixels(static_cast<size_t>(rt.width) * rt.used);
            bindFramebuffer(rt.tex, 0);
            gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
            readTargetRows(rt.tex, rt.width, 0u, rt.used, pixels.data());
            const std::string path = base + "_fb" + std::to_string(rt.fbp) + "_w" + std::to_string(rt.fbw) +
                                     "_psm" + std::to_string(rt.psm) + ".ppm";
            if (FILE *f = std::fopen(path.c_str(), "wb"))
            {
                std::fprintf(f, "P6\n%u %u\n255\n", rt.width, rt.used);
                for (uint32_t pixel : pixels)
                {
                    const uint8_t rgb[] = {uint8_t(pixel), uint8_t(pixel >> 8), uint8_t(pixel >> 16)};
                    std::fwrite(rgb, 3, 1, f);
                }
                std::fclose(f);
            }
        }
        std::fclose(meta);
        std::fprintf(stderr, "[gs-gpu] presentation dump: %s\n", prefix);
    }

    // ---------------------------------------------------------------- GPU presentation
    // The display circuit as GSCpuBackend::PresentFromLocalMemory does it for one enabled circuit reading a render
    // target (Buzz: circuit 2, interlaced FRAME mode, 640x256 buffers line-doubled), done on the GPU: the displayed
    // rows are blitted (nearest, rows doubled) into an RGB texture of the presentation ring (opaque, as the CPU path
    // forces alpha to 255) that the main thread draws once the fence is signalled. Any other setup, a preferred
    // source or a request for CPU pixels uses the CPU path. Differs from it only in the black-frame fallback of
    // PresentFromLocalMemory (a black frame at FBP 0 replaced by a context frame), which is not reproduced here.
    // causes of the write-backs and target uploads (PS2X_GS_GPU_STATS)
    const char *wbTag = "?", *upTag = "?";
    std::unordered_map<std::string, uint64_t> wbCount, upCount;
    static constexpr unsigned kPresentRing = 3u;
    GLuint presentTex[kPresentRing] = {}, presentFbo[kPresentRing] = {};
    uint32_t presentW[kPresentRing] = {}, presentH[kPresentRing] = {};
    unsigned presentNext = 0;
    uint64_t gpuPresents = 0, weaves = 0;
    GLuint fieldTex = 0, fieldFbo = 0;  // the previous field (deinterlacing)
    GLint fieldW0 = 0, fieldH0 = 0;
    bool fieldValid = false, fieldHalfLine = false;

    bool presentOnGpu(const GSPresentationRequest &request, PresentationFrame &frame)
    {
        if (boundSampler) // the presentation samples with the texture's own parameters
            gl.BindSampler(0, boundSampler = 0);
        static const bool disabled = std::getenv("PS2X_GS_GPU_PRESENT") && std::atoi(std::getenv("PS2X_GS_GPU_PRESENT")) == 0;
        if (disabled || g_unshared || request.cpuPixels || request.hasPreferredSource)
            return false;
        const auto hasSetup = [](uint64_t display, uint64_t dispfb)
        {
            return ((dispfb >> 9) & 0x3Fu) != 0u || ((display >> 32) & 0x0FFFu) != 0u || ((display >> 44) & 0x07FFu) != 0u ||
                   ((display >> 23) & 0x0Fu) != 0u;
        };
        const bool valid1 = (request.pmode & 1u) != 0u && hasSetup(request.display1, request.dispfb1);
        const bool valid2 = (request.pmode & 2u) != 0u && hasSetup(request.display2, request.dispfb2);
        if (valid1 == valid2)
            return false;
        const bool interlaced = (request.smode2 & 1u) != 0u, frameMode = (request.smode2 & 2u) != 0u;
        if (interlaced && !frameMode)
            return false; // field mode: the CPU path picks alternate lines
        const uint64_t dispfb = valid1 ? request.dispfb1 : request.dispfb2;
        const uint64_t display = valid1 ? request.display1 : request.display2;
        const uint32_t fbp = static_cast<uint32_t>(dispfb & 0x1FFu), fbw = static_cast<uint32_t>((dispfb >> 9) & 0x3Fu);
        const uint8_t psm = static_cast<uint8_t>((dispfb >> 15) & 0x1Fu);
        const uint32_t ox = static_cast<uint32_t>((dispfb >> 32) & 0x7FFu), oy = static_cast<uint32_t>((dispfb >> 43) & 0x7FFu);
        const uint32_t magh = static_cast<uint32_t>((display >> 23) & 0x0Fu);
        const uint32_t width = (static_cast<uint32_t>((display >> 32) & 0x0FFFu) + 1u) / (magh + 1u);
        const uint32_t height = static_cast<uint32_t>((display >> 44) & 0x07FFu) + 1u;
        if (width < 64u || height < 64u || width > 640u || height > 512u)
            return false; // the CPU path's defaults and clamps
        if (psm != GS_PSM_CT32 && psm != GS_PSM_CT24 && psm != GS_PSM_CT16 && psm != GS_PSM_CT16S)
            return false;
        bool halfHeight = interlaced && frameMode;
        uint32_t readHeight = halfHeight ? height / 2u : height;
        RenderTarget *rt = nullptr;
        for (RenderTarget &candidate : targets)
            if (candidate.fbp == fbp && candidate.fbw == fbw && candidate.psm == psm)
                rt = &candidate;
        if (!rt || ox + width > rt->width || oy + readHeight > rt->height)
            return false;
        syncTarget(*rt, oy, oy + readHeight); // VRAM written since the last upload

        const unsigned i = presentNext;
        presentNext = (presentNext + 1u) % kPresentRing;
        if (!presentTex[i] || presentW[i] != width * scale || presentH[i] != height * scaleV)
        {
            if (!presentTex[i])
            {
                gl.GenTextures(1, &presentTex[i]);
                gl.GenFramebuffers(1, &presentFbo[i]);
            }
            gl.BindTexture(GL_TEXTURE_2D, presentTex[i]);
            // nearest at native size, as the CPU path's frame texture; filtered when upscaled
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, scale != 1u ? GL_LINEAR : GL_NEAREST);
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, scale != 1u ? GL_LINEAR : GL_NEAREST);
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, width * scale, height * scaleV, 0, GL_RGB, GL_UNSIGNED_BYTE, nullptr);
            currentTexture = 0;
            bindFbo(GL_FRAMEBUFFER, presentFbo[i]);
            gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, presentTex[i], 0);
            presentW[i] = width * scale;
            presentH[i] = height * scaleV;
        }
        bindFramebuffer(rt->tex, 0);
        bindFbo(GL_DRAW_FRAMEBUFFER, presentFbo[i]);
        shadow.valid = false; // PS2X_GPU_LEAN: the draws set their state again
        gl.Disable(GL_SCISSOR_TEST);
        // Interlaced FRAME mode fields (half height): PS2X_GS_DEINTERLACE=0 line-doubles the field (bob, as the CPU
        // path), 1 weaves it with the previous field of the other parity (full height, still images stable), 2
        // blends both. The previous field is a copy taken at its own presentation: the game may already be drawing
        // the next field into the other buffer when this one is presented. The top field is the one drawn without the
        // half-pixel OFY.
        static const int deinterlace = []
        {
            const char *env = std::getenv("PS2X_GS_DEINTERLACE");
            return env ? std::atoi(env) : 1;
        }();
        const GLint fieldW = static_cast<GLint>(width * scale), fieldH = static_cast<GLint>(readHeight * scaleY);
        const GLint srcX = static_cast<GLint>(ox * scale), srcY = static_cast<GLint>(oy * scaleY);
        // (a progressive field, scaleY = 2 scaleV, already has the full height: no weave)
        const bool weave = halfHeight && scaleY == scaleV && scale == scaleV && deinterlace != 0 && presentProgram != 0 && fieldValid &&
                           fieldHalfLine != rt->halfLine && fieldW0 == fieldW && fieldH0 == fieldH;
        if (weave)
        {
            bindFbo(GL_FRAMEBUFFER, presentFbo[i]);
            gl.Viewport(0, 0, static_cast<GLint>(width * scale), static_cast<GLint>(height * scaleV));
            gl.Disable(GL_BLEND);
            gl.Disable(GL_DEPTH_TEST);
            gl.ColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            gl.UseProgram(presentProgram);
            const bool currentTop = !rt->halfLine;
            gl.ActiveTexture(currentTop ? GL_TEXTURE0 : GL_TEXTURE1);
            gl.BindTexture(GL_TEXTURE_2D, rt->tex);
            gl.ActiveTexture(currentTop ? GL_TEXTURE1 : GL_TEXTURE0);
            gl.BindTexture(GL_TEXTURE_2D, fieldTex);
            gl.ActiveTexture(GL_TEXTURE0);
            currentTexture = 0;
            gl.Uniform2i(pu.topOrigin, currentTop ? srcX : 0, currentTop ? srcY : 0);
            gl.Uniform2i(pu.bottomOrigin, currentTop ? 0 : srcX, currentTop ? 0 : srcY);
            gl.Uniform1i(pu.scale, static_cast<GLint>(scale));
            gl.Uniform1i(pu.mode, deinterlace);
            gl.BindVertexArray(presentVao);
            gl.DrawArrays(GL_TRIANGLES, 0, 3);
            gl.BindVertexArray(vao);
            ++weaves;
        }
        else
        {
            bindFramebuffer(rt->tex, 0);
            bindFbo(GL_DRAW_FRAMEBUFFER, presentFbo[i]);
            gl.BlitFramebuffer(srcX, srcY, srcX + fieldW, srcY + fieldH, 0, 0, static_cast<GLint>(width * scale),
                               static_cast<GLint>(height * scaleV), GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }
        if (halfHeight && scaleY == scaleV && scale == scaleV && deinterlace != 0 && presentProgram != 0)
        {
            // this field, for the next presentation
            if (!fieldTex || fieldW0 != fieldW || fieldH0 != fieldH)
            {
                if (!fieldTex)
                {
                    gl.GenTextures(1, &fieldTex);
                    gl.GenFramebuffers(1, &fieldFbo);
                }
                gl.BindTexture(GL_TEXTURE_2D, fieldTex);
                gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, fieldW, fieldH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                currentTexture = 0;
                bindFbo(GL_FRAMEBUFFER, fieldFbo);
                gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fieldTex, 0);
                fieldW0 = fieldW;
                fieldH0 = fieldH;
            }
            bindFramebuffer(rt->tex, 0);
            bindFbo(GL_DRAW_FRAMEBUFFER, fieldFbo);
            gl.BlitFramebuffer(srcX, srcY, srcX + fieldW, srcY + fieldH, 0, 0, fieldW, fieldH, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            fieldValid = true;
            fieldHalfLine = rt->halfLine;
        }
        else
            fieldValid = false;
        bindFbo(GL_FRAMEBUFFER, 0);
        frame.gpuFence = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        gl.Flush(); // the fence must reach the GPU before another context waits for it
        frame.gpuTexture = presentTex[i];
        frame.width = width * scale;
        frame.height = height * scaleV;
        frame.displayFbp = fbp;
        frame.sourceFbp = fbp;
        ++gpuPresents;
        ++presentsTotal;
        return true;
    }

    PresentationFrame present(const GSPresentationRequest &request)
    {
        flushBatch(BrFrame);
        {
            PresentationFrame frame;
            if (presentOnGpu(request, frame))
                return frame;
        }
        armTextureCapture();
        dumpPresentation(request);
        // write back the targets the display circuits read
        const uint32_t fbps[3] = {static_cast<uint32_t>(request.dispfb1 & 0x1FFu), static_cast<uint32_t>(request.dispfb2 & 0x1FFu),
                                  request.hasPreferredSource ? request.preferredSource.fbp : 0xFFFFFFFFu};
        for (RenderTarget &rt : targets)
            for (uint32_t fbp : fbps)
                if (fbp != 0xFFFFFFFFu)
                {
                    uint32_t first, end;
                    pageRange(GSInternal::framePageBaseToBlock(fbp), rt.fbw, rt.psm, 512u, first, end);
                    if (rt.pageFirst < end && first < rt.pageEnd)
                    {
                        wbTag = "present (CPU path)";
                        writeBack(rt);
                    }
                }
        return cpu.Present(request);
    }
};

// ==================================================================== public interface

bool GSGpuBackend::Requested()
{
    const char *env = std::getenv("PS2X_GS_GPU"); // on by default, PS2X_GS_GPU=0 keeps the software rasterizer
    return !env || std::atoi(env) != 0;
}

void GSGpuBackend::PrepareContext()
{
    std::lock_guard<std::mutex> lock(g_contextMutex);
    if (contextReady())
        return;
#if BUZZ_GS_EGL
    // a GLES 3 context sharing raylib's (EGL, possibly created as GLES 2), on a small pbuffer: the worker only draws
    // into framebuffer objects
    const EGLDisplay display = eglGetCurrentDisplay();
    const EGLContext main = eglGetCurrentContext();
    if (display == EGL_NO_DISPLAY || main == EGL_NO_CONTEXT)
    {
        std::fprintf(stderr, "[gs-gpu] no current EGL context to share\n");
        return;
    }
    const EGLint configAttribs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint configs = 0;
    if (!eglChooseConfig(display, configAttribs, &config, 1, &configs) || configs < 1)
    {
        std::fprintf(stderr, "[gs-gpu] no GLES 3 pbuffer EGL config\n");
        return;
    }
    const EGLint contextAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    const EGLContext context = eglCreateContext(display, config, main, contextAttribs);
    const EGLint surfaceAttribs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    const EGLSurface surface = context != EGL_NO_CONTEXT ? eglCreatePbufferSurface(display, config, surfaceAttribs) : EGL_NO_SURFACE;
    if (context == EGL_NO_CONTEXT || surface == EGL_NO_SURFACE)
    {
        std::fprintf(stderr, "[gs-gpu] cannot create the shared EGL context (0x%x)\n", eglGetError());
        if (context != EGL_NO_CONTEXT)
            eglDestroyContext(display, context);
        return;
    }
    g_eglDisplay = display;
    g_eglSurface = surface;
    g_eglContext = context;
#else
    GLFWwindow *main = glfwGetCurrentContext();
    if (!main)
    {
        std::fprintf(stderr, "[gs-gpu] no current OpenGL context to share\n");
        return;
    }
    const char *es = std::getenv("PS2X_GL_ES");
    g_unshared = es && std::atoi(es) != 0;
    glfwDefaultWindowHints();
    glfwWindowHint(kGlfwVisible, 0);
    glfwWindowHint(kGlfwFocused, 0);
    glfwWindowHint(kGlfwFocusOnShow, 0);
    if (g_unshared)
    {
        glfwWindowHint(kGlfwClientApi, kGlfwOpenGlEsApi);
        glfwWindowHint(kGlfwCreationApi, kGlfwEglContextApi);
        glfwWindowHint(kGlfwContextMajor, 3);
        glfwWindowHint(kGlfwContextMinor, 0);
    }
    else
    {
        glfwWindowHint(kGlfwContextMajor, glfwGetWindowAttrib(main, kGlfwContextMajor));
        glfwWindowHint(kGlfwContextMinor, glfwGetWindowAttrib(main, kGlfwContextMinor));
        glfwWindowHint(kGlfwProfile, glfwGetWindowAttrib(main, kGlfwProfile));
        glfwWindowHint(kGlfwForwardCompat, glfwGetWindowAttrib(main, kGlfwForwardCompat));
    }
    g_shareWindow = glfwCreateWindow(16, 16, "gs", nullptr, g_unshared ? nullptr : main);
    glfwDefaultWindowHints();
    glfwMakeContextCurrent(main); // creating a window may change the current context
    if (!g_shareWindow)
        std::fprintf(stderr, g_unshared ? "[gs-gpu] cannot create the GLES 3 context (PS2X_GL_ES)\n"
                                         : "[gs-gpu] cannot create the shared OpenGL context\n");
#endif
    g_contextCv.notify_all();
}

GSGpuBackend::GSGpuBackend() : m(std::make_unique<Impl>()) {}
GSGpuBackend::~GSGpuBackend() = default;

void GSGpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    m->drain();
    m->vram = vram;
    m->vramSize = vramSize;
    m->cpu.SetRasterThreads(1u); // its rare draws are immediate: the GPU backend reads VRAM directly
    m->cpu.Initialize(vram, vramSize);
    if (m->lean)
        m->cpu.SetVramStamp(&Impl::pagesStamp, m.get());
    m->pageDirty.fill(1u);
}

void GSGpuBackend::Reset()
{
    m->call([this]
            {
                m->cpu.Reset();
                m->clutHashValid = false;
                m->vertices.clear();
                m->haveKey = false;
                for (auto &rt : m->targets)
                {
                    rt.gpuNewer = false;
                    rt.dirtyY0 = rt.height; rt.dirtyY1 = 0u;
                    rt.vramY0 = 0u; rt.vramY1 = rt.height;
                    m->upTag = "reset";
                    if (m->glReady) m->uploadTarget(rt,0u,rt.height);
                }
                m->texturesDirty = true; });
}

// buzz-native: GS frame capture (PS2X_GS_CAPTURE): the VRAM with every render target written back; loading it
// reuploads the existing targets from it, as Reset does
void GSGpuBackend::SaveState(std::vector<uint8_t> &out) const
{
    m->call([&]
            {
                if (m->glReady)
                    m->writeBackAll();
                m->cpu.SaveState(out); });
}

bool GSGpuBackend::LoadState(const uint8_t *data, size_t size)
{
    bool ok = false;
    m->call([&]
            {
                ok = m->cpu.LoadState(data, size);
                m->clutHashValid = false;
                m->vertices.clear();
                m->haveKey = false;
                for (auto &rt : m->targets)
                {
                    rt.gpuNewer = false;
                    rt.dirtyY0 = rt.height; rt.dirtyY1 = 0u;
                    rt.vramY0 = 0u; rt.vramY1 = rt.height;
                    m->upTag = "load";
                    if (m->glReady) m->uploadTarget(rt,0u,rt.height);
                }
                m->pageDirty.fill(1u);
                m->texturesDirty = true; });
    return ok;
}

void GSGpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    m->enqueueDraw(batch);
}

void GSGpuBackend::SubmitObject(const GSDrawState &state, const uint8_t *packet, uint32_t bytes)
{
    m->enqueueObject(state, packet, bytes);
}

void GSGpuBackend::SubmitTriangles(const GSDrawState &state, const GSVertex *vertices, uint32_t count)
{
    m->enqueueList(state, vertices, count);
}

void GSGpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    Impl::Command command;
    command.kind = Impl::Command::Kind::LoadClut;
    command.tex0 = tex0;
    command.texclut = texclut;
    m->enqueue(std::move(command));
}

void GSGpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    Impl::Command c;
    c.kind = Impl::Command::Kind::BeginTransfer;
    c.transfer = command;
    m->enqueue(std::move(c));
    if (command.direction == 1u) // local -> host: the data is read right after
        m->drain();
}

void GSGpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    Impl::Command command;
    command.kind = Impl::Command::Kind::Upload;
    command.data = m->takeSpare();
    command.data.assign(data, data + sizeBytes);
    m->enqueue(std::move(command));
}

void GSGpuBackend::RasterMarker(uint64_t value)
{
    Impl::Command command;
    command.kind = Impl::Command::Kind::RasterMarker;
    command.marker = value;
    m->enqueue(std::move(command));
}

void GSGpuBackend::Flush() {}
void GSGpuBackend::TextureFlush()
{
    Impl::Command command;
    command.kind = Impl::Command::Kind::TextureFlush;
    m->enqueue(std::move(command));
}
namespace
{
    bool mapUnsync() // vertex rings written by glMapBufferRange unsynchronised instead of glBufferSubData
    {
        static const bool on = []
        {
            const char *env = std::getenv("PS2X_GL_MAP_UNSYNC");
#if defined(__ANDROID__)
            return !env || std::atoi(env) != 0;
#else
            return env && std::atoi(env) != 0;
#endif
        }();
        return on;
    }
}

namespace buzz::glcount
{
    namespace
    {
        constexpr uint32_t kSlots = 256u;
        const char *g_names[kSlots] = {};
        std::atomic<uint64_t> g_calls[kSlots], g_ns[kSlots];
        std::atomic<uint32_t> g_used{0};
        std::mutex g_namesMutex;
    }
    bool enabled()
    {
        static const bool on = std::getenv("PS2X_GL_COUNT") && std::atoi(std::getenv("PS2X_GL_COUNT")) != 0;
        return on;
    }
    uint32_t slot(const char *name)
    {
        std::lock_guard<std::mutex> lock(g_namesMutex);
        const uint32_t used = g_used.load();
        for (uint32_t i = 0; i < used; ++i)
            if (std::strcmp(g_names[i], name) == 0)
                return i;
        if (used >= kSlots)
            return kSlots - 1u;
        g_names[used] = name;
        g_used.store(used + 1u);
        return used;
    }
    void add(uint32_t slot) { g_calls[slot].fetch_add(1, std::memory_order_relaxed); }
    bool timed()
    {
        static const bool on = std::getenv("PS2X_GL_COUNT") && std::atoi(std::getenv("PS2X_GL_COUNT")) >= 2;
        return on;
    }
    void addTime(uint32_t slot, uint64_t ns) { g_ns[slot].fetch_add(ns, std::memory_order_relaxed); }
    void report(double seconds)
    {
        if (!enabled() || seconds <= 0.0)
            return;
        std::vector<std::pair<uint64_t, uint32_t>> rows;
        uint64_t total = 0;
        for (uint32_t i = 0; i < g_used.load(); ++i)
            if (const uint64_t n = g_calls[i].exchange(0, std::memory_order_relaxed))
                rows.emplace_back(n, i), total += n;
        std::sort(rows.rbegin(), rows.rend());
        std::string out;
        for (size_t k = 0; k < rows.size() && k < 24u; ++k)
        {
            char cell[96];
            std::snprintf(cell, sizeof(cell), " %s=%.1f", g_names[rows[k].second], static_cast<double>(rows[k].first) / seconds);
            out += cell;
        }
        std::fprintf(stderr, "[gl-count] calls per s (%.0f):%s\n", static_cast<double>(total) / seconds, out.c_str());
        if (!timed())
            return;
        std::vector<std::pair<uint64_t, uint32_t>> times;
        uint64_t totalNs = 0;
        for (uint32_t i = 0; i < g_used.load(); ++i)
            if (const uint64_t ns = g_ns[i].exchange(0, std::memory_order_relaxed))
                times.emplace_back(ns, i), totalNs += ns;
        std::sort(times.rbegin(), times.rend());
        out.clear();
        for (size_t k = 0; k < times.size() && k < 16u; ++k)
        {
            char cell[96];
            std::snprintf(cell, sizeof(cell), " %s=%.2f", g_names[times[k].second], times[k].first / 1e7 / seconds);
            out += cell;
        }
        std::fprintf(stderr, "[gl-count] %% of the time in GL (%.1f):%s\n", totalNs / 1e7 / seconds, out.c_str());
    }
}

namespace
{
    // buzz-native: presentation that never blocks the window's thread for long (PS2X_PRESENT_ASYNC, on by default on
    // Android). The main loop also polls the input and the activity's lifecycle: waiting there for a GsGpu stuck in
    // the driver (Mali-G52 of the TCL TV) made Android kill the game (ANR). The present runs on the GsGpu as before;
    // the caller waits for it PS2X_PRESENT_WAIT_MS at most, and shows the previous frame again while it is late.
    bool presentAsync()
    {
        static const bool on = []
        {
            const char *env = std::getenv("PS2X_PRESENT_ASYNC");
#if defined(__ANDROID__)
            return !env || std::atoi(env) != 0;
#else
            return env && std::atoi(env) != 0;
#endif
        }();
        return on;
    }
    struct AsyncPresent
    {
        std::mutex mutex;
        bool done = false;
        PresentationFrame frame;
    };
    std::shared_ptr<AsyncPresent> g_inflightPresent;
    PresentationFrame g_lastPresent; // its fence was handed out already
    uint64_t g_latePresents = 0, g_presents = 0;
}

void GSGpuBackend::Sync(GSSyncReason reason)
{
    // the asynchronous present is queued after everything already submitted: no drain to wait for
    if (reason == GSSyncReason::Presentation && presentAsync())
        return;
    m->drain();
}

PresentationFrame GSGpuBackend::Present(const GSPresentationRequest &request)
{
    if (request.cpuPixels || !presentAsync())
    {
        PresentationFrame frame;
        m->call([&] { frame = m->glReady ? m->present(request) : m->cpu.Present(request); });
        return frame;
    }
    static const auto waitBudget = std::chrono::milliseconds([]
    {
        const char *env = std::getenv("PS2X_PRESENT_WAIT_MS");
        return env ? std::atoi(env) : 4;
    }());
    auto take = [](AsyncPresent &slot, PresentationFrame &out)
    {
        std::lock_guard<std::mutex> lock(slot.mutex);
        if (!slot.done)
            return false;
        out = std::move(slot.frame);
        return true;
    };
    PresentationFrame frame;
    bool fresh = false;
    if (g_inflightPresent && take(*g_inflightPresent, frame))
        g_inflightPresent.reset(), fresh = true;
    if (!g_inflightPresent && !fresh)
    {
        auto slot = std::make_shared<AsyncPresent>();
        g_inflightPresent = slot;
        Impl *impl = m.get();
        Impl::Command command;
        command.kind = Impl::Command::Kind::Call;
        command.fn = [impl, slot, request]
        {
            PresentationFrame result = impl->glReady ? impl->present(request) : impl->cpu.Present(request);
            std::lock_guard<std::mutex> lock(slot->mutex);
            slot->frame = std::move(result);
            slot->done = true;
        };
        m->enqueue(std::move(command));
        const auto deadline = std::chrono::steady_clock::now() + waitBudget;
        while (!take(*slot, frame))
        {
            if (std::chrono::steady_clock::now() >= deadline)
                break;
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        if (frame)
            g_inflightPresent.reset(), fresh = true;
    }
    ++g_presents;
    if (fresh)
    {
        g_lastPresent = frame;
        g_lastPresent.gpuFence = nullptr; // the caller takes this one
        g_lastPresent.pixels.clear();
        return frame;
    }
    if ((++g_latePresents & 1023u) == 1u)
        std::fprintf(stderr, "[gs-gpu] present late: previous frame shown again (%llu of %llu)\n",
                     (unsigned long long)g_latePresents, (unsigned long long)g_presents);
    return g_lastPresent;
}

bool GSGpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    bool result = false;
    m->call([&]
            {
                if (m->glReady)
                    m->writeBackAll();
                result = m->cpu.ClearFramebuffer(context, rgba);
                if (m->glReady)
                    m->vramChanged(0u, 512u); });
    return result;
}

uint32_t GSGpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    uint32_t result = 0;
    m->call([&] { result = m->cpu.ConsumeLocalToHostBytes(dst, maxBytes); });
    return result;
}

uint32_t GSGpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    uint32_t result = 0;
    m->call([&]
            {
                if (m->glReady)
                    m->writeBackAll();
                result = m->cpu.ReadVram(psm, base, bw, x, y); });
    return result;
}

void GSGpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    m->call([&]
            {
                if (m->glReady)
                    m->writeBackAll();
                m->cpu.WriteVram(psm, base, bw, x, y, value);
                if (m->glReady)
                    m->vramChanged(base / 32u, base / 32u + 1u); });
}

void GSGpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    m->call([&]
            {
                if (m->glReady)
                    m->writeBackAll();
                m->cpu.SnapshotVram(out); });
}

GSTransferSnapshot GSGpuBackend::GetTransferSnapshot() const
{
    GSTransferSnapshot result{};
    m->call([&] { result = m->cpu.GetTransferSnapshot(); });
    return result;
}

void GSGpuBackend::WriteBackAll()
{
    m->call([&]
            {
                if (m->glReady)
                {
                    m->writeBackAll();
                    gl.Finish();
                } });
}
