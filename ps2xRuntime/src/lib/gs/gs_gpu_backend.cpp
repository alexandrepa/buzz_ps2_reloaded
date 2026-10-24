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
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"

#include <GL/glcorearb.h>

#include <algorithm>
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
    extern std::atomic<uint64_t> g_gsBusyNs;
}

namespace
{
    constexpr int kGlfwVisible = 0x00020004, kGlfwFocused = 0x00020001, kGlfwFocusOnShow = 0x0002000C;
    constexpr int kGlfwContextMajor = 0x00022002, kGlfwContextMinor = 0x00022003, kGlfwForwardCompat = 0x00022006;
    constexpr int kGlfwProfile = 0x00022008;

    // ---- OpenGL entry points (loaded through GLFW, named without the gl prefix) ----
    struct GlApi
    {
#define BUZZ_GL_FUNCS(X)                                                                                          \
    X(PFNGLGETERRORPROC, GetError)                                                                                \
    X(PFNGLGENTEXTURESPROC, GenTextures)                                                                          \
    X(PFNGLDELETETEXTURESPROC, DeleteTextures)                                                                    \
    X(PFNGLBINDTEXTUREPROC, BindTexture)                                                                          \
    X(PFNGLTEXIMAGE2DPROC, TexImage2D)                                                                            \
    X(PFNGLTEXSUBIMAGE2DPROC, TexSubImage2D)                                                                      \
    X(PFNGLTEXPARAMETERIPROC, TexParameteri)                                                                      \
    X(PFNGLACTIVETEXTUREPROC, ActiveTexture)                                                                      \
    X(PFNGLPIXELSTOREIPROC, PixelStorei)                                                                          \
    X(PFNGLGENFRAMEBUFFERSPROC, GenFramebuffers)                                                                  \
    X(PFNGLDELETEFRAMEBUFFERSPROC, DeleteFramebuffers)                                                            \
    X(PFNGLBINDFRAMEBUFFERPROC, BindFramebuffer)                                                                  \
    X(PFNGLFRAMEBUFFERTEXTURE2DPROC, FramebufferTexture2D)                                                        \
    X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, CheckFramebufferStatus)                                                    \
    X(PFNGLGENBUFFERSPROC, GenBuffers)                                                                            \
    X(PFNGLBINDBUFFERPROC, BindBuffer)                                                                            \
    X(PFNGLBUFFERDATAPROC, BufferData)                                                                            \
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
    X(PFNGLBINDFRAGDATALOCATIONINDEXEDPROC, BindFragDataLocationIndexed)                                          \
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
    X(PFNGLDRAWBUFFERPROC, DrawBuffer)                                                                            \
    X(PFNGLFINISHPROC, Finish)                                                                                    \
    X(PFNGLFLUSHPROC, Flush)                                                                                      \
    X(PFNGLPROVOKINGVERTEXPROC, ProvokingVertex)                                                                  \
    X(PFNGLCLEARCOLORPROC, ClearColor)                                                                            \
    X(PFNGLCLEARPROC, Clear)                                                                                      \
    X(PFNGLFENCESYNCPROC, FenceSync)                                                                              \
    X(PFNGLCLIENTWAITSYNCPROC, ClientWaitSync)                                                                    \
    X(PFNGLDELETESYNCPROC, DeleteSync)
#define BUZZ_GL_DECLARE(type, name) type name = nullptr;
        BUZZ_GL_FUNCS(BUZZ_GL_DECLARE)
#undef BUZZ_GL_DECLARE
        bool load()
        {
            bool ok = true;
#define BUZZ_GL_LOAD(type, name)                                                                                  \
    name = reinterpret_cast<type>(glfwGetProcAddress("gl" #name));                                                \
    if (!name)                                                                                                    \
    {                                                                                                             \
        std::fprintf(stderr, "[gs-gpu] missing gl" #name "\n");                                                   \
        ok = false;                                                                                               \
    }
            BUZZ_GL_FUNCS(BUZZ_GL_LOAD)
#undef BUZZ_GL_LOAD
            return ok;
        }
    } gl;

    // the context shared with the window, created by PrepareContext on the main thread
    std::mutex g_contextMutex;
    std::condition_variable g_contextCv;
    GLFWwindow *g_shareWindow = nullptr;

    const char *kVertexShader = R"(#version 330 core
layout(location = 0) in vec3 aPos;   // x, y in render target pixels, z in [0, 1]
layout(location = 1) in vec4 aColor; // RGBA bytes, normalized
layout(location = 2) in vec3 aTex;   // S, T, Q (or texel U, V, 1)
layout(location = 3) in float aFog;  // fog byte, normalized
uniform vec2 uViewport;
noperspective out vec3 vTex;
noperspective out vec4 vColor;
noperspective out float vFog;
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

    const char *kFragmentShader = R"(#version 330 core
noperspective in vec3 vTex;
noperspective in vec4 vColor;
noperspective in float vFog;
flat in vec4 vFlat;
uniform sampler2D uTex;
uniform int uTme, uFst, uTfx, uTcc, uIip, uLinear, uFge, uFba, uPabe, uAtst, uAref, uAtPass;
uniform ivec2 uTexSize;  // 1 << tw, 1 << th: the space the wrap modes work in
uniform ivec2 uTexLimit; // size of the bound texture
uniform ivec4 uWrap;     // WMS, WMT
uniform ivec4 uRegion;   // MINU, MAXU, MINV, MAXV
uniform float uFix;      // FIX / 128 when the blend uses FIX, -1 for As
uniform vec3 uFogColor;
layout(location = 0, index = 0) out vec4 oColor;
layout(location = 0, index = 1) out vec4 oFactor;

int wrapc(int c, int size, int mode, int mn, int mx)
{
    if (mode == 0) return c & (size - 1);
    if (mode == 1) return clamp(c, 0, size - 1);
    if (mode == 2) return min(max(c, mn), mx);
    return (c & mn) | mx;
}
vec4 texel(int u, int v)
{
    u = wrapc(u, uTexSize.x, uWrap.x, uRegion.x, uRegion.y);
    v = wrapc(v, uTexSize.y, uWrap.y, uRegion.z, uRegion.w);
    return texelFetch(uTex, clamp(ivec2(u, v), ivec2(0), uTexLimit - 1), 0) * 255.0;
}
vec4 sampleTexture()
{
    vec2 uv = uFst != 0 ? vTex.xy : vTex.xy / abs(vTex.z) * vec2(uTexSize);
    if (uLinear == 0)
        return texel(int(uv.x), int(uv.y));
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
    float factor = uFix >= 0.0 ? uFix : o.a / 128.0;
    if (uPabe != 0 && o.a < 128.0)
        factor = 1.0;
    oFactor = vec4(0.0, 0.0, 0.0, factor);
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
            LoadClut,
            BeginTransfer,
            Upload,
            TextureFlush,
            Call // run fn on the worker (GL thread), then signal
        } kind = Kind::Draw;
        GSPrimitiveBatch batch{};
        GSTex0Reg tex0{};
        GSTexClutReg texclut{};
        GSTransferCommand transfer{};
        std::vector<uint8_t> data;
        std::function<void()> fn;
    };

    GSCpuBackend cpu; // VRAM, transfers, CLUT and the display circuit (synchronous)
    uint8_t *vram = nullptr;
    uint32_t vramSize = 0;

    std::thread worker;
    std::mutex queueMutex;
    std::condition_variable queueCv, idleCv;
    std::deque<Command> queue;
    bool busy = false, stop = false;

    // ---- worker state ----
    bool glReady = false;
    GLFWwindow *context = nullptr;
    GLuint program = 0, vao = 0, vbo = 0;
    struct Uniforms
    {
        GLint viewport, tex, tme, fst, tfx, tcc, iip, linear, fge, fba, pabe, atst, aref, atPass, texSize, texLimit, wrap,
            region, fix, fogColor;
    } u{};

    struct RenderTarget
    {
        uint32_t fbp = 0, fbw = 0;
        uint8_t psm = 0;
        GLuint tex = 0;
        uint32_t width = 0, height = 1024u, used = 0; // rows drawn so far (for write-backs and overlap tests)
        bool gpuNewer = false;                        // drawn since the last write-back
        bool vramNewer = false;                       // VRAM written since the last upload
        uint32_t pageFirst = 0, pageEnd = 0;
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
    };
    std::unordered_map<TextureKey, CachedTexture, TextureKeyHash> textures;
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
        uint32_t texName, texW, texH, limitW, limitH;
        uint32_t fogRgb, colclamp;
        bool operator==(const DrawKey &o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }
    };
    DrawKey key{};
    bool haveKey = false;
    std::vector<Vertex> vertices;
    GLuint currentTexture = 0;
    uint32_t currentLimitW = 1, currentLimitH = 1;

