#include <sys/un.h>
#include <sys/socket.h>
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/ps2_platform.h"
#include <pthread.h>
#include <sched.h>
#include "ps2_runtime.h"
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "rw/rw_trace.h"
#include "rw/rw_hooks.h"
#include "rw/rw_textures.h"
#include "rw/rw_raster.h"
#include "rw/rw_cpu.h"
#include "rw/rw_wait.h"
#include "game_profile.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/ee_scheduler.h"
#include "ps2_r2.h"
#include <cerrno>
#include <time.h>
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "Kernel/Syscalls/System.h"
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "ps2_audio_stream.h"
#include "ps2x/iop/iop_subsystem.h"

#include <iostream>
#include <stdexcept>
#include <fstream>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <chrono>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <unordered_map>
#include <sstream>
#include <mutex>
#include <condition_variable>
#include <cmath>

namespace ps2_stubs
{
    void resetSifState();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = FB_WIDTH * 3 / 4;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    constexpr uint32_t kGuestHeapHardLimit = 0x01F00000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    thread_local DispatchHistory g_dispatchHistory;

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}


// buzz-native: the final presentation of the GS frame to the window.
//   PS2X_PRESENT_FILTER  0: raylib's bilinear quad (no mipmaps; the historical path), 1: a bicubic resampler with an
//                        anti-ringing clamp when enlarging (5 bilinear taps, the corners left out), a 4-tap footprint
//                        filter when reducing (see kResample); 2: the same with the full 9-tap bicubic
//   PS2X_PRESENT_SHARP   0 to 1: the bicubic's sharpness, C = 0.5 (Catmull-Rom) to 1.0; one pass either way (an
//                        RCAS pass at the output size cost 3 ms of GPU per image in 4K and amplified polygon seams)
//   PS2X_PRESENT_AA      1: a post-process anti-aliasing pass (FXAA, the compact form of FXAA 3.11's console path) on the
//                        GS frame at its own size, before the resampler: softens the stair-steps of 3D edges that the
//                        GS rasterizer leaves at the internal resolution (no MSAA there)
//   PS2X_PRESENT_SIZE    WxH: compose the frame offscreen at that size (e.g. 3840x2160, the 4K television) and show
//                        it scaled in the window; with the `pshot` command of the control socket, to look at the image
//                        a larger screen would get
// `pshot <path>` (PS2X_CONTROL) saves the composed frame (the window's, or PS2X_PRESENT_SIZE's) as PPM; `pfilter F S [A]`
// changes the filter, the sharpening and the anti-aliasing while the game runs (comparisons on the same scene).

namespace buzz { void phoneOverlay(float w, float h); void phoneStart(); } // phone/phone_server.cpp
namespace buzz_present
{
    struct Settings
    {
        int filter = 0;
        float sharp = 0.0f;
        int aa = 0;
        int sizeW = 0, sizeH = 0;
    };
    Settings &settings()
    {
        static Settings s = []
        {
            Settings r;
            if (const char *e = std::getenv("PS2X_PRESENT_FILTER"))
                r.filter = std::atoi(e);
            if (const char *e = std::getenv("PS2X_PRESENT_SHARP"))
                r.sharp = std::min(1.0f, std::max(0.0f, static_cast<float>(std::atof(e))));
            if (const char *e = std::getenv("PS2X_PRESENT_AA"))
                r.aa = std::atoi(e);
            if (const char *e = std::getenv("PS2X_PRESENT_SIZE"))
                if (std::sscanf(e, "%dx%d", &r.sizeW, &r.sizeH) != 2 || r.sizeW < 64 || r.sizeH < 64 || r.sizeW > 8192 || r.sizeH > 8192)
                    r.sizeW = r.sizeH = 0;
            return r;
        }();
        return s;
    }

    std::mutex g_shotMutex;
    std::atomic<int> g_setFilter{-1};
    std::atomic<float> g_setSharp{-1.0f};
    std::atomic<int> g_setAa{-1};
    std::condition_variable g_shotCv;
    std::string g_shotPath;
    bool g_shotPending = false;
    std::string g_shotReply;

    // control socket thread: wait (at most 5 s) for the presentation loop to save the next composed frame
    std::string requestShot(const std::string &path)
    {
        std::unique_lock<std::mutex> lock(g_shotMutex);
        g_shotPath = path;
        g_shotReply.clear();
        g_shotPending = true;
        if (!g_shotCv.wait_for(lock, std::chrono::seconds(5), [] { return !g_shotPending; }))
        {
            g_shotPending = false;
            return "none";
        }
        return g_shotReply;
    }

#if defined(__ANDROID__)
    constexpr const char *kHeader = "#version 300 es\nprecision highp float;\nprecision highp int;\n";
#else
    constexpr const char *kHeader = "#version 330\n";
#endif
    // Upscaling: Catmull-Rom family (B = 0, C from PS2X_PRESENT_SHARP) in 9 bilinear taps (the two middle weights of
    // each axis merged into one filtered fetch; 5 without the corners, PS2X_PRESENT_FILTER=1), then clamped to the 2 x 2 texels around the point, as FSR 1's EASU
    // does: the steeper kernel cannot ring past its neighbours. Reducing (the 2560 x 1792 frame on a 1080-line
    // screen): 4 bilinear taps spread over the output pixel's footprint, instead of one that skips source rows.
    constexpr const char *kResample = R"(
in vec2 fragTexCoord;
in vec4 fragColor;
out vec4 finalColor;
uniform sampler2D texture0; // bilinear
uniform vec2 dstSize;
uniform float cubicC;
uniform int taps9;
vec2 k(vec2 x) // Keys cubic, a = -C
{
    float a = -cubicC;
    x = abs(x);
    vec2 n = ((a + 2.0) * x - (a + 3.0)) * x * x + 1.0;
    vec2 f = ((a * x - 5.0 * a) * x + 8.0 * a) * x - 4.0 * a;
    return mix(f, n, step(x, vec2(1.0)));
}
vec3 at(vec2 uv) { return texture(texture0, uv).rgb; }
void main()
{
    vec2 size = vec2(textureSize(texture0, 0));
    vec2 ratio = size / dstSize;
    vec2 uv = fragTexCoord;
    if (max(ratio.x, ratio.y) > 1.0)
    {
        vec2 o = 0.25 * max(ratio, vec2(1.0)) / size;
        finalColor = vec4(0.25 * (at(uv - o) + at(uv + o) + at(uv + vec2(o.x, -o.y)) + at(uv + vec2(-o.x, o.y))), 1.0);
        return;
    }
    vec2 pos = uv * size;
    vec2 t1 = floor(pos - 0.5) + 0.5; // the top-left texel centre of the 2 x 2 around pos
    vec2 f = pos - t1;
    vec2 w0 = k(1.0 + f), w1 = k(f), w2 = k(1.0 - f), w3 = k(2.0 - f);
    vec2 w12 = w1 + w2;
    vec2 p0 = (t1 - 1.0) / size, p3 = (t1 + 2.0) / size, p12 = (t1 + w2 / w12) / size;
    vec3 c;
    if (taps9 != 0)
    {
        c = (at(vec2(p0.x, p0.y)) * w0.x + at(vec2(p12.x, p0.y)) * w12.x + at(vec2(p3.x, p0.y)) * w3.x) * w0.y
          + (at(vec2(p0.x, p12.y)) * w0.x + at(vec2(p12.x, p12.y)) * w12.x + at(vec2(p3.x, p12.y)) * w3.x) * w12.y
          + (at(vec2(p0.x, p3.y)) * w0.x + at(vec2(p12.x, p3.y)) * w12.x + at(vec2(p3.x, p3.y)) * w3.x) * w3.y;
        c /= (w0.x + w12.x + w3.x) * (w0.y + w12.y + w3.y);
    }
    else // the four corners left out (their weights are products of two outer lobes, the smallest)
    {
        float wc = w12.x * w12.y, wl = w0.x * w12.y, wr = w3.x * w12.y, wt = w12.x * w0.y, wb = w12.x * w3.y;
        c = (at(p12) * wc + at(vec2(p0.x, p12.y)) * wl + at(vec2(p3.x, p12.y)) * wr + at(vec2(p12.x, p0.y)) * wt
             + at(vec2(p12.x, p3.y)) * wb) / (wc + wl + wr + wt + wb);
    }
    ivec2 b = clamp(ivec2(t1 - 0.5), ivec2(0), ivec2(size) - 2);
    vec3 a0 = texelFetch(texture0, b, 0).rgb, a1 = texelFetch(texture0, b + ivec2(1, 0), 0).rgb;
    vec3 a2 = texelFetch(texture0, b + ivec2(0, 1), 0).rgb, a3 = texelFetch(texture0, b + ivec2(1, 1), 0).rgb;
    finalColor = vec4(clamp(c, min(min(a0, a1), min(a2, a3)), max(max(a0, a1), max(a2, a3))), 1.0);
}
)";

    constexpr const char *kFxaa = R"(