    std::atomic<uint64_t> drawCalls{0}, prims{0}, decodes{0}, writeBacks{0}, decodedTexels{0}, rtUploads{0}, missNew{0}, missGen{0};

    Impl()
    {
        worker = std::thread([this] { workerLoop(); });
    }
    ~Impl()
    {
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            stop = true;
        }
        queueCv.notify_all();
        if (worker.joinable())
            worker.join();
        if (std::getenv("PS2X_GS_GPU_STATS"))
            std::fprintf(stderr, "[gs-gpu] texture misses: new %llu, changed pages %llu, decodes %llu\n",
                         (unsigned long long)missNew.load(), (unsigned long long)missGen.load(), (unsigned long long)decodes.load());
    }

    // ---------------------------------------------------------------- producer side
    void enqueue(Command &&command)
    {
        std::unique_lock<std::mutex> lock(queueMutex);
        // backpressure: the producers must not run arbitrarily far ahead
        idleCv.wait(lock, [&] { return queue.size() < 50000u || stop; });
        queue.push_back(std::move(command));
        lock.unlock();
        queueCv.notify_one();
    }
    void drain()
    {
        std::unique_lock<std::mutex> lock(queueMutex);
        idleCv.wait(lock, [&] { return (queue.empty() && !busy) || stop; });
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
                while (!queue.empty() && work.size() < 4096u)
                {
                    work.push_back(std::move(queue.front()));
                    queue.pop_front();
                }
            }
            idleCv.notify_all(); // room in the queue
            if (!glReady && !initGl())
            {
                // no context (yet): keep the VRAM side right at least
                for (Command &command : work)
                    processWithoutGl(command);
                continue;
            }
            const auto start = std::chrono::steady_clock::now();
            for (Command &command : work)
                process(command);
            bool more;
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                more = !queue.empty();
            }
            if (!more)
            {
                flushBatch();
                gl.Flush();
            }
            static const bool s_stats = std::getenv("PS2X_GS_GPU_STATS") != nullptr;
            if (s_stats)
            {
                static auto s_last = std::chrono::steady_clock::now();
                static uint64_t s_busy = 0;
                s_busy += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
                const auto now = std::chrono::steady_clock::now();
                const double sec = std::chrono::duration<double>(now - s_last).count();
                if (sec >= 2.0)
                {
                    std::fprintf(stderr, "[gs-gpu] per s: prims=%.0f draws=%.0f decodes=%.0f decodedTexels=%.0f writebacks=%.0f rtUploads=%.0f textures=%zu busy=%.0f%%\n",
                                 prims.exchange(0) / sec, drawCalls.exchange(0) / sec, decodes.exchange(0) / sec,
                                 decodedTexels.exchange(0) / sec, writeBacks.exchange(0) / sec, rtUploads.exchange(0) / sec,
                                 textures.size(), 100.0 * s_busy / 1e9 / sec);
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
        case Command::Kind::LoadClut: cpu.LoadClut(command.tex0, command.texclut); break;
        case Command::Kind::BeginTransfer: cpu.BeginTransfer(command.transfer); break;
        case Command::Kind::Upload: cpu.UploadImage(command.data.data(), static_cast<uint32_t>(command.data.size())); break;
        case Command::Kind::Call: command.fn(); break;
        default: break;
        }
    }

    bool initGl()
    {
        {
            std::unique_lock<std::mutex> lock(g_contextMutex);
            if (!g_shareWindow)
                g_contextCv.wait_for(lock, std::chrono::milliseconds(50), [] { return g_shareWindow != nullptr; });
            if (!g_shareWindow)
                return false;
            context = g_shareWindow;
        }
        glfwMakeContextCurrent(context);
        if (!gl.load())
            return false;
        const auto compile = [](GLenum type, const char *source) -> GLuint
        {
            const GLuint shader = gl.CreateShader(type);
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
        gl.UseProgram(program);
#define BUZZ_UNIFORM(field, name) u.field = gl.GetUniformLocation(program, name);
        BUZZ_UNIFORM(viewport, "uViewport") BUZZ_UNIFORM(tex, "uTex") BUZZ_UNIFORM(tme, "uTme") BUZZ_UNIFORM(fst, "uFst")
        BUZZ_UNIFORM(tfx, "uTfx") BUZZ_UNIFORM(tcc, "uTcc") BUZZ_UNIFORM(iip, "uIip") BUZZ_UNIFORM(linear, "uLinear")
        BUZZ_UNIFORM(fge, "uFge") BUZZ_UNIFORM(fba, "uFba") BUZZ_UNIFORM(pabe, "uPabe") BUZZ_UNIFORM(atst, "uAtst")
        BUZZ_UNIFORM(aref, "uAref") BUZZ_UNIFORM(atPass, "uAtPass") BUZZ_UNIFORM(texSize, "uTexSize")
        BUZZ_UNIFORM(texLimit, "uTexLimit") BUZZ_UNIFORM(wrap, "uWrap") BUZZ_UNIFORM(region, "uRegion") BUZZ_UNIFORM(fix, "uFix")
        BUZZ_UNIFORM(fogColor, "uFogColor")
#undef BUZZ_UNIFORM
        gl.Uniform1i(u.tex, 0);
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
        gl.ProvokingVertex(GL_LAST_VERTEX_CONVENTION);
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
            draw(command.batch);
            break;
        case Command::Kind::LoadClut:
            cpu.LoadClut(command.tex0, command.texclut);
            texturesDirty = true;
            break;
        case Command::Kind::BeginTransfer:
            beginTransfer(command.transfer);
            break;
        case Command::Kind::Upload:
            upload(command.data);
            break;
        case Command::Kind::TextureFlush:
            break;
        case Command::Kind::Call:
            flushBatch();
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
        const uint32_t dir = command.trxpos.dir;
        if (dir == 0u) // host -> local: pages written by the coming uploads
        {
            pageRange(command.bitbltbuf.dbp, command.bitbltbuf.dbw, command.bitbltbuf.dpsm,
                      command.trxpos.dsay + command.trxreg.rrh, transferFirst, transferEnd);
            if (overlapsTargets(transferFirst, transferEnd))
            {
                flushBatch();
                writeBackOverlapping(transferFirst, transferEnd);
            }
            cpu.BeginTransfer(command);
            return;
        }
        // local -> host or local -> local: the CPU side reads VRAM now
        flushBatch();
        uint32_t sf, se;
        pageRange(command.bitbltbuf.sbp, command.bitbltbuf.sbw, command.bitbltbuf.spsm, command.trxpos.ssay + command.trxreg.rrh,
                  sf, se);
        writeBackOverlapping(sf, se);
        if (dir == 2u)
        {
            pageRange(command.bitbltbuf.dbp, command.bitbltbuf.dbw, command.bitbltbuf.dpsm,
                      command.trxpos.dsay + command.trxreg.rrh, transferFirst, transferEnd);
            writeBackOverlapping(transferFirst, transferEnd);
        }
        cpu.BeginTransfer(command);
        if (dir == 2u)
            vramChanged(transferFirst, transferEnd);
    }

    void upload(const std::vector<uint8_t> &data)
    {
        cpu.UploadImage(data.data(), static_cast<uint32_t>(data.size()));
        vramChanged(transferFirst, transferEnd);
    }

    // VRAM pages [first, end) may have new content: their hash is checked (and generation bumped) when a texture
    // reading them is next validated; render targets on them are refreshed from VRAM before their next GPU use
    void vramChanged(uint32_t first, uint32_t end)
    {
        for (uint32_t page = first; page < end && page < 512u; ++page)
            pageDirty[page] = 1u;
        texturesDirty = true;
        for (RenderTarget &rt : targets)
            if (rt.pageFirst < end && first < rt.pageEnd)
                rt.vramNewer = true;
    }
    void refreshPage(uint32_t page)
    {
        if (!pageDirty[page])
            return;
        pageDirty[page] = 0u;
        const uint64_t h = hashBytes(vram + page * 8192u, 8192u);
        if (h != pageHash[page])
        {
            pageHash[page] = h;
            ++pageGen[page];
        }
    }

    bool overlapsTargets(uint32_t first, uint32_t end) const
    {
        for (const RenderTarget &rt : targets)
            if (rt.pageFirst < end && first < rt.pageEnd)
                return true;
        return false;
    }

    void writeBack(RenderTarget &rt)
    {
        if (!rt.gpuNewer || rt.used == 0u)
            return;
        flushBatch();
        std::vector<uint32_t> pixels(static_cast<size_t>(rt.width) * rt.used);
        bindFramebuffer(rt.tex, 0);
        gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
        gl.ReadPixels(0, 0, rt.width, rt.used, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        cpu.WriteRect(rt.psm, GSInternal::framePageBaseToBlock(rt.fbp), rt.fbw, 0, 0, rt.width, rt.used, pixels.data());
        rt.gpuNewer = false;
        writeBacks.fetch_add(1u, std::memory_order_relaxed);
        // the write-back is VRAM content too (textures reading it are decoded again)
        for (uint32_t page = rt.pageFirst; page < rt.pageEnd; ++page)
            pageDirty[page] = 1u;
        texturesDirty = true;
    }

    void writeBackOverlapping(uint32_t first, uint32_t end)
    {
        for (RenderTarget &rt : targets)
            if (rt.pageFirst < end && first < rt.pageEnd)
                writeBack(rt);
    }

    void uploadTarget(RenderTarget &rt)
    {
        flushBatch();
        std::vector<uint32_t> pixels(static_cast<size_t>(rt.width) * rt.height);
        cpu.ReadRect(rt.psm, GSInternal::framePageBaseToBlock(rt.fbp), rt.fbw, 0, 0, rt.width, rt.height, pixels.data());
        rtUploads.fetch_add(1u, std::memory_order_relaxed);
        gl.BindTexture(GL_TEXTURE_2D, rt.tex);
        gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, rt.width, rt.height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        currentTexture = 0;
        rt.gpuNewer = false;
        rt.vramNewer = false;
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
        gl.GenTextures(1, &rt.tex);
        gl.BindTexture(GL_TEXTURE_2D, rt.tex);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, rt.width, rt.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        currentTexture = 0;
        pageRange(GSInternal::framePageBaseToBlock(fbp), rt.fbw, psm, 1u, rt.pageFirst, rt.pageEnd);
        targets.push_back(rt);
        uploadTarget(targets.back());
        return targets.back();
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
        std::vector<uint32_t> raw(static_cast<size_t>(d.width) * d.height);
        cpu.ReadRect(psm, GSInternal::framePageBaseToBlock(zbp), d.fbw, 0, 0, d.width, d.height, raw.data());
        std::vector<float> depth(raw.size());
        const double scale = 1.0 / static_cast<double>(zMax(psm));
        for (size_t i = 0; i < raw.size(); ++i)
            depth[i] = static_cast<float>(static_cast<double>(raw[i] & zMax(psm)) * scale);
        gl.GenTextures(1, &d.tex);
        gl.BindTexture(GL_TEXTURE_2D, d.tex);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, d.width, d.height, 0, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
        currentTexture = 0;
        depths.push_back(d);
        return depths.back();
    }

    void bindFramebuffer(GLuint color, GLuint depth)
    {
        const uint64_t id = (static_cast<uint64_t>(color) << 32) | depth;
        auto found = framebuffers.find(id);
        GLuint fbo;
        if (found == framebuffers.end())
        {
            gl.GenFramebuffers(1, &fbo);
            gl.BindFramebuffer(GL_FRAMEBUFFER, fbo);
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
            gl.BindFramebuffer(GL_FRAMEBUFFER, fbo);
        }
    }

    // ---------------------------------------------------------------- textures
    // texture for the draw's TEX0: a render target sampled in place, or a decoded (cached) copy of VRAM
    GLuint resolveTexture(const GSDrawState &state, uint32_t &limitW, uint32_t &limitH)
    {
        const GSTex0Reg &tex = state.context.tex0;
        const uint32_t tw = std::min<uint32_t>(tex.tw, 10u), th = std::min<uint32_t>(tex.th, 10u);
        uint32_t first, end;
        pageRange(tex.tbp0, tex.tbw, tex.psm, 1u << th, first, end);
        for (RenderTarget &rt : targets)
        {
            if (!(rt.pageFirst < end && first < rt.pageEnd))
                continue;
            if (tex.psm == rt.psm && (tex.tbp0 & 31u) == 0u && tex.tbp0 / 32u == rt.fbp && tex.tbw == rt.fbw)
            {
                if (rt.vramNewer)
                    uploadTarget(rt);
                limitW = rt.width;
                limitH = rt.height;
                return rt.tex;
            }
            writeBack(rt); // reinterpreted: decode it from VRAM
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
            k.clutHash = hashBytes(reinterpret_cast<const uint8_t *>(clut), 1024u) ^ (four ? 1u : 0u) ^ (clut16 ? 2u : 0u);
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
        CachedTexture &entry = textures[k];
        const bool valid = entry.tex != 0;
        if (!valid)
            missNew.fetch_add(1u, std::memory_order_relaxed);
        entry.lastUse = ++useCounter;
        limitW = 1u << tw;
        limitH = 1u << th;
        if (valid)
            return entry.tex;
        decodeBuffer.resize(static_cast<size_t>(limitW) * limitH);
        cpu.DecodeTexture(state, decodeBuffer.data());
        decodes.fetch_add(1u, std::memory_order_relaxed);
        decodedTexels.fetch_add(static_cast<uint64_t>(limitW) * limitH, std::memory_order_relaxed);
        if (!entry.tex)
        {
            gl.GenTextures(1, &entry.tex);
            gl.BindTexture(GL_TEXTURE_2D, entry.tex);
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, limitW, limitH, 0, GL_RGBA, GL_UNSIGNED_BYTE, decodeBuffer.data());
        }
        else
        {
            gl.BindTexture(GL_TEXTURE_2D, entry.tex);
            gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, limitW, limitH, GL_RGBA, GL_UNSIGNED_BYTE, decodeBuffer.data());
        }
        currentTexture = 0;
        if (textures.size() > 4096u)
            evictTextures();
        return entry.tex;
    }

    void evictTextures()
    {
        std::vector<std::pair<uint64_t, TextureKey>> byAge;
        for (const auto &[k, e] : textures)
            byAge.emplace_back(e.lastUse, k);
        std::sort(byAge.begin(), byAge.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        for (size_t i = 0; i < byAge.size() / 2u; ++i)
        {
            auto found = textures.find(byAge[i].second);
            if (found->second.tex)
                gl.DeleteTextures(1, &found->second.tex);
            textures.erase(found);
        }
    }

    // ---------------------------------------------------------------- drawing
    void draw(const GSPrimitiveBatch &batch)
    {
        const GSDrawState &state = batch.state;
        const GSContext &ctx = state.context;
        const GSPrimType type = state.prim.type;
        const bool sprite = type == GS_PRIM_SPRITE;
        if (!sprite && batch.vertexCount < 3u)
        {
            unsupported(0);
            return;
        }
        if (((ctx.test >> 14) & 1u) != 0u)
            unsupported(1);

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
            if (texturesDirty || !haveKey || !key.tme || std::memcmp(&lastTex0, &ctx.tex0, sizeof(lastTex0)) != 0 ||
                std::memcmp(&lastTexa, &state.texa, sizeof(lastTexa)) != 0)
            {
                lastTexName = resolveTexture(state, lastLimitW, lastLimitH);
                lastTex0 = ctx.tex0;
                lastTexa = state.texa;
                texturesDirty = false;
            }
            k.texName = lastTexName;
            k.limitW = lastLimitW;
            k.limitH = lastLimitH;
            k.texW = 1u << std::min<uint32_t>(ctx.tex0.tw, 10u);
            k.texH = 1u << std::min<uint32_t>(ctx.tex0.th, 10u);
            k.clamp = ctx.clamp;
            k.linear = state.linearFilter ? 1u : 0u;
            k.tfx = ctx.tex0.tfx;
            k.tcc = ctx.tex0.tcc;
        }
        if (!haveKey || !(k == key))
        {
            flushBatch();
            key = k;
            haveKey = true;
        }

        // frame and depth targets (created on first use, from VRAM)
        RenderTarget &rt = target(k.fbp, k.fbw, static_cast<uint8_t>(k.fpsm));
        if (rt.vramNewer)
            uploadTarget(rt); // flushes the batch first
        rt.gpuNewer = true;

        const int ofx = ctx.xyoffset.ofx >> 4, ofy = ctx.xyoffset.ofy >> 4;
        // rows the primitive can touch (bottom vertex, clipped by the scissor): the target's extent in VRAM
        {
            float maxY = 0.0f;
            for (int i = 0; i < (sprite ? 2 : 3); ++i)
                maxY = std::max(maxY, batch.vertices[i].y - static_cast<float>(ofy));
            const uint32_t rows = std::min<uint32_t>(
                std::min<uint32_t>(static_cast<uint32_t>(std::max(0.0f, maxY)) + 1u, static_cast<uint32_t>(k.sy1) + 1u), rt.height);
            if (rows > rt.used)
            {
                rt.used = rows;
                pageRange(GSInternal::framePageBaseToBlock(rt.fbp), rt.fbw, rt.psm, rt.used, rt.pageFirst, rt.pageEnd);
            }
        }
        const double zscale = 1.0 / static_cast<double>(zMax(static_cast<uint8_t>(k.zpsm)));
        const auto depthOf = [&](double z) -> float
        { return static_cast<float>(std::min(std::max(z, 0.0), static_cast<double>(zMax(static_cast<uint8_t>(k.zpsm)))) * zscale); };
        prims.fetch_add(1u, std::memory_order_relaxed);
        if (!sprite)
        {
            for (int i = 0; i < 3; ++i)
            {
                const GSVertex &v = batch.vertices[i];
                Vertex out;
                out.x = v.x - static_cast<float>(ofx);
                out.y = v.y - static_cast<float>(ofy);
                out.z = depthOf(v.z);
                out.r = v.r;
                out.g = v.g;
                out.b = v.b;
                out.a = v.a;
                if (k.fst)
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
                vertices.push_back(out);
            }
            return;
        }

        // sprite: the rectangle GSCpuBackend::DrawSprite fills, texture coordinates from its left/top to right/bottom
        const GSVertex &v0 = batch.vertices[0], &v1 = batch.vertices[1];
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
                const float q0 = std::fabs(v0.q) < 1e-30f ? 1e-30f : std::fabs(v0.q);
                const float q1 = std::fabs(v1.q) < 1e-30f ? 1e-30f : std::fabs(v1.q);
                u0 = v0.s / q0;
                vv0 = v0.t / q0;
                u1 = v1.s / q1;
                vv1 = v1.t / q1;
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
        vertices.insert(vertices.end(), {a, b, c, b, d, c});
    }

    GSTex0Reg lastTex0{};
    GSTexaReg lastTexa{};
    GLuint lastTexName = 0;
    uint32_t lastLimitW = 1, lastLimitH = 1;

    // GS blend (A - B) * C + D onto dual-source blending; false when not expressible
    bool setBlend(const DrawKey &k)
    {
        if (!k.abe)
        {
            gl.Disable(GL_BLEND);
            return true;
        }
        const uint32_t A = k.alpha & 3u, B = (k.alpha >> 2) & 3u, C = (k.alpha >> 4) & 3u, D = (k.alpha >> 6) & 3u;
        if (C == 1u)
            unsupported(6);
        // 0 = Cs, 1 = Cd, 2 = 0
        GLenum src = GL_ONE, dst = GL_ZERO, eq = GL_FUNC_ADD;
        const GLenum X = GL_SRC1_ALPHA, IX = GL_ONE_MINUS_SRC1_ALPHA;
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
        gl.Enable(GL_BLEND);
        gl.BlendFuncSeparate(src, dst, GL_ONE, GL_ZERO);
        gl.BlendEquationSeparate(eq, GL_FUNC_ADD);
        return true;
    }

    void flushBatch()
    {
        if (vertices.empty() || !haveKey)
            return;
        const DrawKey &k = key;
        RenderTarget &rt = target(k.fbp, k.fbw, static_cast<uint8_t>(k.fpsm));
        DepthTarget &dt = depthTarget(k.zbp, k.fbw, static_cast<uint8_t>(k.zpsm));
        dt.gpuNewer = dt.gpuNewer || !k.zmask;
        if (rt.psm != GS_PSM_CT32 && rt.psm != GS_PSM_CT24)
            unsupported(4);
        if (!k.colclamp)
            unsupported(5);
        bindFramebuffer(rt.tex, dt.tex);
        gl.Viewport(0, 0, rt.width, rt.height);
        gl.Enable(GL_SCISSOR_TEST);
        gl.Scissor(k.sx0, k.sy0, std::max(0, static_cast<int>(k.sx1) - static_cast<int>(k.sx0) + 1),
                   std::max(0, static_cast<int>(k.sy1) - static_cast<int>(k.sy0) + 1));
        gl.UseProgram(program);
        gl.Uniform2f(u.viewport, static_cast<float>(rt.width), static_cast<float>(rt.height));
        gl.Uniform1i(u.tme, k.tme);
        gl.Uniform1i(u.fst, k.fst);
        gl.Uniform1i(u.iip, k.iip);
        gl.Uniform1i(u.fge, k.fge);
        gl.Uniform1i(u.fba, k.fba);
        gl.Uniform1i(u.pabe, k.pabe);
        gl.Uniform3f(u.fogColor, static_cast<float>(k.fogRgb & 0xFF), static_cast<float>((k.fogRgb >> 8) & 0xFF),
                     static_cast<float>((k.fogRgb >> 16) & 0xFF));
        if (k.tme)
        {
            gl.ActiveTexture(GL_TEXTURE0);
            gl.BindTexture(GL_TEXTURE_2D, k.texName);
            gl.Uniform1i(u.tfx, k.tfx);
            gl.Uniform1i(u.tcc, k.tcc);
            gl.Uniform1i(u.linear, k.linear);
            gl.Uniform2i(u.texSize, k.texW, k.texH);
            gl.Uniform2i(u.texLimit, k.limitW, k.limitH);
            gl.Uniform4i(u.wrap, static_cast<int>(k.clamp & 3u), static_cast<int>((k.clamp >> 2) & 3u), 0, 0);
            gl.Uniform4i(u.region, static_cast<int>((k.clamp >> 4) & 0x3FFu), static_cast<int>((k.clamp >> 14) & 0x3FFu),
                         static_cast<int>((k.clamp >> 24) & 0x3FFu), static_cast<int>((k.clamp >> 34) & 0x3FFu));
        }
        const uint32_t C = (k.alpha >> 4) & 3u;
        gl.Uniform1f(u.fix, k.abe && C == 2u ? static_cast<float>((k.alpha >> 32) & 0xFFu) / 128.0f : -1.0f);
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
        gl.Enable(GL_DEPTH_TEST);
        gl.DepthFunc(ztst == 0u ? GL_NEVER : ztst == 1u ? GL_ALWAYS : ztst == 2u ? GL_GEQUAL : GL_GREATER);
        const bool zwrite = !k.zmask;

        gl.BindBuffer(GL_ARRAY_BUFFER, vbo);
        gl.BufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vertices.size() * sizeof(Vertex)), vertices.data(), GL_STREAM_DRAW);
        gl.BindVertexArray(vao);

        const bool ate = (k.test & 1u) != 0u;
        const int atst = ate ? static_cast<int>((k.test >> 1) & 7u) : 1;
        gl.Uniform1i(u.atst, atst);
        gl.Uniform1i(u.aref, static_cast<int>((k.test >> 4) & 0xFFu));
        const uint32_t afail = static_cast<uint32_t>((k.test >> 12) & 3u);
        const GLsizei count = static_cast<GLsizei>(vertices.size());
        const auto pass = [&](int atPass, GLboolean r, GLboolean g, GLboolean b, GLboolean a, bool depth)
        {
            gl.Uniform1i(u.atPass, atPass);
            gl.ColorMask(r, g, b, a);
            gl.DepthMask(depth ? GL_TRUE : GL_FALSE);
            gl.DrawArrays(GL_TRIANGLES, 0, count);
            drawCalls.fetch_add(1u, std::memory_order_relaxed);
        };
        if (!ate || atst == 1)
            pass(0, wr, wg, wb, wa, zwrite);
        else
        {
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
        watch(k, rt, count);
        vertices.clear();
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
    void writeBackAll()
    {
        flushBatch();
        for (RenderTarget &rt : targets)
            writeBack(rt);
        for (DepthTarget &d : depths)
        {
            if (!d.gpuNewer)
                continue;
            d.used = 1024u;
            std::vector<float> depth(static_cast<size_t>(d.width) * d.used);
            bindFramebuffer(target(d.zbp, d.fbw, GS_PSM_CT32).tex, d.tex); // any colour attachment will do
            gl.ReadPixels(0, 0, d.width, d.used, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
            std::vector<uint32_t> raw(depth.size());
            const double zmax = static_cast<double>(zMax(d.psm));
            for (size_t i = 0; i < depth.size(); ++i)
                raw[i] = static_cast<uint32_t>(static_cast<double>(depth[i]) * zmax + 0.5);
            cpu.WriteRect(d.psm, GSInternal::framePageBaseToBlock(d.zbp), d.fbw, 0, 0, d.width, d.used, raw.data());
            d.gpuNewer = false;
        }
    }

    PresentationFrame present(const GSPresentationRequest &request)
    {
        flushBatch();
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
                        writeBack(rt);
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
    if (g_shareWindow)
        return;
    GLFWwindow *main = glfwGetCurrentContext();
    if (!main)
    {
        std::fprintf(stderr, "[gs-gpu] no current OpenGL context to share\n");
        return;
    }
    glfwDefaultWindowHints();
    glfwWindowHint(kGlfwVisible, 0);
    glfwWindowHint(kGlfwFocused, 0);
    glfwWindowHint(kGlfwFocusOnShow, 0);
    glfwWindowHint(kGlfwContextMajor, glfwGetWindowAttrib(main, kGlfwContextMajor));
    glfwWindowHint(kGlfwContextMinor, glfwGetWindowAttrib(main, kGlfwContextMinor));
    glfwWindowHint(kGlfwProfile, glfwGetWindowAttrib(main, kGlfwProfile));
    glfwWindowHint(kGlfwForwardCompat, glfwGetWindowAttrib(main, kGlfwForwardCompat));
    g_shareWindow = glfwCreateWindow(16, 16, "gs", nullptr, main);
    glfwDefaultWindowHints();
    glfwMakeContextCurrent(main); // creating a window may change the current context
    if (!g_shareWindow)
        std::fprintf(stderr, "[gs-gpu] cannot create the shared OpenGL context\n");
    g_contextCv.notify_all();
}

GSGpuBackend::GSGpuBackend() : m(std::make_unique<Impl>()) {}
GSGpuBackend::~GSGpuBackend() = default;

void GSGpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    m->drain();
    m->vram = vram;
    m->vramSize = vramSize;
    m->cpu.Initialize(vram, vramSize);
    m->pageDirty.fill(1u);
}

void GSGpuBackend::Reset()
{
    m->call([this]
            {
                m->cpu.Reset();
                m->vertices.clear();
                m->haveKey = false;
                for (auto &rt : m->targets)
                    if (m->glReady) m->uploadTarget(rt);
                m->texturesDirty = true; });
}

void GSGpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    Impl::Command command;
    command.kind = Impl::Command::Kind::Draw;
    command.batch = batch;
    m->enqueue(std::move(command));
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
    if (command.trxpos.dir == 1u) // local -> host: the data is read right after
        m->drain();
}

void GSGpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    Impl::Command command;
    command.kind = Impl::Command::Kind::Upload;
    command.data.assign(data, data + sizeBytes);
    m->enqueue(std::move(command));
}

void GSGpuBackend::Flush() {}
void GSGpuBackend::TextureFlush()
{
    Impl::Command command;
    command.kind = Impl::Command::Kind::TextureFlush;
    m->enqueue(std::move(command));
}
void GSGpuBackend::Sync(GSSyncReason) { m->drain(); }

PresentationFrame GSGpuBackend::Present(const GSPresentationRequest &request)
{
    PresentationFrame frame;
    m->call([&] { frame = m->glReady ? m->present(request) : m->cpu.Present(request); });
    return frame;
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