in vec2 fragTexCoord;
in vec4 fragColor;
out vec4 finalColor;
uniform sampler2D texture0; // bilinear
uniform vec2 texelSize;
float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
vec3 at(vec2 uv) { return texture(texture0, uv).rgb; }
void main()
{
    vec2 uv = fragTexCoord;
    vec3 m = at(uv);
    float lNW = luma(at(uv + vec2(-1.0, -1.0) * texelSize)), lNE = luma(at(uv + vec2(1.0, -1.0) * texelSize));
    float lSW = luma(at(uv + vec2(-1.0, 1.0) * texelSize)), lSE = luma(at(uv + vec2(1.0, 1.0) * texelSize));
    float lM = luma(m);
    float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE))), lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));
    if (lMax - lMin < max(0.0312, lMax * 0.125)) // no edge: the pixel unchanged
    {
        finalColor = vec4(m, 1.0);
        return;
    }
    // the edge's direction from the diagonal gradients; a blend along it, at most 8 texels long
    vec2 dir = vec2(-((lNW + lNE) - (lSW + lSE)), (lNW + lSW) - (lNE + lSE));
    float reduce = max((lNW + lNE + lSW + lSE) * (0.25 * 0.125), 1.0 / 128.0);
    dir = clamp(dir / (min(abs(dir.x), abs(dir.y)) + reduce), vec2(-8.0), vec2(8.0)) * texelSize;
    vec3 a = 0.5 * (at(uv + dir * (1.0 / 3.0 - 0.5)) + at(uv + dir * (2.0 / 3.0 - 0.5)));
    vec3 b = a * 0.5 + 0.25 * (at(uv - dir * 0.5) + at(uv + dir * 0.5));
    float lB = luma(b);
    finalColor = vec4((lB < lMin || lB > lMax) ? a : b, 1.0);
}
)";

    struct State
    {
        bool ready = false, ok = false;
        Shader resample{};
        Shader fxaa{};
        int dstSizeLoc = -1, cubicLoc = -1, tapsLoc = -1, fxaaLoc = -1;
        RenderTexture2D smoothed{}, composed{};
    };
    State &state()
    {
        static State s;
        if (!s.ready)
        {
            s.ready = true;
            s.resample = LoadShaderFromMemory(nullptr, (std::string(kHeader) + kResample).c_str());
            // (a shader that does not compile is replaced by raylib's default one, without these uniforms)
            s.dstSizeLoc = GetShaderLocation(s.resample, "dstSize");
            s.cubicLoc = GetShaderLocation(s.resample, "cubicC");
            s.tapsLoc = GetShaderLocation(s.resample, "taps9");
            s.fxaa = LoadShaderFromMemory(nullptr, (std::string(kHeader) + kFxaa).c_str());
            s.fxaaLoc = GetShaderLocation(s.fxaa, "texelSize");
            s.ok = s.dstSizeLoc >= 0 && s.cubicLoc >= 0 && s.tapsLoc >= 0 && s.fxaaLoc >= 0;
            if (!s.ok)
                std::fprintf(stderr, "[present] filter shaders failed: bilinear presentation\n");
        }
        return s;
    }

    void fitTarget(RenderTexture2D &rt, int w, int h)
    {
        if (rt.id != 0 && rt.texture.width == w && rt.texture.height == h)
            return;
        if (rt.id != 0)
            UnloadRenderTexture(rt);
        rt = LoadRenderTexture(w, h);
        SetTextureFilter(rt.texture, TEXTURE_FILTER_BILINEAR);
    }

    // the frame `src` (srcW x srcH texels, display aspect `aspect`) into `target` (null: the window) of size outW x outH
    void compose(const Texture2D &src, float srcW, float srcH, float aspect, float outW, float outH, RenderTexture2D *target)
    {
        const Settings &cfg = settings();
        const float dstHeight = std::min(outW / aspect, outH);
        const float dstWidth = dstHeight * aspect;
        Rectangle srcRect{0.0f, 0.0f, srcW, srcH};
        const Rectangle dstRect{(outW - dstWidth) * 0.5f, (outH - dstHeight) * 0.5f, dstWidth, dstHeight};
        State &s = state();
        Texture2D source = src;
        if (cfg.aa && s.ok)
        {
            fitTarget(s.smoothed, static_cast<int>(srcW), static_cast<int>(srcH));
            const Vector2 texel{1.0f / static_cast<float>(src.width), 1.0f / static_cast<float>(src.height)};
            SetShaderValue(s.fxaa, s.fxaaLoc, &texel, SHADER_UNIFORM_VEC2);
            BeginTextureMode(s.smoothed);
            BeginShaderMode(s.fxaa);
            DrawTexturePro(src, srcRect, Rectangle{0.0f, 0.0f, srcW, srcH}, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
            EndShaderMode();
            EndTextureMode();
            if (target)
                BeginTextureMode(*target);
            source = s.smoothed.texture;
            srcRect.height = -srcH; // (a render texture's rows are upside down)
        }
        if (cfg.filter == 0 || !s.ok)
        {
            DrawTexturePro(source, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
            return;
        }
        const int iw = std::max(1, static_cast<int>(dstWidth + 0.5f)), ih = std::max(1, static_cast<int>(dstHeight + 0.5f));
        const Vector2 dstSize{static_cast<float>(iw), static_cast<float>(ih)};
        SetShaderValue(s.resample, s.dstSizeLoc, &dstSize, SHADER_UNIFORM_VEC2);
        const float cubicC = 0.5f + 0.5f * cfg.sharp;
        SetShaderValue(s.resample, s.cubicLoc, &cubicC, SHADER_UNIFORM_FLOAT);
        const int taps9 = cfg.filter >= 2 ? 1 : 0;
        SetShaderValue(s.resample, s.tapsLoc, &taps9, SHADER_UNIFORM_INT);
        BeginShaderMode(s.resample);
        DrawTexturePro(source, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        EndShaderMode();
    }

    void writeShot(const RenderTexture2D &rt)
    {
        std::lock_guard<std::mutex> lock(g_shotMutex);
        if (!g_shotPending)
            return;
        g_shotReply = "none";
        Image img = LoadImageFromTexture(rt.texture); // bottom-up: the render texture's rows
        if (img.data)
        {
            ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8);
            if (FILE *f = std::fopen(g_shotPath.c_str(), "wb"))
            {
                std::fprintf(f, "P6\n%d %d\n255\n", img.width, img.height);
                const auto *px = static_cast<const uint8_t *>(img.data);
                for (int y = img.height - 1; y >= 0; --y)
                    std::fwrite(px + static_cast<size_t>(y) * img.width * 3u, 1, static_cast<size_t>(img.width) * 3u, f);
                std::fclose(f);
                g_shotReply = "ok " + std::to_string(img.width) + " " + std::to_string(img.height);
            }
            UnloadImage(img);
        }
        g_shotPending = false;
        g_shotCv.notify_all();
    }

    bool shotPending()
    {
        std::lock_guard<std::mutex> lock(g_shotMutex);
        return g_shotPending;
    }

    // between BeginDrawing / ClearBackground and the debug UI: the frame to the window
    void present(const Texture2D &src, float srcW, float srcH, float aspect)
    {
        if (const int f = g_setFilter.exchange(-1); f >= 0)
            settings().filter = f;
        if (const float sh = g_setSharp.exchange(-1.0f); sh >= 0.0f)
            settings().sharp = std::min(1.0f, sh);
        if (const int a = g_setAa.exchange(-1); a >= 0)
            settings().aa = a;
        const Settings &cfg = settings();
        const float screenW = static_cast<float>(GetScreenWidth()), screenH = static_cast<float>(GetScreenHeight());
        const bool offscreen = cfg.sizeW != 0 || shotPending();
        if (!offscreen)
        {
            compose(src, srcW, srcH, aspect, screenW, screenH, nullptr);
            buzz::phoneOverlay(screenW, screenH); // QR code of the phone buzzers, over the frame (not in the GS image)
            return;
        }
        State &s = state();
        const int ow = cfg.sizeW ? cfg.sizeW : static_cast<int>(screenW), oh = cfg.sizeW ? cfg.sizeH : static_cast<int>(screenH);
        fitTarget(s.composed, ow, oh);
        BeginTextureMode(s.composed);
        ClearBackground(BLACK);
        compose(src, srcW, srcH, aspect, static_cast<float>(ow), static_cast<float>(oh), &s.composed);
        buzz::phoneOverlay(static_cast<float>(ow), static_cast<float>(oh));
        EndTextureMode();
        writeShot(s.composed);
        // the composed frame, shown in the window (bilinear: a view of the larger image, not the image itself)
        const float h = std::min(screenW * oh / ow, screenH), w = h * ow / oh;
        DrawTexturePro(s.composed.texture, Rectangle{0.0f, 0.0f, static_cast<float>(ow), -static_cast<float>(oh)},
                       Rectangle{(screenW - w) * 0.5f, (screenH - h) * 0.5f, w, h}, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
    }
}

// buzz-native: PS2X_CONTROL=<unix socket path> lets a test harness drive the game (tools/dev/native_play.py). One
// command per line, one reply line each. A path starting with @ is an abstract socket name (Android). 
//   press p1.red [ms]   hold a buzzer button, p1..p8 (default 300 ms)      -> ok
//   shot <path>         save the last presented frame as PPM       -> ok W H | none
//   pshot <path>        save the next composed window frame (or PS2X_PRESENT_SIZE's) as PPM -> ok W H | none
//   pfilter F S [A]     PS2X_PRESENT_FILTER, _SHARP and _AA from now on                         -> ok
//   read <addr> <n>     n bytes of EE RAM at a virtual address     -> hex
//   tick                VBlank counter                              -> number
//   regs                running thread pc + 32 GPRs (low words)     -> pc=X r0 .. r31
//   trace               log the next 3000 dispatches ([pc], [pc-stack]) -> ok
//   gscap <path> [n]    GS frame capture of n VBlanks from now (tools/rwcap/gsreplay) -> ok; `gscap` alone: none|busy|done
//   vucap <prefix> [n]  VU + GS capture (prefix.vu, prefix.gs; tools/rwcap/vureplay)  -> ok; `vucap` alone: none|busy|done
//   rwcap <prefix> [n]  RenderWare calls + RDRAM of n images, VU + GS of the same interval (PS2X_RWTRACE=1;
//                       tools/rwcap/rwtrace) -> ok|off; `rwcap` alone: none|busy|done|off
namespace buzz { std::atomic<int> g_fps30Active{-1}; } // PS2X_FPS30: 30 images per second in use (ps2_mali_counters.cpp), -1 never on
namespace buzz { extern std::atomic<uint64_t> g_controlButtons; extern std::atomic<uint32_t> g_pcTraceArm;
                 void armGsCapture(const std::string &path, uint32_t frames, uint64_t tick); int gsCaptureStatus(); }
namespace
{
    void buzzControlServer(PS2Runtime *rt, std::string path)
    {
        const int server = ::socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path.c_str());
        socklen_t addrLen = sizeof(addr);
        if (path[0] == '@') // abstract name (Android: adb forward ... localabstract:NAME)
        {
            addr.sun_path[0] = '\0';
            addrLen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + std::min(path.size(), sizeof(addr.sun_path)));
        }
        else
            ::unlink(path.c_str());
        if (server < 0 || ::bind(server, reinterpret_cast<sockaddr *>(&addr), addrLen) != 0 || ::listen(server, 1) != 0)
        {
            std::fprintf(stderr, "[control] cannot listen on %s\n", path.c_str());
            return;
        }
        std::fprintf(stderr, "[control] listening on %s\n", path.c_str());
        for (;;)
        {
            const int client = ::accept(server, nullptr, nullptr);
            if (client < 0)
                continue;
            std::string buffer;
            char chunk[512];
            for (;;)
            {
                const ssize_t n = ::read(client, chunk, sizeof(chunk));
                if (n <= 0)
                    break;
                buffer.append(chunk, static_cast<size_t>(n));
                size_t eol;
                while ((eol = buffer.find('\n')) != std::string::npos)
                {
                    std::istringstream line(buffer.substr(0, eol));
                    buffer.erase(0, eol + 1);
                    std::string cmd, reply = "error";
                    line >> cmd;
                    if (cmd == "press")
                    {
                        std::string button;
                        int ms = 300;
                        line >> button >> ms;
                        static const char *kNames[5] = {"red", "yellow", "green", "orange", "blue"};
                        const size_t dot = button.find('.');
                        const int c = (button.size() > 2 && button[0] == 'p') ? button[1] - '1' : -1;
                        uint64_t bit = 0;
                        for (int b = 0; b < 5 && dot != std::string::npos; ++b)
                            if (button.substr(dot + 1) == kNames[b] && c >= 0 && c < 8)
                                bit = uint64_t{1} << (5 * c + b);
                        if (bit)
                        {
                            buzz::g_controlButtons.fetch_or(bit);
                            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                            buzz::g_controlButtons.fetch_and(~bit);
                            reply = "ok";
                        }
                    }
                    else if (cmd == "pfilter")
                    {
                        int f = -1;
                        float sh = -1.0f;
                        int a = -1;
                        line >> f >> sh >> a;
                        buzz_present::g_setAa.store(a);
                        buzz_present::g_setFilter.store(f);
                        buzz_present::g_setSharp.store(sh);
                        reply = "ok";
                    }
                    else if (cmd == "pshot")
                    {
                        std::string out;
                        line >> out;
                        reply = out.empty() ? "none" : buzz_present::requestShot(out);
                    }
                    else if (cmd == "shot")
                    {
                        std::string out;
                        line >> out;
                        std::vector<uint8_t> pixels;
                        uint32_t w = 0, h = 0;
                        reply = "none";
                        if (rt->gs().copyLatchedHostPresentationFrame(pixels, w, h) && w && h)
                            if (FILE *f = std::fopen(out.c_str(), "wb"))
                            {
                                std::fprintf(f, "P6\n%u %u\n255\n", w, h);
                                for (size_t i = 0; i + 3 < pixels.size() && i / 4 < static_cast<size_t>(w) * h; i += 4)
                                    std::fwrite(&pixels[i], 1, 3, f);
                                std::fclose(f);
                                reply = "ok " + std::to_string(w) + " " + std::to_string(h);
                            }
                    }
                    else if (cmd == "ramdump")
                    {
                        std::string path;
                        line >> path;
                        if (FILE *f = std::fopen(path.c_str(), "wb"))
                        {
                            std::fwrite(rt->memory().getRDRAM(), PS2_RAM_SIZE, 1, f);
                            std::fclose(f);
                            reply = "ok";
                        }
                    }
                    else if (cmd == "gstrace")
                    {
                        rt->gs().clearDebugHistory();
                        rt->gs().setDebugHistoryPaused(false);
                        reply = "ok";
                    }
                    else if (cmd == "gsdump")
                    {
                        std::string path;
                        line >> path;
                        rt->gs().setDebugHistoryPaused(true);
                        const auto state = rt->gs().getDebugSnapshot();
                        const auto history = rt->gs().getDebugHistory();
                        // Uploaded texture memory, not a framebuffer/depth readback:
                        // avoid changing GPU cache state while diagnosing an asset.
                        const uint32_t header[] = {0x31444742u, sizeof(state), sizeof(GSDebugHistoryEntry),
                                                   static_cast<uint32_t>(history.size()), PS2_GS_VRAM_SIZE, 1u};
                        if (FILE *f = std::fopen(path.c_str(), "wb"))
                        {
                            std::fwrite(header, sizeof(header), 1, f);
                            std::fwrite(&state, sizeof(state), 1, f);
                            std::fwrite(history.data(), sizeof(GSDebugHistoryEntry), history.size(), f);
                            std::fwrite(rt->memory().getGSVRAM(), PS2_GS_VRAM_SIZE, 1, f);
                            std::fclose(f);
                            reply = "ok " + std::to_string(history.size());
                        }
                    }
                    else if (cmd == "read")
                    {
                        uint32_t address = 0, count = 0;
                        line >> std::hex >> address >> std::dec >> count;
                        const uint32_t phys = address & 0x01FFFFFFu;
                        reply.clear();
                        static const char *kHex = "0123456789abcdef";
                        for (uint32_t i = 0; i < std::min<uint32_t>(count, 4096u) && phys + i < PS2_RAM_SIZE; ++i)
                        {
                            const uint8_t byte = rt->memory().getRDRAM()[phys + i];
                            reply += kHex[byte >> 4];
                            reply += kHex[byte & 15];
                        }
                    }
                    else if (cmd == "tick")
                        reply = std::to_string(rt->eeScheduler().currentVSyncTick());
                    else if (cmd == "vucap")
                    {
                        std::string target;
                        uint32_t frames = 2u;
                        line >> target >> frames;
                        const int status = rt->memory().vuCaptureStatus();
                        if (target.empty())
                            reply = status == 2 ? "done" : status == 1 ? "busy" : "none";
                        else
                        {
                            rt->memory().armVuCapture(target, frames, rt->eeScheduler().currentVSyncTick() + 1u);
                            reply = "ok";
                        }
                    }
                    else if (cmd == "rwcap")
                    {
                        std::string target;
                        uint32_t frames = 2u;
                        line >> target >> frames;
                        int status = buzz::rwtrace::captureStatus();
                        if (status == 2 && (rt->memory().vuCaptureStatus() != 2 || buzz::gsCaptureStatus() != 2))
                            status = 1; // the VU and GS files close at the next VU job and GS marker
                        if (target.empty())
                            reply = status < 0 ? "off" : status == 2 ? "done" : status == 1 ? "busy" : "none";
                        else
                            reply = buzz::rwtrace::armCapture(target, frames) ? "ok" : "off";
                    }
                    else if (cmd == "gscap")
                    {
                        std::string target;
                        uint32_t frames = 2u;
                        line >> target >> frames;
                        if (target.empty())
                            reply = buzz::gsCaptureStatus() == 2 ? "done" : buzz::gsCaptureStatus() == 1 ? "busy" : "none";
                        else
                        {
                            buzz::armGsCapture(target, frames, rt->eeScheduler().currentVSyncTick() + 1u);
                            reply = "ok";
                        }
                    }
                    else if (cmd == "trace")
                    {
                        buzz::g_pcTraceArm.store(1u); // next 3000 scheduler dispatches + guest stack scans to stderr
                        reply = "ok";
                    }
                    else if (cmd == "regs")
                    {
                        // racy snapshot of the running thread's GPRs (low 32 bits), for hang diagnosis
                        if (R5900Context *c = rt->eeScheduler().currentContext())
                        {
                            char text[16];
                            std::snprintf(text, sizeof(text), "pc=%x", c->pc);
                            reply = text;
                            for (int r = 0; r < 32; ++r)
                            {
                                std::snprintf(text, sizeof(text), " %x", GPR_U32(c, r));
                                reply += text;
                            }
                        }
                    }
                    reply += '\n';
                    // MSG_NOSIGNAL: a client gone mid-reply must not kill the runner with SIGPIPE
                    if (::send(client, reply.data(), reply.size(), MSG_NOSIGNAL) < 0)
                        break;
                }
            }
            ::close(client);
        }
    }
}

#if defined(__ANDROID__)
extern "C" void (*eglGetProcAddress(const char *procname))(void);
[[maybe_unused]] static void *glProc(const char *name) { return reinterpret_cast<void *>(eglGetProcAddress(name)); }
#else
extern "C" void *glfwGetProcAddress(const char *procname);
[[maybe_unused]] static void *glProc(const char *name) { return glfwGetProcAddress(name); }
#endif

// buzz-native: GPU presentation (GSGpuBackend): the latched frame is a texture of the window's share group, drawn
// directly once the GS worker's fence is passed (server-side wait). 0 when the frame came as CPU pixels.
static uint32_t TakeGpuFrame(PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight)
{
#ifdef PS2X_NO_GS_GPU
    (void)rt; (void)outWidth; (void)outHeight;
    return 0;
#else
    using WaitSyncFn = void (*)(void *, unsigned, uint64_t);
    using DeleteSyncFn = void (*)(void *);
    static const auto waitSync = reinterpret_cast<WaitSyncFn>(glProc("glWaitSync"));
    static const auto deleteSync = reinterpret_cast<DeleteSyncFn>(glProc("glDeleteSync"));
    uint32_t texture = 0, width = 0, height = 0;
    void *fence = nullptr;
    if (!rt->gs().takeLatchedGpuFrame(texture, fence, width, height))
        return 0u;
    if (fence && waitSync && deleteSync)
    {
        waitSync(fence, 0u, 0xFFFFFFFFFFFFFFFFull); // GL_TIMEOUT_IGNORED
        deleteSync(fence);
    }
    outWidth = width;
    outHeight = height;
    return texture;
#endif
}

static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight, uint32_t &outGpuTexture)
{
    static uint32_t s_gpuTexture = 0u;
    outGpuTexture = 0u;
    static uint64_t s_lastPresentationTick = std::numeric_limits<uint64_t>::max();
    static bool s_hasLatchedInitialFrame = false;
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static bool s_hasUploadedFrame = false;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    const uint64_t currentTick = rt->eeScheduler().currentVSyncTick();
    // PS2X_PERF_LOG=1 prints guest vblanks/s against host frames/s every 5 s, so a
    // scripted run's log shows where the game drops below full speed. The same line counts
    // all-black frames latched for display (a black flash a player reports is one of these)
    // and the host audio ring's underruns and latency drops (audible as skips or crackle).
    static const bool s_perfLog = std::getenv("PS2X_PERF_LOG") != nullptr;
    static uint32_t s_blackFrames = 0u;
    static uint64_t s_lastBlackTick = 0u;
    static uint32_t s_lastBlackDisplayFbp = 0u;
    static uint32_t s_lastBlackSourceFbp = 0u;
    {
        if (s_perfLog)
        {
            static auto s_lastReport = std::chrono::steady_clock::now();
            static uint64_t s_lastTick = currentTick;
            static uint32_t s_hostFrames = 0u;
            static uint64_t s_lastUnderruns = 0u;
            static uint64_t s_lastAudioDrops = 0u;
            static uint64_t s_lastPushed = 0u;
            ++s_hostFrames;
            const auto now = std::chrono::steady_clock::now();
            const double elapsed = std::chrono::duration<double>(now - s_lastReport).count();
            if (elapsed >= 5.0)
            {
                const uint64_t underruns = spu2AudioUnderruns();
                const uint64_t audioDrops = spu2AudioLatencyDroppedFrames();
                const uint64_t pushed = spu2AudioPushedFrames();
                std::fprintf(stderr,
                             "[perf] vsync=%llu guest_vps=%.1f host_fps=%.1f black_frames=%u last_black(tick=%llu dispfbp=0x%x srcfbp=0x%x) audio_rate=%.0f audio_underruns=+%llu audio_dropped_frames=+%llu\n",
                             static_cast<unsigned long long>(currentTick),
                             static_cast<double>(currentTick - s_lastTick) / elapsed,
                             static_cast<double>(s_hostFrames) / elapsed,
                             s_blackFrames,
                             static_cast<unsigned long long>(s_lastBlackTick),
                             s_lastBlackDisplayFbp,
                             s_lastBlackSourceFbp,
                             static_cast<double>(pushed - s_lastPushed) / elapsed,
                             static_cast<unsigned long long>(underruns - s_lastUnderruns),
                             static_cast<unsigned long long>(audioDrops - s_lastAudioDrops));
                s_lastReport = now;
                s_lastTick = currentTick;
                s_hostFrames = 0u;
                s_blackFrames = 0u;
                s_lastUnderruns = underruns;
                s_lastAudioDrops = audioDrops;
                s_lastPushed = pushed;
            }
        }
    }
    const bool needsLatch = !s_hasLatchedInitialFrame || currentTick != s_lastPresentationTick;
    if (needsLatch)
    {
        rt->gs().latchHostPresentationFrame();
        s_lastPresentationTick = currentTick;
        s_hasLatchedInitialFrame = true;
        uint32_t gpuWidth = 0u, gpuHeight = 0u;
        s_gpuTexture = TakeGpuFrame(rt, gpuWidth, gpuHeight);
        if (s_gpuTexture != 0u)
        {
            s_lastWidth = outWidth = gpuWidth;
            s_lastHeight = outHeight = gpuHeight;
            outGpuTexture = s_gpuTexture;
            return;
        }
    }
    else if (s_gpuTexture != 0u)
    {
        outWidth = s_lastWidth;
        outHeight = s_lastHeight;
        outGpuTexture = s_gpuTexture;
        return;
    }
    else if (s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource))
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, MAGENTA);
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        s_hasUploadedFrame = true;
        return;
    }

    if (s_perfLog && needsLatch && !s_scratch.empty() && width != 0u && height != 0u)
    {
        bool allBlack = true;
        const size_t rowBytes = static_cast<size_t>(width) * 4u;
        for (uint32_t y = 0; y < height && allBlack; ++y)
        {
            const uint8_t *row = s_scratch.data() + static_cast<size_t>(y) * rowBytes;
            if (static_cast<size_t>(y) * rowBytes + rowBytes > s_scratch.size())
                break;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                {
                    allBlack = false;
                    break;
                }
            }
        }
        if (allBlack)
        {
            ++s_blackFrames;
            s_lastBlackTick = currentTick;
            s_lastBlackDisplayFbp = displayFbp;
            s_lastBlackSourceFbp = sourceFbp;
        }
    }

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    s_lastDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;

    std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
    if (!s_scratch.empty() && width != 0u && height != 0u)
    {
        const uint32_t copyWidth = std::min<uint32_t>(width, FB_WIDTH);
        const uint32_t copyHeight = std::min<uint32_t>(height, FB_HEIGHT);
        const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
        const size_t dstRowBytes = static_cast<size_t>(FB_WIDTH) * 4u;
        const size_t copyRowBytes = static_cast<size_t>(copyWidth) * 4u;
        for (uint32_t y = 0; y < copyHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * srcRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * dstRowBytes;
            if (srcOffset + copyRowBytes > s_scratch.size() ||
                dstOffset + copyRowBytes > s_uploadBuffer.size())
            {
                break;
            }
            std::memcpy(s_uploadBuffer.data() + dstOffset, s_scratch.data() + srcOffset, copyRowBytes);
        }
    }

    UpdateTexture(tex, s_uploadBuffer.data());
    outWidth = width;
    outHeight = height;
    s_hasUploadedFrame = true;
}

PS2Runtime::PS2Runtime()
{
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_asyncCallbackStackTop = PS2_RAM_SIZE;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        m_memory.setGsPacketSink(nullptr); // the GS frontend thread uses m_gs, destroyed before m_memory
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

int32_t PS2Runtime::findIopModuleByAddress(uint32_t iopAddress) const noexcept
{
    return m_iopSubsystem->findModuleByAddress(iopAddress);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    m_iopSubsystem->runEeCycles(eeCycles);
}

void PS2Runtime::resetIop()
{
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    // buzz-native: packets released on the VU worker are processed by the GS frontend thread (PS2Memory::GsFeeder)
    m_gifArbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                    {
                                        if (!m_memory.queueGsPacket(data, size))
                                            m_gs.processGIFPacket(data, size); });
    m_memory.setGsPacketSink([this](const uint8_t *data, uint32_t size) { m_gs.processGIFPacket(data, size); });
    m_memory.setGifArbiter(&m_gifArbiter);
    m_memory.setVu1ForCapture(&m_vu1);
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
                                     R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                   m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                   m_gs, &m_memory, startPC, top, itop, 65536);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                 {
                                     R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                  m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                  m_gs, &m_memory, top, itop, 65536);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    resetIop();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
        SetConfigFlags(FLAG_WINDOW_RESIZABLE);
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title);
        // buzz-native: borderless full screen by default (PS2X_FULLSCREEN=0: a window); F11 toggles it
        if (!(std::getenv("PS2X_FULLSCREEN") && std::atoi(std::getenv("PS2X_FULLSCREEN")) == 0))
            ToggleBorderlessWindowed();
        InitAudioDevice();
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
#endif
        SetTargetFPS(60);
#ifndef PS2X_NO_GS_GPU
        if (GSGpuBackend::Requested())
            GSGpuBackend::PrepareContext(); // buzz-native: OpenGL context shared with the GS worker
#endif
        if (const char *control = std::getenv("PS2X_CONTROL"))
            std::thread(buzzControlServer, this, std::string(control)).detach();
        buzz::phoneStart(); // the players' phones as buzzers (phone/phone_server.cpp; PS2X_PHONE_BUZZ=0 turns it off)
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
        m_asyncCallbackStackFloor = std::min(std::max(hardLimit, suggestedHeapBase), PS2_RAM_SIZE);
        m_asyncCallbackStackTop = PS2_RAM_SIZE;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    m_iopSubsystem->reset();

    gameprofile::select(elfPath, m_cpuContext.pc); // buzz-native: the game's addresses (game_profile.h)
    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }
    // buzz-native: PS2X_MC_ROOT=dir uses another memory card folder (scripted tests with a fresh card)
    if (const char *mcRoot = std::getenv("PS2X_MC_ROOT"))
        paths.mcRoot = normalizeAbsolutePath(std::filesystem::path(mcRoot));

    setIoPaths(paths);
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    uint32_t slot = 0u;
    return generatedFunctionTableSlot(address, slot) && g_ps2RecompiledFunctionTable[slot] != nullptr;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

// buzz-native: the dispatch history only serves the missing-function reports; it cost a ring write
// at each of the 870 000 calls per second. PS2X_DISPATCH_HISTORY=1 records it again.
namespace buzz
{
    bool g_dispatchHistoryOn = std::getenv("PS2X_DISPATCH_HISTORY") && std::atoi(std::getenv("PS2X_DISPATCH_HISTORY")) != 0;
    // the function generated for a guest pc, or nullptr (EeScheduler::run)
    PS2Runtime::RecompiledFunction recompiledFunctionAt(uint32_t address) noexcept
    {
        uint32_t slot = 0u;
        return generatedFunctionTableSlot(address, slot) ? g_ps2RecompiledFunctionTable[slot] : nullptr;
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    if (buzz::g_dispatchHistoryOn) [[unlikely]]
        pushDispatchPc(address);

    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot];
        if (fn != nullptr)
        {
            return fn;
        }
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReports.store(0u, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    // One line per distinct failure is what a play log needs; a game that keeps hitting missing
    // targets after the first would otherwise hide every later one, so report the first few.
    constexpr uint32_t kMaxMissingFunctionReports = 16u;
    const uint32_t reportIndex = m_missingFunctionReports.fetch_add(1u, std::memory_order_acq_rel);
    const bool firstReport = reportIndex < kMaxMissingFunctionReports;
    const bool breakOnce = reportIndex == 0u;

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (breakOnce && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

namespace buzz { extern uint64_t g_checkpointTransfers; }
// buzz-native: PS2X_RECOMP_STAT=1 counts the control transfers of the recompiled code:
// [0] dispatchGuestBranch, [1] of which calls, [2] refused by a due checkpoint, [3] jumps out of a fragment,
// [4] calls that came back away from their return address (host stack unwound), [5] scheduler loop entries.
namespace buzz
{
    uint64_t g_recompStat[6] = {};
    bool g_recompStatOn = std::getenv("PS2X_RECOMP_STAT") && std::atoi(std::getenv("PS2X_RECOMP_STAT")) != 0;
    // (ps2_r2.h) direct jal calls of the rewritten game, through dispatchGuestBranch when off
    bool g_r2DirectOff = g_recompStatOn || g_dispatchHistoryOn ||
                         (std::getenv("PS2X_R2_DIRECT") && std::atoi(std::getenv("PS2X_R2_DIRECT")) == 0);
    static_assert(kR2DispatchCycles == EeScheduler::kGuestDispatchCycles);
    // the end of dispatchGuestBranch for a direct call that came back away from its return address
    bool r2ReturnSlow(PS2Runtime *runtime, R5900Context *ctx, uint32_t target, uint32_t ret, uint64_t transfersBefore)
    {
        if (runtime->isStopRequested() || ctx->pc == 0u)
            return false;
        if (ctx->pc == target && g_checkpointTransfers == transfersBefore)
            ctx->pc = ret;
        g_recompStat[4] += g_recompStatOn && ctx->pc != ret;
        return ctx->pc == ret;
    }
}

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    if (buzz::rwcpu::g_dispatchHook) [[unlikely]]
    {
        bool result = false;
        if (buzz::rwcpu::g_dispatchHook(rdram, ctx, targetPc, result))
            return result;
    }
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);
    if (buzz::g_recompStatOn) [[unlikely]]
    {
        ++buzz::g_recompStat[0];
        buzz::g_recompStat[1] += isCall;
    }

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        buzz::g_recompStat[2] += buzz::g_recompStatOn;
        return false;
    }

    // one table lookup for the whole dispatch
    RecompiledFunction targetFn = buzz::recompiledFunctionAt(targetPc);
    if (!isCall)
    {
        buzz::g_recompStat[3] += buzz::g_recompStatOn;
        if (targetFn == nullptr)
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        return false;
    }

    if (targetFn == nullptr) [[unlikely]]
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        return false;
    }

    if (buzz::g_dispatchHistoryOn) [[unlikely]]
        pushDispatchPc(targetPc);
    const uint32_t entryPc = ctx->pc;
    const uint64_t transfersBefore = buzz::g_checkpointTransfers;
    targetFn(rdram, ctx, this);

    if (isStopRequested() || ctx->pc == 0u)
    {
        return false;
    }

    // A native function that leaves pc at its own entry has returned. But pc is also back at this entry when the
    // callee handed control to the scheduler to resume exactly there, e.g. a recursive call to the same function
    // that hit a checkpoint (RenderWare's FUN_0033ab18 -> FUN_0033a488 -> FUN_0033ab18): taking that for a return
    // made the caller run on with the callee's frame still allocated, which later returned through a corrupted
    // stack (menu stuck re-running FUN_00347958, or a jump to garbage).
    if (ctx->pc == entryPc && buzz::g_checkpointTransfers == transfersBefore)
    {
        ctx->pc = fallthroughPc;
    }

    buzz::g_recompStat[4] += buzz::g_recompStatOn && ctx->pc != fallthroughPc;
    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    m_vu0.reset();
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0.state(), ctx);
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

namespace buzz
{
    // Runtime-owned guest allocations (native stubs' parameter blocks, etc.) pinned to a fixed range: set by game
    // overrides when the game's own allocator owns the SetupHeap range (Buzz uses 0x80000-0x100000, the EE kernel
    // area on real hardware, which games never touch).
    uint32_t g_pinnedHeapBase = 0u, g_pinnedHeapLimit = 0u;
    uint32_t g_gameHeapEnd = 0u; // last SetupHeap limit (EndOfHeap answer while pinned)
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    if (buzz::g_pinnedHeapLimit != 0u)
    {
        guestBase = buzz::g_pinnedHeapBase;
        guestLimit = buzz::g_pinnedHeapLimit;
    }
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

// buzz-native: what READ* / WRITE* did before for every access, now only for those outside the
// first RAM image (ps2_runtime_macros.h).
uint8_t Ps2SlowRead8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr)
{
    return PS2Runtime::isSpecialAddress(addr) ? runtime->Load8(rdram, ctx, addr) : Ps2FastRead8(rdram, addr);
}

void Ps2SlowWrite8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr, uint8_t value)
{
    if (PS2Runtime::isSpecialAddress(addr))
        runtime->Store8(rdram, ctx, addr, value);
    else
        Ps2FastWrite8(rdram, addr, value);
}

uint16_t Ps2SlowRead16(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr)
{
    return PS2Runtime::isSpecialAddress(addr) ? runtime->Load16(rdram, ctx, addr) : Ps2FastRead16(rdram, addr);
}

void Ps2SlowWrite16(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr, uint16_t value)
{
    if (PS2Runtime::isSpecialAddress(addr))
        runtime->Store16(rdram, ctx, addr, value);
    else
        Ps2FastWrite16(rdram, addr, value);
}

uint32_t Ps2SlowRead32(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr)
{
    return PS2Runtime::isSpecialAddress(addr) ? runtime->Load32(rdram, ctx, addr) : Ps2FastRead32(rdram, addr);
}

void Ps2SlowWrite32(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr, uint32_t value)
{
    if (PS2Runtime::isSpecialAddress(addr))
        runtime->Store32(rdram, ctx, addr, value);
    else
        Ps2FastWrite32(rdram, addr, value);
}

uint64_t Ps2SlowRead64(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr)
{
    return PS2Runtime::isSpecialAddress(addr) ? runtime->Load64(rdram, ctx, addr) : Ps2FastRead64(rdram, addr);
}

void Ps2SlowWrite64(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr, uint64_t value)
{
    if (PS2Runtime::isSpecialAddress(addr))
        runtime->Store64(rdram, ctx, addr, value);
    else
        Ps2FastWrite64(rdram, addr, value);
}

__m128i Ps2SlowRead128(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr)
{
    return PS2Runtime::isSpecialAddress(addr) ? runtime->Load128(rdram, ctx, addr) : Ps2FastRead128(rdram, addr);
}

void Ps2SlowWrite128(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr, __m128i value)
{
    if (PS2Runtime::isSpecialAddress(addr))
        runtime->Store128(rdram, ctx, addr, value);
    else
        Ps2FastWrite128(rdram, addr, value);
}

void PS2Runtime::excludeAsyncCallbackStackRange(uint32_t base, uint32_t end)
{
    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    if (end <= m_asyncCallbackStackFloor || base >= m_asyncCallbackStackTop)
    {
        return;
    }
    if (base < m_asyncCallbackStackFloor)
    {
        std::cerr << "[runtime] stack range 0x" << std::hex << base << "-0x" << end
                  << " covers the async callback stack area starting at 0x" << m_asyncCallbackStackFloor
                  << std::dec << "; callbacks may corrupt it" << std::endl;
        return;
    }
    m_asyncCallbackStackTop = base & ~(kGuestHeapDefaultAlignment - 1u);
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (buzz::rwcpu::g_ioHook) [[unlikely]]
    {
        uint64_t lo = 0, hi = 0;
        if (buzz::rwcpu::g_ioHook(false, 1u, vaddr, lo, hi))
            return static_cast<uint8_t>(lo);
    }
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (buzz::rwcpu::g_ioHook) [[unlikely]]
    {
        uint64_t lo = 0, hi = 0;
        if (buzz::rwcpu::g_ioHook(false, 2u, vaddr, lo, hi))
            return static_cast<uint16_t>(lo);
    }
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (buzz::rwcpu::g_ioHook) [[unlikely]]
    {
        uint64_t lo = 0, hi = 0;
        if (buzz::rwcpu::g_ioHook(false, 4u, vaddr, lo, hi))
            return static_cast<uint32_t>(lo);
    }
    try
    {
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (buzz::rwcpu::g_ioHook) [[unlikely]]
    {
        uint64_t lo = 0, hi = 0;
        if (buzz::rwcpu::g_ioHook(false, 8u, vaddr, lo, hi))
            return static_cast<uint64_t>(lo);
    }
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (buzz::rwcpu::g_ioHook) [[unlikely]]
    {
        uint64_t lo = 0, hi = 0;
        if (buzz::rwcpu::g_ioHook(false, 16u, vaddr, lo, hi))
            return _mm_set_epi64x(static_cast<int64_t>(hi), static_cast<int64_t>(lo));
    }
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    if (buzz::rwcpu::g_ioHook) [[unlikely]]
    {
        uint64_t lo = value, hi = 0;
        if (buzz::rwcpu::g_ioHook(true, 1u, vaddr, lo, hi))
            return;
    }
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    if (buzz::rwcpu::g_ioHook) [[unlikely]]
    {
        uint64_t lo = value, hi = 0;
        if (buzz::rwcpu::g_ioHook(true, 2u, vaddr, lo, hi))
            return;
    }
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    if (buzz::rwcpu::g_ioHook) [[unlikely]]
    {
        uint64_t lo = value, hi = 0;
        if (buzz::rwcpu::g_ioHook(true, 4u, vaddr, lo, hi))
            return;
    }
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        m_memory.write32(vaddr, value);
        drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    if (buzz::rwcpu::g_ioHook) [[unlikely]]
    {
        uint64_t lo = value, hi = 0;
        if (buzz::rwcpu::g_ioHook(true, 8u, vaddr, lo, hi))
            return;
    }
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    if (buzz::rwcpu::g_ioHook) [[unlikely]]
    {
        alignas(16) uint64_t parts[2];
        _mm_store_si128(reinterpret_cast<__m128i *>(parts), value);
        if (buzz::rwcpu::g_ioHook(true, 16u, vaddr, parts[0], parts[1]))
            return;
    }
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointSlow() noexcept
{
    return m_eeScheduler->checkpointSlow();
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

void PS2Runtime::run()
{
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    // A blank image to use as a framebuffer
    Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
    Texture2D frameTex = LoadTextureFromImage(blank);
    UnloadImage(blank);

    std::atomic<bool> gameThreadFinished{false};

    // the GS thread and the choice of the backend: GS::init (gs_frontend.cpp)

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        // buzz-native: PS2X_PIN_GAME=1 keeps a whole physical core (CPU 0, its sibling 1 left idle) for the EE thread;
        // the GS threads stay off it (see gs_cpu_backend.cpp)
        if (const char *pin = std::getenv("PS2X_PIN_GAME"); pin && std::atoi(pin) != 0)
        {
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(0, &set);
            pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
        }
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    uint64_t tick = 0;
    unsigned presentationRate = 60u;
#if defined(__linux__)
    // buzz-native: PS2X_RUNNER_LEAN=1, the presentation loop sleeps until an absolute deadline instead of raylib's
    // WaitTime, whose busy-wait tail (5 % of each frame, glfwGetTime and vDSO) made 80 % of the main thread's CPU
    static const bool s_runnerLean = std::getenv("PS2X_RUNNER_LEAN") && std::atoi(std::getenv("PS2X_RUNNER_LEAN")) != 0;
    timespec presentDeadline{};
    if (s_runnerLean)
    {
        SetTargetFPS(0);
        clock_gettime(CLOCK_MONOTONIC, &presentDeadline);
    }
#else
    constexpr bool s_runnerLean = false;
#endif
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        const unsigned refreshRate = ps2_syscalls::getCrtRefreshRate();
        if (refreshRate != presentationRate)
        {
            presentationRate = refreshRate;
            if (!s_runnerLean)
                SetTargetFPS(static_cast<int>(presentationRate));
        }
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << std::endl);

            }
        });
        uint32_t presentWidth = FB_WIDTH;
        uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
        uint32_t gpuFrameTexture = 0u;
        UploadFrame(frameTex, this, presentWidth, presentHeight, gpuFrameTexture);

        if (IsKeyPressed(KEY_F11))
            ToggleBorderlessWindowed();
        BeginDrawing();
        ClearBackground(BLACK);
        const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
        const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
        // GS buffers use non-square TV pixels (e.g. PAL 640x512). Fit the
        // console's display aspect rather than the ratio of stored samples.
        const float aspect = ps2_syscalls::getOsdDisplayAspectRatio();
        Texture2D drawTexture = frameTex;
        if (gpuFrameTexture != 0u)
            drawTexture = Texture2D{gpuFrameTexture, static_cast<int>(presentWidth), static_cast<int>(presentHeight), 1,
                                    PIXELFORMAT_UNCOMPRESSED_R8G8B8};
        buzz_present::present(drawTexture, srcWidth, srcHeight, aspect); // PS2X_PRESENT_FILTER, _SHARP, _SIZE
        if (m_debugUiInitialized && m_debugUiDrawCallback)
        {
            m_debugUiDrawCallback(*this, m_debugUiUserData);
        }
        EndDrawing();
#if defined(__linux__)
        if (s_runnerLean)
        {
            const int64_t period = 1000000000LL / std::max(1u, presentationRate);
            int64_t next = presentDeadline.tv_sec * 1000000000LL + presentDeadline.tv_nsec + period;
            timespec now{};
            clock_gettime(CLOCK_MONOTONIC, &now);
            const int64_t nowNs = now.tv_sec * 1000000000LL + now.tv_nsec;
            if (next < nowNs - period) // more than a frame late (window moved, breakpoint): restart from now
                next = nowNs;
            presentDeadline.tv_sec = static_cast<time_t>(next / 1000000000LL);
            presentDeadline.tv_nsec = static_cast<long>(next % 1000000000LL);
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &presentDeadline, nullptr) == EINTR)
            {
            }
        }
#endif

        if (WindowShouldClose())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
    }

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    UnloadTexture(frameTex);
    CloseWindow();

    RUNTIME_LOG("[run] exiting loop");
}

// buzz-native: call counter for guest functions bound to runtime stubs (wrappers patched by tools/sync_output.py).
// PS2X_STUB_TRACE=1 prints the first 30 calls of each stub in order, then a summary of the busiest stubs every 10 s.
#include <atomic>
#include <chrono>
#include <map>
void buzzTraceStub(const char *name, uint32_t address, uint32_t ra);
// Called by every generated wrapper of a guest function bound to a runtime stub (tools/sync_output.py). A native
// stub returns instantly, but on a real EE a syscall / library call costs hundreds of cycles; without charging
// them, guest loops that yield or poll semaphores burn host time while PS2 time (and VBlank) barely advances.
// PS2X_STUB_CYCLES overrides the cost (default 400).
void buzzStubHook(PS2Runtime *runtime, const char *name, uint32_t address, uint32_t ra)
{
    static const uint32_t cycles = []
    {
        const char *env = std::getenv("PS2X_STUB_CYCLES");
        return env ? static_cast<uint32_t>(std::atol(env)) : 400u;
    }();
    if (cycles != 0u && runtime)
        runtime->eeScheduler().accountCycles(cycles);
    buzzTraceStub(name, address, ra);
}

void buzzTraceStub(const char *name, uint32_t address, uint32_t ra)
{
    static const bool enabled = std::getenv("PS2X_STUB_TRACE") != nullptr;
    if (!enabled)
        return;
    static std::mutex mutex;
    static std::map<std::string, uint64_t> counts, lastCounts;
    static std::map<std::pair<std::string, uint32_t>, uint64_t> callers;
    static auto start = std::chrono::steady_clock::now();
    static auto lastSummary = start;
    std::lock_guard<std::mutex> lock(mutex);
    const auto now = std::chrono::steady_clock::now();
    const double t = std::chrono::duration<double>(now - start).count();
    const uint64_t n = ++counts[name];
    ++callers[{name, ra}];
    if (n <= 30u)
        std::fprintf(stderr, "[stub %8.3f] %s@0x%x #%llu ra=0x%x\n", t, name, address, static_cast<unsigned long long>(n), ra);
    if (now - lastSummary > std::chrono::seconds(10))
    {
        lastSummary = now;
        std::fprintf(stderr, "[stub-summary %.0fs]", t);
        for (const auto &[stub, count] : counts)
            if (count != lastCounts[stub])
                std::fprintf(stderr, " %s+%llu", stub.c_str(), static_cast<unsigned long long>(count - lastCounts[stub]));
        std::fprintf(stderr, "\n[stub-callers %.0fs]", t);
        std::vector<std::pair<uint64_t, std::pair<std::string, uint32_t>>> top;
        for (const auto &[key, count] : callers)
            top.push_back({count, key});
        std::sort(top.rbegin(), top.rend());
        for (size_t i = 0; i < top.size() && i < 8; ++i)
            std::fprintf(stderr, " %s<-0x%x:%llu", top[i].second.first.c_str(), top[i].second.second,
                         static_cast<unsigned long long>(top[i].first));
        std::fprintf(stderr, "\n");
        callers.clear();
        lastCounts = counts;
    }
}

// buzz-native: PS2X_PROFILE=seconds -> SIGPROF sampling profiler (1 ms of CPU time). After that many seconds the
// interrupted host PCs are written to ps2_profile.txt as "offset count" (offset from the executable's load base);
// resolve them with: addr2line -f -C -e ps2EntryRunner <offsets>.
#include <atomic>
#include <csignal>
#include <dlfcn.h>
#include "runtime/ps2_platform.h"
#include <filesystem>
#include <time.h>
#include <fstream>
#include <sys/time.h>
#include <thread>
#include <ucontext.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_map>
namespace
{
    constexpr size_t kProfileSamples = 1u << 20;
    uintptr_t g_profilePcs[kProfileSamples];
    uintptr_t g_profileCallers[kProfileSamples][3];
    int g_profileTids[kProfileSamples];
    std::atomic<size_t> g_profileCount{0};
    // PS2X_PROFILE_STACKS=1: full backtraces (8 frames) for the first kProfileStackSamples samples
    constexpr size_t kProfileStackSamples = 1u << 17;
    void *g_profileStacks[kProfileStackSamples][8];
    int g_profileStackDepth[kProfileStackSamples];
    bool g_profileWantStacks = false;

    void buzzProfileHandler(int, siginfo_t *, void *context)
    {
        const size_t i = g_profileCount.fetch_add(1, std::memory_order_relaxed);
        if (i < kProfileSamples)
        {
#if defined(__aarch64__)
            const auto &mc = static_cast<ucontext_t *>(context)->uc_mcontext;
            g_profilePcs[i] = static_cast<uintptr_t>(mc.pc);
            // the link register first: a leaf function's return address is not on the stack
            const uintptr_t *sp = reinterpret_cast<const uintptr_t *>(mc.sp);
#elif defined(__arm__)
            const auto &mc = static_cast<ucontext_t *>(context)->uc_mcontext;
            g_profilePcs[i] = static_cast<uintptr_t>(mc.arm_pc);
            const uintptr_t *sp = reinterpret_cast<const uintptr_t *>(mc.arm_sp);
#else
            const auto &regs = static_cast<ucontext_t *>(context)->uc_mcontext.gregs;
            g_profilePcs[i] = static_cast<uintptr_t>(regs[REG_RIP]);
            // stack words near RSP: for leaf library functions one of them is the return address into the runtime
            const uintptr_t *sp = reinterpret_cast<const uintptr_t *>(regs[REG_RSP]);
#endif
            g_profileTids[i] = static_cast<int>(syscall(SYS_gettid));
            for (int k = 0; k < 3; ++k)
                g_profileCallers[i][k] = sp[k];
#if defined(__aarch64__)
            g_profileCallers[i][0] = static_cast<uintptr_t>(mc.regs[30]);
#elif defined(__arm__)
            g_profileCallers[i][0] = static_cast<uintptr_t>(mc.arm_lr);
#endif
            if (g_profileWantStacks && i < kProfileStackSamples)
                g_profileStackDepth[i] = backtrace(g_profileStacks[i], 8);
        }
    }

    struct BuzzProfiler
    {
        BuzzProfiler()
        {
            const char *env = std::getenv("PS2X_PROFILE");
            if (!env)
                return;
            const int seconds = std::max(1, std::atoi(env));
            if (std::getenv("PS2X_PROFILE_STACKS"))
            {
                void *warm[2];
                backtrace(warm, 2); // loads libgcc's unwinder outside the signal handler
                g_profileWantStacks = true;
            }
            struct sigaction action{};
            action.sa_sigaction = &buzzProfileHandler;
            action.sa_flags = SA_SIGINFO | SA_RESTART;
            sigaction(SIGPROF, &action, nullptr);
            // PS2X_PROFILE_DELAY=seconds: start sampling later (e.g. once the 3D menu is reached)
            const char *delayEnv = std::getenv("PS2X_PROFILE_DELAY");
            const int delay = delayEnv ? std::max(0, std::atoi(delayEnv)) : 0;
            std::thread([seconds, delay]
                        {
                std::this_thread::sleep_for(std::chrono::seconds(delay));
                // PS2X_PROFILE_WALL=1: wall-clock samples of GameThread only (blocked time included)
                timer_t wallTimer{};
                bool wall = false;
                if (std::getenv("PS2X_PROFILE_WALL"))
                {
                    pid_t target = 0;
                    // PS2X_PROFILE_WALL=<thread name> samples that thread instead (e.g. GsWorker)
                    const std::string wanted = std::string(std::getenv("PS2X_PROFILE_WALL")) == "1"
                                                   ? std::string("GameThread")
                                                   : std::string(std::getenv("PS2X_PROFILE_WALL"));
                    for (const auto &entry : std::filesystem::directory_iterator("/proc/self/task"))
                    {
                        std::ifstream comm(entry.path() / "comm");
                        std::string name;
                        std::getline(comm, name);
                        if (name == wanted && target == 0)
                            target = static_cast<pid_t>(std::stoi(entry.path().filename().string()));
                    }
                    sigevent sev{};
                    sev.sigev_notify = SIGEV_THREAD_ID;
                    sev.sigev_signo = SIGPROF;
                    sev._sigev_un._tid = target;
                    if (target != 0 && timer_create(CLOCK_MONOTONIC, &sev, &wallTimer) == 0)
                    {
                        itimerspec spec{};
                        spec.it_interval.tv_nsec = 1000000;
                        spec.it_value.tv_nsec = 1000000;
                        timer_settime(wallTimer, 0, &spec, nullptr);
                        wall = true;
                        std::fprintf(stderr, "[profile] wall-clock sampling of GameThread tid %d\n", target);
                    }
                }
                if (!wall)
                {
                    itimerval timer{};
                    timer.it_interval.tv_usec = 1000;
                    timer.it_value.tv_usec = 1000;
                    setitimer(ITIMER_PROF, &timer, nullptr);
                }
                std::this_thread::sleep_for(std::chrono::seconds(seconds));
                if (wall)
                    timer_delete(wallTimer);
                itimerval off{};
                setitimer(ITIMER_PROF, &off, nullptr);
                Dl_info info{};
                dladdr(reinterpret_cast<void *>(&buzzProfileHandler), &info);
                const uintptr_t base = reinterpret_cast<uintptr_t>(info.dli_fbase);
                std::unordered_map<uintptr_t, size_t> counts;
                const size_t n = std::min(g_profileCount.load(), kProfileSamples);
                std::unordered_map<int, size_t> perThread;
                // PS2X_PROFILE_THREAD=<name>: only that thread's samples are resolved (CPU time, unlike _WALL)
                const char *onlyThread = std::getenv("PS2X_PROFILE_THREAD");
                std::unordered_map<int, bool> keep;
                const bool wantCallers = std::getenv("PS2X_PROFILE_CALLERS") != nullptr;
                std::map<std::pair<uintptr_t, uintptr_t>, size_t> pairs;
                std::unordered_map<int, std::unordered_map<uintptr_t, size_t>> perTid;
                for (size_t i = 0; i < n; ++i)
                {
                    ++perThread[g_profileTids[i]];
                    if (onlyThread)
                    {
                        auto found = keep.find(g_profileTids[i]);
                        if (found == keep.end())
                        {
                            char name[64] = "?";
                            std::ifstream comm("/proc/self/task/" + std::to_string(g_profileTids[i]) + "/comm");
                            comm.getline(name, sizeof(name));
                            found = keep.emplace(g_profileTids[i], std::string(name) == onlyThread).first;
                        }
                        if (!found->second)
                            continue;
                    }
                    ++counts[g_profilePcs[i] - base];
                    // PS2X_PROFILE_CALLERS=1: also the first stack word that points into the executable, to
                    // charge the memory helpers (Ps2FastRead32, ...) to the guest function that called them
                    if (wantCallers)
                        for (int k = 0; k < 3; ++k)
                            if (g_profileCallers[i][k] >= base + 0x17000u && g_profileCallers[i][k] < base + 0x8000000u)
                            {
                                ++pairs[{g_profilePcs[i] - base, g_profileCallers[i][k] - base}];
                                break;
                            }
                    if (onlyThread)
                        ++perTid[g_profileTids[i]][g_profilePcs[i] - base];
                }
                // several threads share the name (ps2EntryRunner): one ps2_profile.TID.txt each, same format
                if (perTid.size() > 1)
                    for (const auto &[tid, pcs] : perTid)
                    {
                        std::ofstream one("ps2_profile." + std::to_string(tid) + ".txt");
                        one << "thread " << tid << " " << onlyThread << " " << perThread[tid] << "\n";
                        std::unordered_map<std::string, size_t> oneLibs;
                        for (const auto &[pc, count] : pcs)
                        {
                            Dl_info pcInfo{};
                            if (dladdr(reinterpret_cast<void *>(pc + base), &pcInfo) && pcInfo.dli_fbase != info.dli_fbase && pcInfo.dli_fname)
                                oneLibs[std::string(pcInfo.dli_fname) + ":" + (pcInfo.dli_sname ? pcInfo.dli_sname : "?")] += count;
                            else
                                one << std::hex << pc << " " << std::dec << count << "\n";
                        }
                        for (const auto &[name, count] : oneLibs)
                            one << "lib " << count << " " << name << "\n";
                    }
                std::ofstream out("ps2_profile.txt");
                for (const auto &[tid, count] : perThread)
                {
                    char name[64] = "?";
                    std::ifstream comm("/proc/self/task/" + std::to_string(tid) + "/comm");
                    comm.getline(name, sizeof(name));
                    out << "thread " << tid << " " << name << " " << count << "\n";
                }
                std::unordered_map<std::string, size_t> libs;
                for (const auto &[pc, count] : counts)
                {
                    Dl_info pcInfo{};
                    const bool inExe = dladdr(reinterpret_cast<void *>(pc + base), &pcInfo) && pcInfo.dli_fbase == info.dli_fbase;
                    if (inExe || !pcInfo.dli_fname)
                        out << std::hex << pc << " " << std::dec << count << "\n";
                    else
                        libs[std::string(pcInfo.dli_fname) + ":" + (pcInfo.dli_sname ? pcInfo.dli_sname : "?")] += count;
                }
                for (const auto &[name, count] : libs)
                    out << "lib " << count << " " << name << "\n";
                // callers (return addresses into the executable) of samples taken outside it
                std::unordered_map<uintptr_t, size_t> callers;
                const uintptr_t exeEnd = base + 0x8000000u;
                for (size_t i = 0; i < n; ++i)
                {
                    if (g_profilePcs[i] >= base && g_profilePcs[i] < exeEnd)
                        continue;
                    for (int k = 0; k < 3; ++k)
                        if (g_profileCallers[i][k] >= base + 0x17000u && g_profileCallers[i][k] < exeEnd)
                        {
                            ++callers[g_profileCallers[i][k] - base];
                            break;
                        }
                }
                for (const auto &[pc, count] : callers)
                    out << "caller " << std::hex << pc << " " << std::dec << count << "\n";
                for (const auto &[key, count] : pairs)
                    out << "pair " << std::hex << key.first << " " << key.second << " " << std::dec << count << "\n";
                if (g_profileWantStacks)
                {
                    std::ofstream stacks("ps2_profile_stacks.txt");
                    for (size_t i = 0; i < std::min(n, kProfileStackSamples); ++i)
                    {
                        stacks << std::dec << g_profileTids[i] << ' ' << std::hex;
                        for (int k = 0; k < g_profileStackDepth[i]; ++k)
                            stacks << (reinterpret_cast<uintptr_t>(g_profileStacks[i][k]) - base) << ' ';
                        stacks << '\n';
                    }
                }
                std::fprintf(stderr, "[profile] %zu samples written to ps2_profile.txt\n", n); })
                .detach();
        }
    } g_buzzProfiler;
}

// buzz-native: Buzz! game-specific overrides, for every game with an address profile (game_profile.h): the reference
// game (SCES-553.86) and the other games of the same engine (games/<ELF>.profile).
#include "game_overrides.h"
namespace
{
    // Video player ring (ring + 0x48): buzz.videoRingAdvance (FUN_002d1f48 in SCES-553.86)(ring, n) is called by the demux stream callback after it
    // copied n bytes of video stream into the ring. On a PS2 the bytes are later DMA'd to the IPU by the
    // sceMpegCbNodata callback, which frees the ring. The native sceMpeg decoder consumes the demuxed data
    // directly and never calls that callback, so the ring filled up and the player hung at the end of the
    // longer videos (waiting for 4 free bytes to append the end code). Count the bytes but keep the ring empty.
    void buzzVideoRingAdvance(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t ring = getRegU32(ctx, 4) & 0x1FFFFFFu;
        const int64_t bytes = static_cast<int32_t>(getRegU32(ctx, 5));
        int64_t total = 0;
        std::memcpy(&total, rdram + ring + 0x48, sizeof(total));
        total += bytes;
        std::memcpy(rdram + ring + 0x48, &total, sizeof(total));
        ctx->pc = getRegU32(ctx, 31);
    }

    // buzz.setDisplayType (FUN_0023aaf8)(type) stores the display type (buzz.displayType) (0 = PAL, 1 = NTSC) that the boot script sets with
    // SetDisplayTypeName("PAL"). The PAL build keeps the NTSC code paths: the game picks the GS mode
    // (SetGsCrt 2, 640x448) and its tick rates (60 instead of 50 per second) from this type. Pinning it
    // to NTSC runs the game at 60 Hz at its normal speed. PS2X_NTSC=0 keeps the PAL build.
    uint32_t g_displayType = 0; // buzz.displayType
    void buzzSetDisplayType(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t ntsc = 1u;
        std::memcpy(rdram + g_displayType, &ntsc, sizeof(ntsc));
        ctx->pc = getRegU32(ctx, 31);
    }

    // PS2X_FPS30=1 (off by default): 30 images per second, the game keeps its 60 Hz pace.
    // Everything in the game counts frames (fixed step of 1 / 60 s, loadings and waits in frames), so the logic
    // must still run 60 times per second: the main loop (FUN_00105640) runs unchanged, but its two render calls,
    // buzz.beginRender (FUN_0023ab18: clear, camera begin) and buzz.endRender (FUN_0023ac00: scene render, camera end,
    // flip), are skipped every other pass. The guest VBlank stays at 60 Hz; RenderWare's VBlank handler
    // (rwDMAVSYNCHandler) only flips once its VBlank count reaches rwDMAMinVsyncCnt (gp - 0x78c4 in SCES-553.86, a
    // byte the game leaves at 0): 2 makes every rendered frame last two VBlanks, so two logic passes fit in each.
    uint32_t g_rwDmaMinVsyncCnt = 0; // rw.rwDMAMinVsyncCnt
    // PS2X_FPS30_AB=N (measurement): 30 then 60 images per second alternately, N seconds each, within one scene;
    // the state in use goes to buzz::g_fps30Active (fps30 column of PS2X_MALI_COUNTERS)
    PS2Runtime::RecompiledFunction g_fps30Begin = nullptr, g_fps30End = nullptr;
    bool g_fps30Skip = false;
    int g_fps30AbSeconds = 0;

    void buzzFps30BeginRender(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        bool on = true;
        if (g_fps30AbSeconds > 0)
        {
            static const auto s_start = std::chrono::steady_clock::now();
            on = (std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - s_start).count() / g_fps30AbSeconds) % 2 != 0;
        }
        buzz::g_fps30Active.store(on ? 1 : 0, std::memory_order_relaxed);
        rdram[g_rwDmaMinVsyncCnt] = on ? 2u : 0u;
        g_fps30Skip = on && !g_fps30Skip;
        if (g_fps30Skip)
            ctx->pc = getRegU32(ctx, 31);
        else
            g_fps30Begin(rdram, ctx, runtime);
    }

    void buzzFps30EndRender(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_fps30Skip)
            ctx->pc = getRegU32(ctx, 31);
        else
            g_fps30End(rdram, ctx, runtime);
    }

    void applyBuzzOverrides(PS2Runtime &runtime)
    {
        if (!gameprofile::known())
            return; // no address profile for this game (message from gameprofile::select)
        if (gameprofile::require("video ring", {"buzz.videoRingAdvance"}))
            runtime.replaceFunction(gameprofile::addr("buzz.videoRingAdvance"), &buzzVideoRingAdvance);
        const char *ntsc = std::getenv("PS2X_NTSC");
        bool ntscOn = !ntsc || std::atoi(ntsc) != 0;
        if (ntscOn && gameprofile::require("PS2X_NTSC", {"buzz.setDisplayType", "buzz.displayType"}))
        {
            g_displayType = gameprofile::addr("buzz.displayType");
            runtime.replaceFunction(gameprofile::addr("buzz.setDisplayType"), &buzzSetDisplayType);
        }
        else
            ntscOn = false;
        const char *fps30 = std::getenv("PS2X_FPS30");
        g_fps30AbSeconds = std::getenv("PS2X_FPS30_AB") ? std::max(0, std::atoi(std::getenv("PS2X_FPS30_AB"))) : 0;
        if (((fps30 && std::atoi(fps30) != 0) || g_fps30AbSeconds > 0) && ntscOn &&
            gameprofile::require("PS2X_FPS30", {"buzz.beginRender", "buzz.endRender", "rw.rwDMAMinVsyncCnt"}))
        {
            const uint32_t begin = gameprofile::addr("buzz.beginRender"), end = gameprofile::addr("buzz.endRender");
            g_rwDmaMinVsyncCnt = gameprofile::addr("rw.rwDMAMinVsyncCnt");
            g_fps30Begin = runtime.lookupFunction(begin);
            g_fps30End = runtime.lookupFunction(end);
            if (g_fps30Begin && g_fps30End)
            {
                runtime.replaceFunction(begin, &buzzFps30BeginRender);
                runtime.replaceFunction(end, &buzzFps30EndRender);
                std::fprintf(stderr, "[buzz] PS2X_FPS30: 30 images per second (logic at 60 Hz, one pass in two rendered)\n");
            }
        }
        // Buzz's own memory manager starts right after .bss, where the runtime put its guest heap: native MPEG
        // callback blocks overwrote the game's singletons (hang after the intro). Keep runtime allocations in
        // the unused EE-kernel range instead.
        buzz::g_pinnedHeapBase = 0x00080000u;
        buzz::g_pinnedHeapLimit = 0x00100000u;
        runtime.configureGuestHeap(0x00080000u, 0x00100000u);
        buzz::rwtrace::install(runtime); // PS2X_RWTRACE
        buzz::rwhooks::install(runtime); // PS2X_RWGPU=2
        buzz::rwtextures::install(runtime); // PS2X_RWTEXSTAT=1
        buzz::rwraster::install(runtime); // PS2X_RWRASTER=1
        buzz::rwcpu::install(runtime);    // PS2X_RWCPU=1
        buzz::rwwait::install(runtime); // PS2X_WAIT_BLOCK=1
        std::fprintf(stderr, "[buzz] game overrides applied (video ring%s)\n", ntscOn ? ", NTSC 60 Hz" : "");
    }
}
// every ELF: applyBuzzOverrides returns at once without an address profile (gameprofile::known)
PS2_REGISTER_GAME_OVERRIDE("Buzz! (address profile)", "", 0u, 0u, &applyBuzzOverrides)
