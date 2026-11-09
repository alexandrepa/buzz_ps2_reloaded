#include <cstdlib>
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "ps2_log.h"
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <deque>
#include <map>
#include <condition_variable>
#include <functional>
#include <thread>
#include <pthread.h>
#include <chrono>
#include "runtime/ps2_simd.h"
#include "runtime/ps2_platform.h"
#include <tuple>

namespace buzz { const std::atomic<uint64_t> *g_gsVsyncTick = nullptr; std::atomic<uint64_t> g_gsDrainNs{0}; std::atomic<uint64_t> g_gsBusyNs{0}; extern std::atomic<uint64_t> g_gsFinishCount; }

namespace
{
    // buzz-native: PS2X_GS_STATS=1 prints rasterizer workload every 120 VBlanks
    struct GsStats
    {
        bool enabled = std::getenv("PS2X_GS_STATS") != nullptr;
        uint64_t lastTick = 0;
        uint64_t tris = 0, sprites = 0, bboxPixels = 0, insidePixels = 0, spritePixels = 0, texturedPixels = 0;
        std::atomic<uint64_t> spanPixels{0}, coveredPixels{0}, parallelTris{0};
        uint64_t batches = 0, batchedDraws = 0, flushByKind[5] = {}, flushByHazard = 0;
        // (fbp, fpsm, tme, abe, ztst|zmsk<<2, fbw) -> {triangles, bbox, inside}
        std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>, std::array<uint64_t, 3>> byState;
        uint32_t dumps = 0;
        void maybePrint()
        {
            if (!enabled || !buzz::g_gsVsyncTick)
                return;
            const uint64_t tick = buzz::g_gsVsyncTick->load(std::memory_order_relaxed);
            if (tick < lastTick + 120u)
                return;
            const double n = static_cast<double>(tick - lastTick);
            std::fprintf(stderr, "[gs-stats] per VBlank: tris=%.0f (parallel %.0f) bbox=%.0f span=%.0f covered=%.0f sprites=%.0f spritePx=%.0f\n",
                         tris / n, parallelTris.exchange(0) / n, bboxPixels / n, spanPixels.exchange(0) / n,
                         coveredPixels.exchange(0) / n, sprites / n, spritePixels / n);
            std::fprintf(stderr, "[gs-stats] batches=%.0f draws=%.0f flush: draw=%.0f clut=%.0f transfer=%.0f upload=%.0f texflush=%.0f hazard=%.0f\n",
                         batches / n, batchedDraws / n, flushByKind[0] / n, flushByKind[1] / n, flushByKind[2] / n,
                         flushByKind[3] / n, flushByKind[4] / n, flushByHazard / n);
            batches = batchedDraws = flushByHazard = 0;
            for (uint64_t &count : flushByKind)
                count = 0;
            if (tris / n > 800.0 && dumps++ < 6)
            {
                for (const auto &[k, v] : byState)
                    if (v[1] / n > 100000.0)
                        std::fprintf(stderr, "[gs-stats]   fbp=%u psm=%u tme=%u abe=%u ztst=%u zmsk=%u fbw=%u tris=%.0f bbox=%.0f inside=%.0f\n",
                                     std::get<0>(k), std::get<1>(k), std::get<2>(k), std::get<3>(k), std::get<4>(k) & 3u,
                                     std::get<4>(k) >> 2, std::get<5>(k), v[0] / n, v[1] / n, v[2] / n);
            }
            byState.clear();
            lastTick = tick;
            tris = sprites = bboxPixels = insidePixels = spritePixels = texturedPixels = 0;
        }
    } g_gsStats;

    // buzz-native: big triangles are rasterized by several threads, each taking interleaved bands of rows. A
    // triangle is finished before the next one starts and every pixel belongs to one row, so the result is the
    // same as the serial rasterizer. PS2X_GS_THREADS=N (1 = serial).
    std::atomic<uint32_t> g_texCacheGeneration{0};
    thread_local GSMem::TexturePageCache *t_texCache = nullptr;

    // buzz-native batch mode (async GS): every pool thread draws the whole batch of primitives in order but only
    // the rows of its own interleaved 4-row bands, so each pixel still sees the primitives in submission order.
    constexpr int kBandRows = 4;      // rasterRowsParallel's bands for one big primitive
    thread_local int t_bandPart = -1; // -1: not in a batch (all rows); otherwise only rows [t_rowFrom, t_rowTo]
    thread_local int t_bandParts = 1;
    thread_local int t_rowFrom = 0;
    thread_local int t_rowTo = -1;
    // CLUT seen by the primitive being drawn when a batch spans CLUT loads (nullptr: the live m_clut)
    thread_local const uint16_t *t_clut = nullptr;
    // batch mode: the batch's rows are cut in bands of 2^g_bandShift rows (PS2X_GS_BAND) that the pool threads take
    // one at a time; a thread draws, in order, every primitive of the batch that reaches its band
    const int g_bandShift = []
    {
        const int rows = std::getenv("PS2X_GS_BAND") ? std::atoi(std::getenv("PS2X_GS_BAND")) : 4;
        int shift = 0;
        while ((2 << shift) <= rows && shift < 6)
            ++shift;
        return shift;
    }();
    inline bool ownsRow(int y)
    {
        return t_bandPart < 0 || (y >= t_rowFrom && y <= t_rowTo);
    }

    // buzz-native: with PS2X_PIN_GAME the GS threads avoid CPUs 0-1 (the EE thread's physical core)
    inline void avoidGameCore()
    {
        const char *pin = std::getenv("PS2X_PIN_GAME");
        if (!pin || std::atoi(pin) == 0)
            return;
        cpu_set_t set;
        CPU_ZERO(&set);
        const unsigned count = std::max(3u, std::thread::hardware_concurrency());
        for (unsigned cpu = 2; cpu < count; ++cpu)
            CPU_SET(cpu, &set);
        pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
    }

    class RasterPool
    {
    public:
        static RasterPool &instance()
        {
            static RasterPool pool;
            return pool;
        }

        int parts() const { return static_cast<int>(m_threads.size()) + 1; }

        // Runs job(part) for part in [0, parts()); part 0 on the calling thread.
        template <typename Job>
        void run(const Job &job)
        {
            if (m_threads.empty())
            {
                job(0);
                return;
            }
            // same SSE rounding/flush mode as the caller (the VU1 runs with round-toward-zero while it kicks
            // PATH1 geometry), otherwise interpolated colors and depths differ in the last bit
            const unsigned csr = _mm_getcsr();
            const uint16_t *clut = t_clut;
            m_job = [&job, csr, clut](int part)
            {
                const unsigned saved = _mm_getcsr();
                _mm_setcsr(csr);
                t_clut = clut;
                job(part);
                t_clut = nullptr;
                _mm_setcsr(saved);
            };
            m_remaining.store(static_cast<int>(m_threads.size()), std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_generation.fetch_add(1u, std::memory_order_release);
            }
            m_cv.notify_all();
            job(0);
            while (m_remaining.load(std::memory_order_acquire) != 0)
                _mm_pause();
        }

    private:
        RasterPool()
        {
            const char *env = std::getenv("PS2X_GS_THREADS");
            const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
            int count = env ? std::atoi(env) : static_cast<int>(std::min(8u, std::max(1u, hw / 2u)));
            count = std::clamp(count, 1, 32);
            for (int i = 1; i < count; ++i)
                m_threads.emplace_back([this, i] { worker(i); });
        }

        ~RasterPool()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stop = true;
                m_generation.fetch_add(1u, std::memory_order_release);
            }
            m_cv.notify_all();
            for (std::thread &thread : m_threads)
                thread.join();
        }

        void worker(int part)
        {
            pthread_setname_np(pthread_self(), "GsRaster"); avoidGameCore();
            GSMem::TexturePageCache cache;
            uint32_t cacheGeneration = g_texCacheGeneration.load();
            t_texCache = &cache;
            uint32_t seen = 0u; // the generation at construction: a job posted before this thread runs is not missed
            for (;;)
            {
                // spin briefly (rasterization comes in bursts), then sleep
                static const int s_spinLimit = std::getenv("PS2X_GS_SPIN") ? std::atoi(std::getenv("PS2X_GS_SPIN")) : 20000;
                uint32_t current = seen;
                for (int spin = 0; spin < s_spinLimit && (current = m_generation.load(std::memory_order_acquire)) == seen; ++spin)
                    _mm_pause();
                if (current == seen)
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_cv.wait(lock, [&] { return m_generation.load(std::memory_order_acquire) != seen; });
                    current = m_generation.load(std::memory_order_acquire);
                }
                seen = current;
                if (m_stop)
                    return;
                const uint32_t texGeneration = g_texCacheGeneration.load(std::memory_order_acquire);
                if (texGeneration != cacheGeneration)
                {
                    cache.Invalidate();
                    cacheGeneration = texGeneration;
                }
                m_job(part);
                m_remaining.fetch_sub(1, std::memory_order_acq_rel);
            }
        }

        std::vector<std::thread> m_threads;
        std::function<void(int)> m_job;
        std::atomic<uint32_t> m_generation{0};
        std::atomic<int> m_remaining{0};
        std::mutex m_mutex;
        std::condition_variable m_cv;
        bool m_stop = false;
    };

    // Rows [y0, y1] of a primitive whose pixels each belong to one row: big ones are split in interleaved
    // 4-row bands over the raster pool (same result as the serial loop).
    template <typename RowFn>
    void rasterRowsParallel(int x0, int y0, int x1, int y1, const RowFn &row)
    {
        constexpr int64_t kParallelMinPixels = 12000;
        if (t_bandPart >= 0)
        {
            // batch mode: the band this thread is drawing only
            const int to = std::min(y1, t_rowTo);
            for (int y = std::max(y0, t_rowFrom); y <= to; ++y)
                row(y);
            return;
        }
        RasterPool &pool = RasterPool::instance();
        const int64_t pixels = static_cast<int64_t>(x1 - x0 + 1) * static_cast<int64_t>(y1 - y0 + 1);
        if (pool.parts() > 1 && pixels >= kParallelMinPixels && y1 - y0 + 1 >= 2 * kBandRows)
        {
            const int parts = pool.parts();
            pool.run([&](int part)
                     {
                for (int band = y0 + part * kBandRows; band <= y1; band += parts * kBandRows)
                    for (int y = band; y < band + kBandRows && y <= y1; ++y)
                        row(y); });
        }
        else
        {
            for (int y = y0; y <= y1; ++y)
                row(y);
        }
    }
}

using namespace GSInternal;

namespace
{
    float fabsQ(float q)
    {
        return (std::fabs(q) > 1.0e-8f) ? q : 1.0f;
    }

    u16 Rgba8888ToRgba5551(u32 c)
    {
        uint32_t r = ((c >> 0) & 0xFF) >> 3;
        uint32_t g = ((c >> 8) & 0xFF) >> 3;
        uint32_t b = ((c >> 16) & 0xFF) >> 3;
        uint32_t a = ((c >> 24) & 0xFF) >> 7;

        return (r | (g << 5) | (b << 10) | (a << 15));
    }

    u32 Rgba5551ToRgba8888(u16 c)
    {
        u32 r = ((c >> 0) & 0x1F) << 3;
        u32 g = ((c >> 5) & 0x1F) << 3;
        u32 b = ((c >> 10) & 0x1F) << 3;
        u32 a = ((c >> 15) & 0x01) << 7;

        return (r | (g << 8) | (b << 16) | (a << 24));
    }

    u32 pack32(u8 r, u8 g, u8 b, u8 a)
    {
        return static_cast<u32>(r) | (g << 8) | (b << 16) | (a << 24);
    }

    uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
    {
        if (psm == GS_PSM_CT32)
            return texel;

        const uint8_t r = static_cast<uint8_t>(texel & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
        const bool rgbZero = r == 0u && g == 0u && b == 0u;
        uint8_t a = static_cast<uint8_t>((texel >> 24) & 0xFFu);

        switch (psm)
        {
        case GS_PSM_CT24:
            a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            if ((a & 0x80u) != 0u)
                a = texa.ta1;
            else
                a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        default:
            break;
        }

        return (texel & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
    }

    uint32_t addrPSMCT16Family(uint32_t basePtr, uint32_t width, uint8_t psm, uint32_t x, uint32_t y)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
            return GSPSMCT16::addrPSMCT16(basePtr, width, x, y);
        case GS_PSM_CT16S:
            return GSPSMCT16::addrPSMCT16S(basePtr, width, x, y);
        case GS_PSM_Z16:
            return GSPSMCT16::addrPSMZ16(basePtr, width, x, y);
        case GS_PSM_Z16S:
            return GSPSMCT16::addrPSMZ16S(basePtr, width, x, y);
        default:
            return 0u;
        }
    }

    std::atomic<uint32_t> s_debugPrimitiveCount{0};
    std::atomic<uint32_t> s_debugPixelCount{0};
    std::atomic<uint32_t> s_debugContext1PrimitiveCount{0};
    std::atomic<uint32_t> s_debugFbp150PixelCount{0};

    int wrapTextureCoordinate(int coordinate,
                              int textureSize,
                              uint8_t mode,
                              uint16_t regionMin,
                              uint16_t regionMax)
    {
        switch (mode & 0x3u)
        {
        case 0: // REPEAT
            return static_cast<int>(static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(textureSize - 1));
        case 1: // CLAMP
            return clampInt(coordinate, 0, textureSize - 1);
        case 2: // REGION_CLAMP
            return std::min(std::max(coordinate, static_cast<int>(regionMin)), static_cast<int>(regionMax));
        case 3: // REGION_REPEAT
            return static_cast<int>((static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(regionMin)) | static_cast<uint32_t>(regionMax));
        default:
            return coordinate;
        }
    }

    bool passesAlphaTest(uint64_t testReg, uint8_t alpha)
    {
        if ((testReg & 0x1u) == 0u)
            return true;

        const uint8_t atst = static_cast<uint8_t>((testReg >> 1) & 0x7u);
        const uint8_t aref = static_cast<uint8_t>((testReg >> 4) & 0xFFu);

        switch (atst)
        {
        case 0:
            return false;
        case 1:
            return true;
        case 2:
            return alpha < aref;
        case 3:
            return alpha <= aref;
        case 4:
            return alpha == aref;
        case 5:
            return alpha >= aref;
        case 6:
            return alpha > aref;
        case 7:
            return alpha != aref;
        default:
            return true;
        }
    }

    struct PixelWriteMask
    {
        bool writeRgb = true;
        bool writeAlpha = true;
        bool writeDepth = true;

        bool writesFramebuffer() const
        {
            return writeRgb || writeAlpha;
        }

        bool writesAnything() const
        {
            return writesFramebuffer() || writeDepth;
        }
    };

    PixelWriteMask classifyAlphaTest(uint64_t testReg, uint8_t alpha, uint8_t framePsm)
    {
        const bool pass = passesAlphaTest(testReg, alpha);
        if (pass)
            return {};

        // TEST.AFAIL controls what happens when the alpha comparison fails.
        switch (static_cast<uint8_t>((testReg >> 12) & 0x3u))
        {
        case 1: // FB_ONLY
            return {true, true, false};
        case 2: // ZB_ONLY
            return {false, false, true};
        case 3: // RGB_ONLY
            // RGB_ONLY is only distinct for RGBA32. The GS treats it as
            // FB_ONLY for RGB24 and RGBA16 framebuffers.
            if (framePsm == GS_PSM_CT32)
                return {true, false, false};
            return {true, true, false};
        case 0: // KEEP
        default:
            return {false, false, false};
        }
    }

    bool passesDestinationAlphaTest(uint64_t testReg, uint8_t framePsm, uint32_t rawFramebufferPixel)
    {
        const bool date = ((testReg >> 14) & 0x1u) != 0u;
        if (!date)
            return true;

        const bool datm = ((testReg >> 15) & 0x1u) != 0u;
        switch (framePsm)
        {
        case GS_PSM_CT32:
            return (((rawFramebufferPixel >> 31) & 0x1u) != 0u) == datm;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return (((rawFramebufferPixel >> 15) & 0x1u) != 0u) == datm;
        case GS_PSM_CT24:
            // RGB24 has no destination alpha, so DATE always passes.
            return true;
        default:
            return true;
        }
    }

    // buzz-native: WritePixel with everything that only depends on the draw decided once (DrawTriangle/DrawSprite
    // build one per primitive). write() must stay the same computation as GSCpuBackend::WritePixel.
    struct PixelWriter
    {
        using ReadFn = uint32_t (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);
        using WriteFn = void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
        uint8_t *vram = nullptr;
        ReadFn readFrame = nullptr, readDepth = nullptr;
        WriteFn writeFrame = nullptr, writeDepth = nullptr;
        int sx0 = 0, sx1 = 0, sy0 = 0, sy1 = 0;
        uint32_t fbp = 0, fbw = 1, fpsm = 0, zbp = 0, zpsm = 0, ztst = 0, fbmsk = 0;
        uint64_t test = 0;
        bool fge = false, abe = false, pabe = false, fba = false, zmask = false, frame16 = false, frameCT24 = false;
        bool dateNeedsRead = false, alphaTestOn = false;
        uint8_t fogR = 0, fogG = 0, fogB = 0, asel = 0, bsel = 0, csel = 0, dsel = 0, fix = 0;

        inline void write(int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog) const
        {
            if (x < sx0 || x > sx1 || y < sy0 || y > sy1)
                return;
            if (fge)
            {
                const uint32_t inverseFog = 255u - fog;
                const auto applyFog = [&](uint8_t input, uint8_t fogColor) -> uint8_t
                { return static_cast<uint8_t>(((static_cast<uint32_t>(fog) * input) >> 8) + ((inverseFog * fogColor) >> 8)); };
                r = applyFog(r, fogR);
                g = applyFog(g, fogG);
                b = applyFog(b, fogB);
            }
            const PixelWriteMask writeMask = alphaTestOn ? classifyAlphaTest(test, a, static_cast<uint8_t>(fpsm)) : PixelWriteMask{};
            if (!writeMask.writesAnything())
                return;
            const bool preserveDestinationAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;
            const bool frmw = dateNeedsRead || (writeMask.writesFramebuffer() && (fbmsk != 0u || abe || preserveDestinationAlpha));
            uint32_t rawFramebufferPixel = 0, fbrgba = 0;
            if (frmw)
            {
                rawFramebufferPixel = readFrame(vram, fbp, fbw, x, y);
                fbrgba = rawFramebufferPixel;
                if (frame16)
                    fbrgba = Rgba5551ToRgba8888(fbrgba);
                else if (frameCT24)
                    fbrgba |= 0x80000000u;
            }
            if (dateNeedsRead && !passesDestinationAlphaTest(test, static_cast<uint8_t>(fpsm), rawFramebufferPixel))
                return;
            switch (ztst)
            {
            case 0:
                return;
            case 1:
                break;
            case 2:
                if (!(static_cast<uint32_t>(z) >= readDepth(vram, zbp, fbw, x, y)))
                    return;
                break;
            default:
                if (!(static_cast<uint32_t>(z) > readDepth(vram, zbp, fbw, x, y)))
                    return;
                break;
            }
            if (writeMask.writesFramebuffer())
            {
                if (abe)
                {
                    const uint8_t dr = fbrgba & 0xFF, dg = (fbrgba >> 8) & 0xFF, db = (fbrgba >> 16) & 0xFF, da = (fbrgba >> 24) & 0xFF;
                    if (!(pabe && (a & 0x80u) == 0u))
                    {
                        const auto pick = [](uint8_t sel, int cs, int cd) -> int { return sel == 0 ? cs : sel == 1 ? cd : 0; };
                        const int cAlpha = (csel == 0) ? a : (csel == 1) ? da : fix;
                        r = clampU8(((pick(asel, r, dr) - pick(bsel, r, dr)) * cAlpha >> 7) + pick(dsel, r, dr));
                        g = clampU8(((pick(asel, g, dg) - pick(bsel, g, dg)) * cAlpha >> 7) + pick(dsel, g, dg));
                        b = clampU8(((pick(asel, b, db) - pick(bsel, b, db)) * cAlpha >> 7) + pick(dsel, b, db));
                    }
                }
                if (writeMask.writeAlpha && fba && fpsm != GS_PSM_CT24)
                    a = static_cast<uint8_t>(a | 0x80u);
                uint32_t pixel = pack32(r, g, b, a);
                if (fbmsk != 0u)
                    pixel = (pixel & ~fbmsk) | (fbrgba & fbmsk);
                if (preserveDestinationAlpha)
                    pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
                if (frame16)
                    pixel = Rgba8888ToRgba5551(pixel);
                writeFrame(vram, fbp, fbw, x, y, pixel);
            }
            if (writeMask.writeDepth && !zmask)
                writeDepth(vram, zbp, fbw, x, y, static_cast<uint32_t>(z));
        }
    };

    template <typename ReadTable, typename WriteTable>
    PixelWriter makePixelWriter(const GSDrawState &state, uint8_t *vram, const ReadTable &reads, const WriteTable &writes)
    {
        const auto &ctx = state.context;
        PixelWriter w;
        w.vram = vram;
        w.sx0 = ctx.scissor.x0;
        w.sx1 = ctx.scissor.x1;
        w.sy0 = ctx.scissor.y0;
        w.sy1 = ctx.scissor.y1;
        w.fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
        w.fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
        w.fpsm = ctx.frame.psm;
        w.zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
        w.zpsm = ctx.zbuf.psm;
        w.readFrame = reads[w.fpsm & 0x3Fu];
        w.writeFrame = writes[w.fpsm & 0x3Fu];
        w.readDepth = reads[w.zpsm & 0x3Fu];
        w.writeDepth = writes[w.zpsm & 0x3Fu];
        w.test = ctx.test;
        w.ztst = static_cast<uint32_t>((ctx.test >> 17) & 3u);
        w.alphaTestOn = (ctx.test & 0x1u) != 0u;
        w.dateNeedsRead = ((ctx.test >> 14) & 0x1u) != 0u &&
                          (w.fpsm == GS_PSM_CT32 || w.fpsm == GS_PSM_CT16 || w.fpsm == GS_PSM_CT16S);
        w.fge = state.prim.fge;
        w.fogR = state.fogR;
        w.fogG = state.fogG;
        w.fogB = state.fogB;
        w.abe = state.prim.abe;
        w.pabe = state.pabe;
        w.asel = static_cast<uint8_t>(ctx.alpha & 3u);
        w.bsel = static_cast<uint8_t>((ctx.alpha >> 2) & 3u);
        w.csel = static_cast<uint8_t>((ctx.alpha >> 4) & 3u);
        w.dsel = static_cast<uint8_t>((ctx.alpha >> 6) & 3u);
        w.fix = static_cast<uint8_t>((ctx.alpha >> 32) & 0xFFu);
        w.fba = (ctx.fba & 0x1ull) != 0ull;
        w.fbmsk = ctx.frame.fbmsk;
        w.zmask = ctx.zbuf.zmask;
        w.frame16 = bitsPerPixel(static_cast<uint8_t>(w.fpsm)) == 16;
        w.frameCT24 = w.fpsm == GS_PSM_CT24;
        return w;
    }

    struct TextureCombineResult
    {
        uint8_t r;
        uint8_t g;
        uint8_t b;
        uint8_t a;
    };

    TextureCombineResult combineTexture(const GSTex0Reg &tex,
                                        uint8_t vr,
                                        uint8_t vg,
                                        uint8_t vb,
                                        uint8_t va,
                                        uint8_t tr,
                                        uint8_t tg,
                                        uint8_t tb,
                                        uint8_t ta)
    {
        const bool textureHasAlpha = tex.tcc != 0u;
        TextureCombineResult out{tr, tg, tb, textureHasAlpha ? ta : va};

        switch (tex.tfx)
        {
        case 0: // MODULATE
            out.r = clampU8((tr * vr) >> 7);
            out.g = clampU8((tg * vg) >> 7);
            out.b = clampU8((tb * vb) >> 7);
            out.a = textureHasAlpha ? clampU8((ta * va) >> 7) : va;
            break;
        case 1: // DECAL
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        case 2: // HIGHLIGHT
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? clampU8(ta + va) : va;
            break;
        case 3: // HIGHLIGHT2
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? ta : va;
            break;
        default:
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        }

        return out;
    }

    uint32_t swizzleClutIndexCSM1(uint32_t index)
    {
        // CSM1 swaps address bits 3 and 4. Preserve the remaining bits:
        // 16-bit CLUTs expose a ninth address bit through CSA[4].
        return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
    }

    bool isFourBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    bool isEightBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    }
}

namespace
{
    static constexpr uint32_t kDefaultDisplayWidth = 640u;
    static constexpr uint32_t kDefaultDisplayHeight = 448u;
    static constexpr uint32_t kHostFrameWidth = 640u;
    static constexpr uint32_t kHostFrameHeight = 512u;

    uint16_t encodeFramePixelPSMCT16(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return static_cast<uint16_t>(((r >> 3) & 0x1Fu) |
                                     (((g >> 3) & 0x1Fu) << 5) |
                                     (((b >> 3) & 0x1Fu) << 10) |
                                     ((a >= 0x40u) ? 0x8000u : 0u));
    }

    void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);

        outWidth = (dw + 1u) / (magh + 1u);
        outHeight = dh + 1u;
        if (outWidth < 64u || outHeight < 64u)
        {
            outWidth = kDefaultDisplayWidth;
            outHeight = kDefaultDisplayHeight;
        }
        outWidth = std::min<uint32_t>(outWidth, kHostFrameWidth);
        outHeight = std::min<uint32_t>(outHeight, kHostFrameHeight);
    }

    GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
    {
        GSFrameReg frame{};
        frame.fbp = static_cast<uint32_t>(dispfb64 & 0x1FFu);
        frame.fbw = static_cast<uint32_t>((dispfb64 >> 9) & 0x3Fu);
        frame.psm = static_cast<uint8_t>((dispfb64 >> 15) & 0x1Fu);
        return frame;
    }

    struct GSDisplayReadOrigin
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
    };

    GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
        bool mmod = false;
        bool amod = false;
        bool slbg = false;
        uint8_t alp = 0u;
    };

    GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
            ((pmode64 >> 5) & 0x1ull) != 0ull,
            ((pmode64 >> 6) & 0x1ull) != 0ull,
            ((pmode64 >> 7) & 0x1ull) != 0ull,
            static_cast<uint8_t>((pmode64 >> 8) & 0xFFu)};
    }

    struct GSSmode2State
    {
        bool interlaced = false;
        bool frameMode = true;
    };

    GSSmode2State decodeSMode2(uint64_t smode2)
    {
        return {(smode2 & 0x1ull) != 0ull, ((smode2 >> 1) & 0x1ull) != 0ull};
    }

    void applyFieldPresentation(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height, bool oddField)
    {
        if (pixels.empty() || width == 0u || height < 2u)
            return;
        const std::vector<uint8_t> source = pixels;
        for (uint32_t y = 0; y < height; ++y)
        {
            uint32_t sourceY = ((y >> 1u) << 1u) + (oddField ? 1u : 0u);
            if (sourceY >= height)
                sourceY = height - 1u;
            std::memcpy(pixels.data() + y * kHostFrameWidth * 4u,
                        source.data() + sourceY * kHostFrameWidth * 4u,
                        width * 4u);
        }
    }

    // Interlaced FRAME mode (SMODE2 INT=1, FFMD=1): each field reads (DH+1)/2 consecutive lines, shown on
    // alternate scanlines of the frame: present them line-doubled. (buzz-native patch)
    void doublePresentationLines(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        if (pixels.empty() || width == 0u || height < 2u)
            return;
        for (uint32_t y = height; y-- > 0u;)
            std::memcpy(pixels.data() + y * kHostFrameWidth * 4u,
                        pixels.data() + (y / 2u) * kHostFrameWidth * 4u, width * 4u);
    }

    void normalizePresentationAlpha(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        for (uint32_t y = 0; y < height; ++y)
        {
            uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
                row[x * 4u + 3u] = 255u;
        }
    }

    uint8_t blendPresentationChannel(uint8_t src, uint8_t dst, uint32_t factor)
    {
        const int delta = static_cast<int>(src) - static_cast<int>(dst);
        return GSInternal::clampU8(static_cast<int>(dst) + ((delta * static_cast<int>(factor)) / 255));
    }

    uint32_t countNonBlackPixels(const std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        uint32_t count = 0u;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                    ++count;
            }
        }
        return count;
    }
}

GSCpuBackend::GSCpuBackend()
{
    using namespace GSMem;
    static std::once_flag lookupTablesOnce;
    std::call_once(lookupTablesOnce, []()
                   { InitLookupTables(); });
    for (size_t i = 0; i < kPsmHandlerCount; ++i)
    {
        switch (i)
        {
        case GS_PSM_CT32:
            m_readVramFuncs[i] = ReadCT32;
            m_writeVramFuncs[i] = WriteCT32;
            break;
        case GS_PSM_CT24:
            m_readVramFuncs[i] = ReadCT24;
            m_writeVramFuncs[i] = WriteCT24;
            break;
        case GS_PSM_CT16:
            m_readVramFuncs[i] = ReadCT16;
            m_writeVramFuncs[i] = WriteCT16;
            break;
        case GS_PSM_CT16S:
            m_readVramFuncs[i] = ReadCT16S;
            m_writeVramFuncs[i] = WriteCT16S;
            break;
        case GS_PSM_T8:
            m_readVramFuncs[i] = ReadP8;
            m_writeVramFuncs[i] = WriteP8;
            break;
        case GS_PSM_T8H:
            m_readVramFuncs[i] = ReadP8H;
            m_writeVramFuncs[i] = WriteP8H;
            break;
        case GS_PSM_T4:
            m_readVramFuncs[i] = ReadP4;
            m_writeVramFuncs[i] = WriteP4;
            break;
        case GS_PSM_T4HH:
            m_readVramFuncs[i] = ReadP4HH;
            m_writeVramFuncs[i] = WriteP4HH;
            break;
        case GS_PSM_T4HL:
            m_readVramFuncs[i] = ReadP4HL;
            m_writeVramFuncs[i] = WriteP4HL;
            break;
        case GS_PSM_Z32:
            m_readVramFuncs[i] = ReadZ32;
            m_writeVramFuncs[i] = WriteZ32;
            break;
        case GS_PSM_Z24:
            m_readVramFuncs[i] = ReadZ24;
            m_writeVramFuncs[i] = WriteZ24;
            break;
        case GS_PSM_Z16:
            m_readVramFuncs[i] = ReadZ16;
            m_writeVramFuncs[i] = WriteZ16;
            break;
        case GS_PSM_Z16S:
            m_readVramFuncs[i] = ReadZ16S;
            m_writeVramFuncs[i] = WriteZ16S;
            break;
        default:
            m_readVramFuncs[i] = ReadNull;
            m_writeVramFuncs[i] = WriteNull;
            break;
        }
    }
    Reset();
}

GSCpuBackend::~GSCpuBackend()
{
    if (m_worker.joinable())
    {
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_stopWorker = true;
        }
        m_queueCv.notify_all();
        m_worker.join();
    }
}

void GSCpuBackend::EnableAsync()
{
    if (m_async)
        return;
    m_async = true;
    m_worker = std::thread([this] { WorkerLoop(); });
}

void GSCpuBackend::Enqueue(QueuedCommand &&command)
{
    command.csr = _mm_getcsr();
    // debug: PS2X_DEBUG_ENQUEUE_STALL=N stalls the producer 3 s every N commands (reproduces a long GS stall)
    static const long s_enqueueStall = std::getenv("PS2X_DEBUG_ENQUEUE_STALL") ? std::atol(std::getenv("PS2X_DEBUG_ENQUEUE_STALL")) : 0;
    static long s_enqueued = 0;
    if (s_enqueueStall > 0 && ++s_enqueued % s_enqueueStall == 0)
    {
        std::fprintf(stderr, "[debug] enqueue stall\n");
        std::this_thread::sleep_for(std::chrono::seconds(3));
    }
    {
        std::unique_lock<std::mutex> lock(m_queueMutex);
        // back-pressure: do not let the producer run unboundedly ahead of the rasterizer
        if (m_queue.size() >= 32768u)
        {
            const auto t0 = std::chrono::steady_clock::now();
            m_idleCv.wait(lock, [&] { return m_queue.size() < 8192u; });
            buzz::g_gsDrainNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now() - t0).count()),
                                        std::memory_order_relaxed);
        }
        m_queue.push_back(std::move(command));
        ++m_submittedCommands;
    }
    m_queueCv.notify_one();
}

void GSCpuBackend::Drain() const
{
    if (!m_async || std::this_thread::get_id() == m_worker.get_id())
        return;
    const auto t0 = std::chrono::steady_clock::now();
    {
        std::unique_lock<std::mutex> lock(m_queueMutex);
        // Later submissions must not postpone a presentation/readback forever.
        const uint64_t fence = m_submittedCommands;
        m_idleCv.wait(lock, [&] { return m_completedCommands >= fence; });
    }
    // debug: PS2X_DEBUG_DRAIN_STALL=N stalls the caller 3 s on every Nth drain (reproduces a long GS stall)
    static const long s_stallEvery = std::getenv("PS2X_DEBUG_DRAIN_STALL") ? std::atol(std::getenv("PS2X_DEBUG_DRAIN_STALL")) : 0;
    static std::atomic<long> s_drains{0};
    char threadName[32] = {};
    if (s_stallEvery > 0)
        pthread_getname_np(pthread_self(), threadName, sizeof(threadName));
    if (s_stallEvery > 0 && std::strcmp(threadName, "GameThread") == 0 && (s_drains.fetch_add(1) + 1) % s_stallEvery == 0)
    {
        std::fprintf(stderr, "[debug] drain stall\n");
        std::this_thread::sleep_for(std::chrono::seconds(3));
    }
    buzz::g_gsDrainNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - t0).count()),
                                std::memory_order_relaxed);
}

void GSCpuBackend::WorkerLoop()
{
    pthread_setname_np(pthread_self(), "GsWorker"); avoidGameCore();
    std::vector<QueuedCommand> work;
    for (;;)
    {
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_workerBusy = false;
            if (m_queue.empty())
                m_idleCv.notify_all();
            m_queueCv.wait(lock, [&] { return m_stopWorker || !m_queue.empty(); });
            if (m_queue.empty())
                return; // stop requested and nothing left
            work.swap(m_queue);
            m_workerBusy = true;
        }
        m_idleCv.notify_all(); // wakes a producer blocked by back-pressure
        const auto busyStart = std::chrono::steady_clock::now();
        const bool recording = RecordSegmentBegin(work);
        ProcessCommands(work);
        if (recording)
            RecordSegmentEnd();
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_completedCommands += work.size();
        }
        m_idleCv.notify_all();
        work.clear();
        buzz::g_gsBusyNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now() - busyStart).count()),
                                   std::memory_order_relaxed);
    }
}

// Runs a list of queued commands in order (batching consecutive draws, see below).
void GSCpuBackend::ProcessCommands(std::vector<QueuedCommand> &work)
{
    // buzz-native: consecutive draws are rendered as one batch by the raster pool (see t_bandPart). A batch ends
    // at any other command (CLUT load, transfer, texture flush) and before a draw that could see an earlier draw
    // of the batch through VRAM other than its own pixel: a texture page written by the batch, or a page written
    // through a different buffer layout. PS2X_GS_BATCH=0 disables it (PS2X_GS_VERIFY too).
    static const bool batching = RasterPool::instance().parts() > 1 && !std::getenv("PS2X_GS_VERIFY") &&
                          !(std::getenv("PS2X_GS_BATCH") && std::atoi(std::getenv("PS2X_GS_BATCH")) == 0);
    static constexpr uint32_t kPages = 512u; // 4 MiB of 8 KiB pages
    struct PageMask
    {
        std::array<uint64_t, kPages / 64u> words{};
        bool intersects(const PageMask &other) const
        {
            uint64_t any = 0;
            for (size_t i = 0; i < words.size(); ++i)
                any |= words[i] & other.words[i];
            return any != 0u;
        }
        void merge(const PageMask &other)
        {
            for (size_t i = 0; i < words.size(); ++i)
                words[i] |= other.words[i];
        }
    };
    std::vector<const QueuedCommand *> batch;
    std::vector<std::pair<int, int>> batchRows; // rows each batched primitive can touch
    std::deque<std::array<uint16_t, 512>> clutSnaps; // CLUT states of the batch: [0] at its start, then after each load
    std::vector<uint16_t> batchClut;                 // index in clutSnaps of each batched primitive
    int batchRowFrom = 0, batchRowTo = -1;
    PageMask readPages;                                  // sampled as a texture by the batch
    PageMask writtenPages;                               // written by the batch (any layout)
    std::vector<std::pair<uint32_t, PageMask>> layouts;  // pages written through each buffer layout
    // pages of a buffer (base page, width in 64-pixel units, pixel format) holding rows [rowFrom, rowTo]. Page
    // sizes: 64x32 pixels for 32-bit formats (and T8H/T4HL/T4HH, stored in them), 64x64 for 16-bit, 128x64 for
    // 8-bit, 128x128 for 4-bit. One extra page covers a base that is not page aligned.
    const auto pageRange = [](uint32_t basePage, uint32_t bufferWidth, uint32_t psm, uint32_t rowFrom, uint32_t rowTo)
    {
        uint32_t pageRows = 32u, pageColumns = 64u;
        switch (psm)
        {
        case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S:
            pageRows = 64u;
            break;
        case GS_PSM_T8:
            pageRows = 64u;
            pageColumns = 128u;
            break;
        case GS_PSM_T4:
            pageRows = 128u;
            pageColumns = 128u;
            break;
        default:
            break;
        }
        PageMask mask;
        const uint32_t width = std::max<uint32_t>(1u, (std::max<uint32_t>(1u, bufferWidth) * 64u + pageColumns - 1u) / pageColumns);
        uint32_t first = (basePage + (rowFrom / pageRows) * width) % kPages;
        uint32_t count = std::min(width * (rowTo / pageRows - rowFrom / pageRows + 1u) + 1u, kPages);
        while (count != 0u)
        {
            const uint32_t bit = first % 64u;
            const uint32_t n = std::min(count, 64u - bit);
            const uint64_t bits = n == 64u ? ~0ull : (((1ull << n) - 1ull) << bit);
            mask.words[first / 64u] |= bits;
            count -= n;
            first = (first + n) % kPages;
        }
        return mask;
    };
    const auto flushBatch = [&]()
    {
        if (batch.empty())
            return;
        readPages = {};
        writtenPages = {};
        layouts.clear();
        if (g_gsStats.enabled)
        {
            ++g_gsStats.batches;
            g_gsStats.batchedDraws += batch.size();
        }
        if (batch.size() == 1u)
        {
            _mm_setcsr(batch[0]->csr);
            t_clut = clutSnaps[batchClut[0]].data();
            SubmitNow(batch[0]->batch);
            t_clut = nullptr;
            batch.clear();
            batchRows.clear();
            batchClut.clear();
            clutSnaps.clear();
            return;
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        // PS2X_GS_BATCH_VERIFY=N: every Nth batch is also drawn serially from the same VRAM and compared
        static const uint32_t s_batchVerify = std::getenv("PS2X_GS_BATCH_VERIFY")
                                                  ? static_cast<uint32_t>(std::max(1, std::atoi(std::getenv("PS2X_GS_BATCH_VERIFY"))))
                                                  : 0u;
        static uint32_t s_batches = 0, s_checked = 0, s_bad = 0;
        std::vector<uint8_t> before, reference;
        const bool verifyBatch = m_vram && s_batchVerify != 0u && (++s_batches % s_batchVerify) == 0u;
        if (verifyBatch)
        {
            before.assign(m_vram, m_vram + m_vramSize);
            m_texturePageCache.Invalidate();
            for (size_t i = 0; i < batch.size(); ++i)
            {
                if (batch[i]->batch.vertexCount == 0u)
                    continue;
                _mm_setcsr(batch[i]->csr);
                t_clut = clutSnaps[batchClut[i]].data();
                DrawPrimitive(batch[i]->batch);
            }
            t_clut = nullptr;
            reference.assign(m_vram, m_vram + m_vramSize);
            std::memcpy(m_vram, before.data(), m_vramSize);
            m_texturePageCache.Invalidate();
            g_texCacheGeneration.fetch_add(1u, std::memory_order_release);
        }
        if (m_vram)
        {
            RasterPool &pool = RasterPool::instance();
            const int parts = pool.parts();
            const int firstBand = batchRowFrom >> g_bandShift;
            const int lastBand = batchRowTo >> g_bandShift;
            std::atomic<int> nextBand{firstBand};
            pool.run([&](int part)
                     {
                t_bandPart = part;
                t_bandParts = parts;
                for (int band = nextBand.fetch_add(1, std::memory_order_relaxed); band <= lastBand;
                     band = nextBand.fetch_add(1, std::memory_order_relaxed))
                {
                    t_rowFrom = band << g_bandShift;
                    t_rowTo = t_rowFrom + (1 << g_bandShift) - 1;
                    for (size_t i = 0; i < batch.size(); ++i)
                    {
                        const QueuedCommand *queued = batch[i];
                        if (queued->batch.vertexCount == 0u || batchRows[i].second < t_rowFrom || batchRows[i].first > t_rowTo)
                            continue;
                        _mm_setcsr(queued->csr);
                        t_clut = clutSnaps[batchClut[i]].data();
                        DrawPrimitive(queued->batch);
                    }
                }
                t_clut = nullptr;
                t_bandPart = -1; });
        }
        if (verifyBatch)
        {
            size_t diff = 0;
            for (uint32_t i = 0; i < m_vramSize; ++i)
                diff += m_vram[i] != reference[i] ? 1u : 0u;
            ++s_checked;
            if (diff != 0u)
                ++s_bad;
            if (diff != 0u || (s_checked % 200u) == 0u)
                std::fprintf(stderr, "[gs-batch-verify] batch of %zu prims: %zu bytes differ (%u bad of %u checked)\n",
                             batch.size(), diff, s_bad, s_checked);
        }
        batch.clear();
        batchRows.clear();
        batchClut.clear();
        clutSnaps.clear();
    };
    const auto addToBatch = [&](const QueuedCommand &command)
    {
        const GSDrawState &state = command.batch.state;
        const auto &ctx = state.context;
        // rows the primitive can touch: its vertices' extent inside the scissor
        float minVy = 1.0e9f, maxVy = -1.0e9f;
        for (uint32_t i = 0; i < std::max<uint32_t>(1u, std::min<uint32_t>(command.batch.vertexCount, 3u)); ++i)
        {
            minVy = std::min(minVy, command.batch.vertices[i].y);
            maxVy = std::max(maxVy, command.batch.vertices[i].y);
        }
        const float ofy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;
        const int rowLo = std::clamp(static_cast<int>(std::floor(minVy - ofy)) - 1, static_cast<int>(ctx.scissor.y0),
                                     static_cast<int>(ctx.scissor.y1));
        const int rowHi = std::clamp(static_cast<int>(std::ceil(maxVy - ofy)) + 1, static_cast<int>(ctx.scissor.y0),
                                     static_cast<int>(ctx.scissor.y1));
        const uint32_t rowFrom = static_cast<uint32_t>(std::min(rowLo, rowHi));
        const uint32_t rowTo = static_cast<uint32_t>(std::max(rowLo, rowHi));
        const uint32_t texRows = 1u << std::min<uint32_t>(ctx.tex0.th, 11u);
        const PageMask texPages = state.prim.tme ? pageRange(ctx.tex0.tbp0 / 32u, ctx.tex0.tbw, ctx.tex0.psm, 0u, texRows - 1u) : PageMask{};
        const uint32_t frameKey = 0x80000000u | (ctx.frame.fbp & 0x1FFu) | ((ctx.frame.fbw & 0x3Fu) << 9) |
                                  (static_cast<uint32_t>(ctx.frame.psm & 0x3Fu) << 15);
        const uint32_t zbufKey = 0xC0000000u | (ctx.zbuf.zbp & 0x1FFu) | ((ctx.frame.fbw & 0x3Fu) << 9) |
                                 (static_cast<uint32_t>(ctx.zbuf.psm & 0x3Fu) << 15);
        const PageMask framePages = pageRange(ctx.frame.fbp, ctx.frame.fbw, ctx.frame.psm, rowFrom, rowTo);
        const PageMask zbufPages = !ctx.zbuf.zmask ? pageRange(ctx.zbuf.zbp, ctx.frame.fbw, ctx.zbuf.psm, rowFrom, rowTo) : PageMask{};
        // a write conflicts with pages the batch samples or wrote through another layout
        const auto writeConflicts = [&](uint32_t key, const PageMask &pages)
        {
            if (pages.intersects(readPages))
                return true;
            for (const auto &[otherKey, otherPages] : layouts)
                if (otherKey != key && pages.intersects(otherPages))
                    return true;
            return false;
        };
        bool hazard = (state.prim.tme && texPages.intersects(writtenPages)) || writeConflicts(frameKey, framePages) ||
                      (!ctx.zbuf.zmask && writeConflicts(zbufKey, zbufPages));
        static const bool s_noHazard = std::getenv("PS2X_GS_BATCH_NOHAZARD") != nullptr; // measurement only (unsafe)
        if (s_noHazard)
            hazard = false;
        if (hazard)
        {
            if (g_gsStats.enabled && !batch.empty())
            {
                ++g_gsStats.flushByHazard;
                static int s_hazardLogs = 0;
                if (++s_hazardLogs % 997 == 0 && s_hazardLogs < 30000)
                {
                    const auto &prev = batch.back()->batch.state.context;
                    std::fprintf(stderr, "[gs-hazard] new: fbp=%u fbw=%u psm=%u zbp=%u zpsm=%u zmsk=%d tme=%u tbp0=%u tbw=%u th=%u sc.y1=%u | prev: fbp=%u fbw=%u psm=%u zbp=%u zmsk=%d tme=%u tbp0=%u\n",
                                 ctx.frame.fbp, ctx.frame.fbw, ctx.frame.psm, ctx.zbuf.zbp, ctx.zbuf.psm, ctx.zbuf.zmask, state.prim.tme,
                                 ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.th, ctx.scissor.y1, prev.frame.fbp, prev.frame.fbw, prev.frame.psm,
                                 prev.zbuf.zbp, prev.zbuf.zmask, batch.back()->batch.state.prim.tme, prev.tex0.tbp0);
                }
            }
            flushBatch();
        }
        const auto markWrite = [&](uint32_t key, const PageMask &pages)
        {
            writtenPages.merge(pages);
            for (auto &[otherKey, otherPages] : layouts)
                if (otherKey == key)
                {
                    otherPages.merge(pages);
                    return;
                }
            layouts.emplace_back(key, pages);
        };
        if (state.prim.tme)
            readPages.merge(texPages);
        markWrite(frameKey, framePages);
        if (!ctx.zbuf.zmask)
            markWrite(zbufKey, zbufPages);
        if (batch.empty())
        {
            batchRowFrom = rowLo;
            batchRowTo = rowHi;
            clutSnaps.clear();
            clutSnaps.push_back(m_clut);
        }
        batchRowFrom = std::min(batchRowFrom, std::min(rowLo, rowHi));
        batchRowTo = std::max(batchRowTo, std::max(rowLo, rowHi));
        batch.push_back(&command);
        batchRows.emplace_back(std::min(rowLo, rowHi), std::max(rowLo, rowHi));
        batchClut.push_back(static_cast<uint16_t>(clutSnaps.size() - 1u));
    };
    for (QueuedCommand &command : work)
    {
        if (batching)
        {
            if (command.kind == QueuedCommand::Kind::Draw)
            {
                addToBatch(command);
                continue;
            }
            // Inside a batch no texture page is written (see addToBatch), so a texture flush there only has to
            // drop stale page caches: done now, the whole batch then reads current VRAM.
            if (command.kind == QueuedCommand::Kind::TextureFlush && !batch.empty())
            {
                TextureFlushNow();
                continue;
            }
            // A CLUT load reads VRAM now (unless the batch wrote that page) and the later primitives of the batch
            // use a snapshot of the result.
            if (command.kind == QueuedCommand::Kind::LoadClut && !batch.empty() && batch.size() < 60000u &&
                !pageRange(command.tex0.cbp / 32u, 1u, GS_PSM_CT32, 0u, 0u).intersects(writtenPages))
            {
                _mm_setcsr(command.csr);
                LoadClutNow(command.tex0, command.texclut);
                if (clutSnaps.back() != m_clut)
                    clutSnaps.push_back(m_clut);
                continue;
            }
            if (g_gsStats.enabled && !batch.empty())
                ++g_gsStats.flushByKind[static_cast<int>(command.kind)];
            flushBatch();
        }
        _mm_setcsr(command.csr);
        switch (command.kind)
        {
        case QueuedCommand::Kind::Draw:
            SubmitNow(command.batch);
            break;
        case QueuedCommand::Kind::LoadClut:
            LoadClutNow(command.tex0, command.texclut);
            break;
        case QueuedCommand::Kind::BeginTransfer:
            BeginTransferNow(command.transfer);
            break;
        case QueuedCommand::Kind::Upload:
            UploadImageNow(command.data.data(), static_cast<uint32_t>(command.data.size()));
            break;
        case QueuedCommand::Kind::TextureFlush:
            TextureFlushNow();
            break;
        }
    }
    if (batching)
        flushBatch();
}

// buzz-native: PS2X_GS_SNAP=<VBlank tick> records, from that tick on, up to 64 worker segments (VRAM and CLUT
// state, the queued commands, VRAM afterwards) to gs_snap.bin for the offline rasterizer benchmark (tools/gsbench).
namespace
{
    FILE *g_gsSnapFile = nullptr;
    int g_gsSnapSegments = 0;
}

bool GSCpuBackend::RecordSegmentBegin(const std::vector<QueuedCommand> &work)
{
    static const uint64_t s_snapTick = std::getenv("PS2X_GS_SNAP") ? std::strtoull(std::getenv("PS2X_GS_SNAP"), nullptr, 10) : 0u;
    if (s_snapTick == 0u || g_gsSnapSegments >= 64 || !buzz::g_gsVsyncTick ||
        buzz::g_gsVsyncTick->load(std::memory_order_relaxed) < s_snapTick || !m_vram)
        return false;
    if (!g_gsSnapFile)
        g_gsSnapFile = std::fopen("gs_snap.bin", "wb");
    if (!g_gsSnapFile)
        return false;
    FILE *f = g_gsSnapFile;
    const uint32_t header[8] = {0x31535347u, m_vramSize, static_cast<uint32_t>(work.size()),
                                static_cast<uint32_t>(sizeof(GSPrimitiveBatch)), static_cast<uint32_t>(sizeof(GSTex0Reg)),
                                static_cast<uint32_t>(sizeof(GSTexClutReg)), static_cast<uint32_t>(sizeof(GSTransferCommand)),
                                static_cast<uint32_t>(sizeof(GSTransferSnapshot))};
    std::fwrite(header, sizeof(header), 1, f);
    std::fwrite(m_vram, 1, m_vramSize, f);
    std::fwrite(m_clut.data(), sizeof(m_clut), 1, f);
    std::fwrite(m_clutCbp.data(), sizeof(m_clutCbp), 1, f);
    std::fwrite(&m_transfer, sizeof(m_transfer), 1, f);
    std::fwrite(&m_transferState, sizeof(m_transferState), 1, f);
    for (const QueuedCommand &command : work)
    {
        const uint8_t kind = static_cast<uint8_t>(command.kind);
        std::fwrite(&kind, 1, 1, f);
        std::fwrite(&command.batch, sizeof(command.batch), 1, f);
        std::fwrite(&command.tex0, sizeof(command.tex0), 1, f);
        std::fwrite(&command.texclut, sizeof(command.texclut), 1, f);
        std::fwrite(&command.transfer, sizeof(command.transfer), 1, f);
        std::fwrite(&command.csr, sizeof(command.csr), 1, f);
        const uint32_t size = static_cast<uint32_t>(command.data.size());
        std::fwrite(&size, sizeof(size), 1, f);
        if (size != 0u)
            std::fwrite(command.data.data(), 1, size, f);
    }
    return true;
}

void GSCpuBackend::RecordSegmentEnd()
{
    if (!g_gsSnapFile)
        return;
    std::fwrite(m_vram, 1, m_vramSize, g_gsSnapFile);
    if (++g_gsSnapSegments >= 64)
    {
        std::fclose(g_gsSnapFile);
        g_gsSnapFile = nullptr;
        std::fprintf(stderr, "[gs-snap] 64 segments written to gs_snap.bin\n");
    }
    else
        std::fflush(g_gsSnapFile);
}

void GSCpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    if (!m_async)
        return SubmitNow(batch);
    QueuedCommand command;
    command.kind = QueuedCommand::Kind::Draw;
    command.batch = batch;
    Enqueue(std::move(command));
}

void GSCpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    if (!m_async)
        return LoadClutNow(tex0, texclut);
    QueuedCommand command;
    command.kind = QueuedCommand::Kind::LoadClut;
    command.tex0 = tex0;
    command.texclut = texclut;
    Enqueue(std::move(command));
}

void GSCpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    if (!m_async)
        return BeginTransferNow(command);
    QueuedCommand queued;
    queued.kind = QueuedCommand::Kind::BeginTransfer;
    queued.transfer = command;
    Enqueue(std::move(queued));
    if (command.direction == 1u) // local -> host: the EE reads the result right away
        Drain();
}

void GSCpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    if (!m_async)
        return UploadImageNow(data, sizeBytes);
    if (!data || sizeBytes == 0u)
        return;
    QueuedCommand command;
    command.kind = QueuedCommand::Kind::Upload;
    command.data.assign(data, data + sizeBytes);
    Enqueue(std::move(command));
}

void GSCpuBackend::TextureFlush()
{
    if (!m_async)
        return TextureFlushNow();
    QueuedCommand command;
    command.kind = QueuedCommand::Kind::TextureFlush;
    Enqueue(std::move(command));
}

void GSCpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    Drain();
    if (vram && vramSize < GSMem::MEMORY_SIZE)
        throw std::invalid_argument("GS CPU backend requires at least 4 MiB of VRAM");

    std::lock_guard<std::mutex> lock(m_mutex);
    m_vram = vram;
    m_vramSize = vramSize;
    ResetUnlocked();
}

void GSCpuBackend::Reset()
{
    Drain();
    std::lock_guard<std::mutex> lock(m_mutex);
    ResetUnlocked();
}

void GSCpuBackend::ResetUnlocked()
{
    m_clut.fill(0u);
    m_clutCbp.fill(0u);
    m_texturePageCache.Invalidate();
    g_texCacheGeneration.fetch_add(1u, std::memory_order_release);
    m_transfer = {};
    m_transfer.direction = 3u;
    m_transferState = {};
    m_transferState.direction = 3u;
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
}

void GSCpuBackend::SubmitNow(const GSPrimitiveBatch &batch)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || batch.vertexCount == 0u)
        return;
    DrawPrimitive(batch);
}

void GSCpuBackend::LoadClutNow(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || (!isFourBitIndexedPsm(tex0.psm) && !isEightBitIndexedPsm(tex0.psm)))
        return;

    switch (tex0.cld)
    {
    case 0u:
    case 6u:
    case 7u:
        return;
    case 1u:
        break;
    case 2u:
        m_clutCbp[0] = tex0.cbp;
        break;
    case 3u:
        m_clutCbp[1] = tex0.cbp;
        break;
    case 4u:
        if (m_clutCbp[0] == tex0.cbp)
            return;
        m_clutCbp[0] = tex0.cbp;
        break;
    case 5u:
        if (m_clutCbp[1] == tex0.cbp)
            return;
        m_clutCbp[1] = tex0.cbp;
        break;
    default:
        return;
    }

    LoadClutUnlocked(tex0, texclut);
}

void GSCpuBackend::LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    const bool fourBit = isFourBitIndexedPsm(tex0.psm);
    const bool sixteenBit = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
    const bool thirtyTwoBit = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
    if (!sixteenBit && !thirtyTwoBit)
        return;

    const uint32_t entryCount = fourBit ? 16u : 256u;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t destinationBase = (static_cast<uint32_t>(tex0.csa) & csaMask) << 4u;

    const bool loadCsm1Suffix = tex0.csm == 0u && thirtyTwoBit && !fourBit;
    const uint32_t firstEntry = loadCsm1Suffix ? destinationBase : 0u;

    // PS2X_GPU_LEAN=1: the source byte address of each entry, computed once per palette placement (RenderWare reloads
    // the same palettes with every draw), then read straight from VRAM
    static const bool s_lean = std::getenv("PS2X_GPU_LEAN") && std::atoi(std::getenv("PS2X_GPU_LEAN")) > 0;
    if (s_lean && m_vram)
    {
        struct Placement
        {
            uint64_t key = ~0ull;
            std::array<uint32_t, 256> address;
            uint32_t pageFirst = 0, pageEnd = 0;
        };
        // the entries a load wrote, reused while the pages they come from keep their content
        struct Loaded
        {
            uint64_t key = ~0ull, stamp = 0;
            std::array<uint16_t, 256> lo, hi;
        };
        static thread_local std::vector<Loaded> s_loaded(1024);
        static thread_local std::vector<Placement> s_placements(1024);
        const uint32_t width = tex0.csm == 0u ? 1u : (texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u);
        const uint64_t key = static_cast<uint64_t>(tex0.cbp) | (static_cast<uint64_t>(tex0.cpsm & 0x3Fu) << 14) |
                             (static_cast<uint64_t>(tex0.csm) << 20) | (static_cast<uint64_t>(width) << 21) |
                             (static_cast<uint64_t>(texclut.cou) << 27) | (static_cast<uint64_t>(texclut.cov) << 33);
        Placement &place = s_placements[((key * 0x9E3779B97F4A7C15ull) >> 40) & 1023u];
        if (place.key != key)
        {
            place.key = key;
            for (uint32_t entry = 0; entry < 256u; ++entry)
            {
                const uint32_t index = tex0.csm == 0u ? swizzleClutIndexCSM1(entry) : 0u;
                const uint32_t x = tex0.csm == 0u ? (index & 0x0Fu) : (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
                const uint32_t y = tex0.csm == 0u ? (index >> 4u) : static_cast<uint32_t>(texclut.cov);
                place.address[entry] = GSMem::ByteAddress(tex0.cpsm, tex0.cbp, width, x, y);
            }
            const auto [lo, hi] = std::minmax_element(place.address.begin(), place.address.end());
            place.pageFirst = *lo / 8192u;
            place.pageEnd = *hi / 8192u + 1u;
        }
        const uint64_t loadKey = key ^ (static_cast<uint64_t>(tex0.csa & 0x1Fu) << 43) ^ (fourBit ? 1ull << 48 : 0ull);
        const uint64_t stamp = m_vramStamp ? m_vramStamp(m_vramStampCtx, place.pageFirst, place.pageEnd) : 0u;
        Loaded &done = s_loaded[((loadKey * 0x9E3779B97F4A7C15ull) >> 40) & 1023u];
        const uint32_t mask = sixteenBit ? 0x1FFu : 0x0FFu;
        if (stamp != 0u && done.key == loadKey && done.stamp == stamp)
        {
            for (uint32_t entry = firstEntry; entry < entryCount;)
            {
                // runs of destinations without wrapping
                const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & mask;
                const uint32_t n = std::min(entryCount - entry, mask + 1u - destination);
                std::memcpy(&m_clut[destination], &done.lo[entry], n * 2u);
                if (!sixteenBit)
                    std::memcpy(&m_clut[destination + 256u], &done.hi[entry], n * 2u);
                entry += n;
            }
            return;
        }
        done.key = stamp != 0u ? loadKey : ~0ull;
        done.stamp = stamp;
        for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
        {
            const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
            const uint8_t *source = m_vram + place.address[entry];
            if (sixteenBit)
            {
                std::memcpy(&m_clut[destination], source, 2u);
                done.lo[entry] = m_clut[destination];
            }
            else
            {
                uint32_t raw;
                std::memcpy(&raw, source, 4u);
                if (tex0.cpsm == GS_PSM_CT24)
                    raw &= 0x00FFFFFFu;
                m_clut[destination] = done.lo[entry] = static_cast<uint16_t>(raw & 0xFFFFu);
                m_clut[destination + 256u] = done.hi[entry] = static_cast<uint16_t>(raw >> 16u);
            }
        }
        return;
    }

    for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
    {
        uint32_t sourceX = 0u;
        uint32_t sourceY = 0u;
        uint32_t sourceWidth = 1u;

        if (tex0.csm == 0u)
        {
            const uint32_t sourceIndex = swizzleClutIndexCSM1(entry);
            sourceX = sourceIndex & 0x0Fu;
            sourceY = sourceIndex >> 4u;
        }
        else
        {
            sourceWidth = texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u;
            sourceX = (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
            sourceY = static_cast<uint32_t>(texclut.cov);
        }

        // CLD reloads palette memory independently of the texture cache. A
        // palette can share a page with a streamed texture; using its cached
        // page here kept old colours after a new host upload.
        const uint32_t raw = ReadVramUnlocked(tex0.cpsm, tex0.cbp, sourceWidth, sourceX, sourceY);
        const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
        if (sixteenBit)
        {
            m_clut[destination] = static_cast<uint16_t>(raw);
        }
        else
        {
            m_clut[destination] = static_cast<uint16_t>(raw & 0xFFFFu);
            m_clut[destination + 256u] = static_cast<uint16_t>(raw >> 16u);
        }
    }
}

void GSCpuBackend::Flush()
{
    // CPU backend is immediate. GPU backends may submit command buffers here.
}

void GSCpuBackend::TextureFlushNow()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_texturePageCache.Invalidate();
    g_texCacheGeneration.fetch_add(1u, std::memory_order_release);
}

void GSCpuBackend::Sync(GSSyncReason)
{
    // CPU backend is immediate. GPU backends may wait on fences/readbacks here.
}

uint32_t GSCpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    Drain();
    std::lock_guard<std::mutex> lock(m_mutex);
    return ReadVramUnlocked(psm, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    if (!m_vram)
        return 0u;
    return m_readVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y)
{
    if (!m_vram)
        return 0u;

    return GSMem::ReadTexture(t_texCache ? *t_texCache : m_texturePageCache, m_vram, psm, base, bw, x, y);
}

void GSCpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    Drain();
    std::lock_guard<std::mutex> lock(m_mutex);
    m_texturePageCache.Invalidate();
    g_texCacheGeneration.fetch_add(1u, std::memory_order_release);
    WriteVramUnlocked(psm, base, bw, x, y, value);
}

void GSCpuBackend::WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    if (!m_vram)
        return;
    m_writeVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y, value);
}

void GSCpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    Drain();
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || m_vramSize == 0u)
    {
        out.clear();
        return;
    }
    out.resize(m_vramSize);
    std::memcpy(out.data(), m_vram, m_vramSize);
}

// buzz-native: GS frame capture state (PS2X_GS_CAPTURE): VRAM, CLUT, then the transfer in progress
void GSCpuBackend::SaveState(std::vector<uint8_t> &out) const
{
    Drain();
    std::lock_guard<std::mutex> lock(m_mutex);
    out.resize(m_vramSize + sizeof(m_clut) + sizeof(m_clutCbp) + sizeof(m_transfer) + sizeof(m_transferState));
    uint8_t *p = out.data();
    std::memcpy(p, m_vram, m_vramSize), p += m_vramSize;
    std::memcpy(p, m_clut.data(), sizeof(m_clut)), p += sizeof(m_clut);
    std::memcpy(p, m_clutCbp.data(), sizeof(m_clutCbp)), p += sizeof(m_clutCbp);
    std::memcpy(p, &m_transfer, sizeof(m_transfer)), p += sizeof(m_transfer);
    std::memcpy(p, &m_transferState, sizeof(m_transferState));
}

bool GSCpuBackend::LoadState(const uint8_t *data, size_t size)
{
    Drain();
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || size != m_vramSize + sizeof(m_clut) + sizeof(m_clutCbp) + sizeof(m_transfer) + sizeof(m_transferState))
        return false;
    std::memcpy(m_vram, data, m_vramSize), data += m_vramSize;
    std::memcpy(m_clut.data(), data, sizeof(m_clut)), data += sizeof(m_clut);
    std::memcpy(m_clutCbp.data(), data, sizeof(m_clutCbp)), data += sizeof(m_clutCbp);
    std::memcpy(&m_transfer, data, sizeof(m_transfer)), data += sizeof(m_transfer);
    std::memcpy(&m_transferState, data, sizeof(m_transferState));
    m_texturePageCache.Invalidate();
    g_texCacheGeneration.fetch_add(1u, std::memory_order_release);
    return true;
}

GSTransferSnapshot GSCpuBackend::GetTransferSnapshot() const
{
    Drain();
    std::lock_guard<std::mutex> lock(m_mutex);
    GSTransferSnapshot result = m_transferState;
    result.localToHostPendingBytes = m_localToHostReadPos < m_localToHostBuffer.size()
                                         ? m_localToHostBuffer.size() - m_localToHostReadPos
                                         : 0u;
    return result;
}

void GSCpuBackend::DrawPrimitive(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;
    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t primitiveIndex = s_debugPrimitiveCount.fetch_add(1u, std::memory_order_relaxed);
        if (primitiveIndex < 64u)
        {
            std::cout << "[gs:prim] idx=" << primitiveIndex
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tw=" << static_cast<uint32_t>(ctx.tex0.tw)
                      << " th=" << static_cast<uint32_t>(ctx.tex0.th)
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec
                      << " v0=(" << batch.vertices[0].x << "," << batch.vertices[0].y << ")"
                      << " uv0=(" << (batch.vertices[0].u >> 4) << "," << (batch.vertices[0].v >> 4) << ")"
                      << " stq0=(" << batch.vertices[0].s << "," << batch.vertices[0].t << "," << batch.vertices[0].q << ")"
                      << " v1=(" << batch.vertices[1].x << "," << batch.vertices[1].y << ")"
                      << " uv1=(" << (batch.vertices[1].u >> 4) << "," << (batch.vertices[1].v >> 4) << ")"
                      << " stq1=(" << batch.vertices[1].s << "," << batch.vertices[1].t << "," << batch.vertices[1].q << ")"
                      << " v2=(" << batch.vertices[2].x << "," << batch.vertices[2].y << ")"
                      << " uv2=(" << (batch.vertices[2].u >> 4) << "," << (batch.vertices[2].v >> 4) << ")"
                      << " stq2=(" << batch.vertices[2].s << "," << batch.vertices[2].t << "," << batch.vertices[2].q << ")"
                      << " rgba0=(" << static_cast<uint32_t>(batch.vertices[0].r) << ","
                      << static_cast<uint32_t>(batch.vertices[0].g) << ","
                      << static_cast<uint32_t>(batch.vertices[0].b) << ","
                      << static_cast<uint32_t>(batch.vertices[0].a) << ")"
                      << " rgba1=(" << static_cast<uint32_t>(batch.vertices[1].r) << ","
                      << static_cast<uint32_t>(batch.vertices[1].g) << ","
                      << static_cast<uint32_t>(batch.vertices[1].b) << ","
                      << static_cast<uint32_t>(batch.vertices[1].a) << ")"
                      << " rgba2=(" << static_cast<uint32_t>(batch.vertices[2].r) << ","
                      << static_cast<uint32_t>(batch.vertices[2].g) << ","
                      << static_cast<uint32_t>(batch.vertices[2].b) << ","
                      << static_cast<uint32_t>(batch.vertices[2].a) << ")"
                      << std::endl;
        }
    });

    PS2_IF_AGRESSIVE_LOGS({
        if ((state.prim.ctxt != 0u || ctx.frame.fbp == 150u) &&
            s_debugContext1PrimitiveCount.fetch_add(1u, std::memory_order_relaxed) < 32u)
        {
            std::cout << "[gs:copy-prim]"
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec << std::endl;
        }
    });

    { // buzz-native: PS2X_FRAMESKIP=N rasterizes only one guest frame (2 VBlanks) out of N; uploads are kept
        static const uint64_t s_skip = []
        {
            const char *env = std::getenv("PS2X_FRAMESKIP");
            const long value = env ? std::atol(env) : 1;
            return static_cast<uint64_t>(value > 1 ? value : 1);
        }();
        if (s_skip > 1u && buzz::g_gsVsyncTick &&
            ((buzz::g_gsVsyncTick->load(std::memory_order_relaxed) / 2u) % s_skip) != 0u)
            return;
    }

    switch (state.prim.type)
    {
    case GS_PRIM_SPRITE:
        DrawSprite(batch);
        break;
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
        DrawTriangle(batch);
        break;
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
        DrawLine(batch);
        break;
    case GS_PRIM_POINT:
    {
        const GSVertex &v = batch.vertices[0];
        const auto &ctx = state.context;
        int px = static_cast<int>(v.x) - (ctx.xyoffset.ofx >> 4);
        int py = static_cast<int>(v.y) - (ctx.xyoffset.ofy >> 4);
        if (ownsRow(py))
            WritePixel(state, px, py, static_cast<u32>(v.z), v.r, v.g, v.b, v.a, v.fog);
        break;
    }
    default:
        break;
    }
}

void GSCpuBackend::WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    const auto &ctx = state.context;
    if (x < ctx.scissor.x0 || x > ctx.scissor.x1 || y < ctx.scissor.y0 || y > ctx.scissor.y1)
        return;

    if (state.prim.fge)
    {
        const uint32_t inverseFog = 255u - fog;
        auto applyFog = [&](uint8_t input, uint8_t fogColor) -> uint8_t
        {
            return static_cast<uint8_t>(((static_cast<uint32_t>(fog) * input) >> 8) + ((inverseFog * fogColor) >> 8));
        };

        r = applyFog(r, state.fogR);
        g = applyFog(g, state.fogG);
        b = applyFog(b, state.fogB);
    }

    const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
    const u32 fpsm = ctx.frame.psm;
    const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 zpsm = ctx.zbuf.psm;

    const PixelWriteMask writeMask = classifyAlphaTest(ctx.test, a, static_cast<uint8_t>(fpsm));
    if (!writeMask.writesAnything())
    {
        return;
    }

    const uint32_t ztestMethod = static_cast<uint32_t>((ctx.test >> 17) & 3u);
    const bool alphaBlendEnabled = state.prim.abe;
    const bool preserveDestinationAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;
    const bool destinationAlphaTestNeedsRead = ((ctx.test >> 14) & 0x1u) != 0u && (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_CT16 || fpsm == GS_PSM_CT16S);

    // small optimization, avoid reading the framebuffer for simple draws
    // TODO: only one address lookup for rmw
    const bool frmw = destinationAlphaTestNeedsRead || (writeMask.writesFramebuffer() && ((ctx.frame.fbmsk != 0) || alphaBlendEnabled || preserveDestinationAlpha));

    u32 rawFramebufferPixel = 0;
    u32 fbrgba = 0;
    if (frmw)
    {
        rawFramebufferPixel = ReadVramUnlocked(fpsm, fbp, fbw, x, y);
        fbrgba = rawFramebufferPixel;

        if (bitsPerPixel(fpsm) == 16)
        {
            fbrgba = Rgba5551ToRgba8888(fbrgba);
        }
        else if (fpsm == GS_PSM_CT24)
        {
            // The GS supplies 0x80 as destination alpha for RGB24 blending.
            fbrgba |= 0x80000000u;
        }
    }

    if (!passesDestinationAlphaTest(ctx.test, static_cast<uint8_t>(fpsm), rawFramebufferPixel))
    {
        return;
    }

    bool zpass = false;
    uint32_t storedZ = 0u;
    switch (ztestMethod)
    {
    case 0:
        zpass = false;
        break;
    case 1:
        zpass = true;
        break;
    case 2:
        storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        zpass = static_cast<uint32_t>(z) >= storedZ;
        break;
    case 3:
        storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        zpass = static_cast<uint32_t>(z) > storedZ;
        break;
    }

    if (!zpass)
    {
        return;
    }

    if (writeMask.writesFramebuffer())
    {
        const u8 srcR = r;
        const u8 srcG = g;
        const u8 srcB = b;

        if (state.prim.abe)
        {
            uint8_t dr = fbrgba & 0xFF;
            uint8_t dg = (fbrgba >> 8) & 0xFF;
            uint8_t db = (fbrgba >> 16) & 0xFF;
            uint8_t da = (fbrgba >> 24) & 0xFF;

            // PABE disables alpha blending when the source alpha MSB is clear.
            if (!(state.pabe && (a & 0x80u) == 0u))
            {
                uint64_t alphaReg = ctx.alpha;
                uint8_t asel = alphaReg & 3;
                uint8_t bsel = (alphaReg >> 2) & 3;
                uint8_t csel = (alphaReg >> 4) & 3;
                uint8_t dsel = (alphaReg >> 6) & 3;
                uint8_t fix = static_cast<uint8_t>((alphaReg >> 32) & 0xFF);

                auto pickRGB = [&](uint8_t sel, int cs, int cd) -> int
                {
                    if (sel == 0)
                        return cs;
                    if (sel == 1)
                        return cd;
                    return 0;
                };
                int cAlpha = (csel == 0) ? a : (csel == 1) ? da
                                                           : fix;

                r = clampU8(((pickRGB(asel, r, dr) - pickRGB(bsel, r, dr)) * cAlpha >> 7) + pickRGB(dsel, r, dr));
                g = clampU8(((pickRGB(asel, g, dg) - pickRGB(bsel, g, dg)) * cAlpha >> 7) + pickRGB(dsel, g, dg));
                b = clampU8(((pickRGB(asel, b, db) - pickRGB(bsel, b, db)) * cAlpha >> 7) + pickRGB(dsel, b, db));
            }
            else
            {
                r = srcR;
                g = srcG;
                b = srcB;
            }
        }

        if (writeMask.writeAlpha && (ctx.fba & 0x1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24)
        {
            a = static_cast<uint8_t>(a | 0x80u);
        }

        u32 pixel = pack32(r, g, b, a);

        if (ctx.frame.fbmsk != 0)
        {
            pixel = (pixel & ~ctx.frame.fbmsk) | (fbrgba & ctx.frame.fbmsk);
        }

        if (preserveDestinationAlpha)
        {
            pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
        }

        // format conversion
        if (bitsPerPixel(fpsm) == 16)
        {
            pixel = Rgba8888ToRgba5551(pixel);
        }

        WriteVramUnlocked(fpsm, fbp, fbw, x, y, pixel);
    }

    if (writeMask.writeDepth && !ctx.zbuf.zmask)
    {
        WriteVramUnlocked(zpsm, zbp, fbw, x, y, z);
    }
}

uint32_t GSCpuBackend::LookupCLUT(const GSDrawState &state,
                                  uint8_t index,
                                  uint8_t cpsm,
                                  uint8_t csm,
                                  uint8_t csa,
                                  uint8_t sourcePsm)
{
    const bool sixteenBit = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
    const uint32_t sourceIndex = isFourBitIndexedPsm(sourcePsm)
                                     ? (static_cast<uint32_t>(index) & 0x0Fu)
                                     : static_cast<uint32_t>(index);

    uint32_t clutIndex = (clutBase + sourceIndex) & (sixteenBit ? 0x1FFu : 0x0FFu);
    if (!sixteenBit && csm == 0u && isEightBitIndexedPsm(sourcePsm))
    {
        const uint32_t block = std::min((sourceIndex & 0xF0u) + clutBase, 240u);
        clutIndex = block + (sourceIndex & 0x0Fu);
    }

    const uint16_t *clut = t_clut ? t_clut : m_clut.data();
    switch (cpsm)
    {
    case GS_PSM_CT32:
    {
        const uint32_t raw = static_cast<uint32_t>(clut[clutIndex]) | (static_cast<uint32_t>(clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw);
    }
    case GS_PSM_CT24:
    {
        const uint32_t raw = static_cast<uint32_t>(clut[clutIndex]) | (static_cast<uint32_t>(clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw & 0x00FFFFFFu);
    }
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
        return applyTexa(state.texa, cpsm, Rgba5551ToRgba8888(clut[clutIndex]));
    default:
        break;
    }

    return 0xFFFF00FFu;
}

uint32_t GSCpuBackend::SampleTexture(const GSDrawState &state, float s, float t, float q, uint16_t u, uint16_t v)
{
    const auto &ctx = state.context;
    const auto &tex = ctx.tex0;

    const int texW = state.textureWidth;
    const int texH = state.textureHeight;
    const uint64_t clamp = ctx.clamp;
    const uint8_t wrapU = static_cast<uint8_t>(clamp & 0x3u);
    const uint8_t wrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
    const uint16_t minU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
    const uint16_t maxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
    const uint16_t minV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
    const uint16_t maxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);

    float texUf, texVf;
    if (state.prim.fst)
    {
        texUf = static_cast<float>(u) / 16.0f;
        texVf = static_cast<float>(v) / 16.0f;
    }
    else
    {
        const float invQ = 1.0f / fabsQ(q);
        texUf = s * invQ * static_cast<float>(texW);
        texVf = t * invQ * static_cast<float>(texH);
    }

    // texel at already wrapped coordinates
    auto readWrapped = [&](int sampleU, int sampleV) -> uint32_t
    {
        u32 out = ReadTextureVramUnlocked(tex.psm, tex.tbp0, tex.tbw, sampleU, sampleV);

        switch (tex.psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            return applyTexa(state.texa, tex.psm, out);
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return applyTexa(state.texa, tex.psm, Rgba5551ToRgba8888(out));
        case GS_PSM_T8:
        case GS_PSM_T8H:
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return LookupCLUT(state, static_cast<u8>(out), tex.cpsm, tex.csm, tex.csa, tex.psm);
        }

        return 0xFFFF00FFu;
    };
    const auto wrapU_ = [&](int coordinate) { return wrapTextureCoordinate(coordinate, texW, wrapU, minU, maxU); };
    const auto wrapV_ = [&](int coordinate) { return wrapTextureCoordinate(coordinate, texH, wrapV, minV, maxV); };

    if (!state.linearFilter)
    {
        return readWrapped(wrapU_(static_cast<int>(texUf)), wrapV_(static_cast<int>(texVf)));
    }

    const float sampleU = texUf - 0.5f;
    const float sampleV = texVf - 0.5f;
    const int u0 = static_cast<int>(std::floor(sampleU));
    const int v0 = static_cast<int>(std::floor(sampleV));
    const int u1 = u0 + 1;
    const int v1 = v0 + 1;
    const float fx = sampleU - static_cast<float>(u0);
    const float fy = sampleV - static_cast<float>(v0);

    const int su0 = wrapU_(u0), su1 = wrapU_(u1), sv0 = wrapV_(v0), sv1 = wrapV_(v1);
    const uint32_t c00 = readWrapped(su0, sv0);
    const uint32_t c10 = readWrapped(su1, sv0);
    const uint32_t c01 = readWrapped(su0, sv1);
    const uint32_t c11 = readWrapped(su1, sv1);

    // all four channels at once, with the same fused operations the scalar lerpChannel compiles to
    // (top = fma(c10 - c00, fx, c00), bottom likewise, value = fma(bottom - top, fy, top)) and lround's rounding
    const auto channels = [](uint32_t c)
    { return _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128(static_cast<int>(c)))); };
    const __m128 f00 = channels(c00), f10 = channels(c10), f01 = channels(c01), f11 = channels(c11);
    const __m128 vfx = _mm_set1_ps(fx), vfy = _mm_set1_ps(fy);
    const __m128 top = _mm_fmadd_ps(_mm_sub_ps(f10, f00), vfx, f00);
    const __m128 bottom = _mm_fmadd_ps(_mm_sub_ps(f11, f01), vfx, f01);
    const __m128 value = _mm_fmadd_ps(_mm_sub_ps(bottom, top), vfy, top);
    const __m128 whole = _mm_round_ps(value, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
    const __m128 frac = _mm_sub_ps(value, whole); // exact
    __m128i rounded = _mm_cvttps_epi32(whole);
    rounded = _mm_sub_epi32(rounded, _mm_castps_si128(_mm_cmpge_ps(frac, _mm_set1_ps(0.5f))));  // +1
    rounded = _mm_add_epi32(rounded, _mm_castps_si128(_mm_cmple_ps(frac, _mm_set1_ps(-0.5f)))); // -1
    rounded = _mm_min_epi32(_mm_max_epi32(rounded, _mm_setzero_si128()), _mm_set1_epi32(255));
    const __m128i bytes = _mm_shuffle_epi8(rounded, _mm_setr_epi8(0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1));
    return static_cast<uint32_t>(_mm_cvtsi128_si32(bytes));
}

void GSCpuBackend::DecodeTexture(const GSDrawState &state, uint32_t *out)
{
    const auto &tex = state.context.tex0;
    const int texW = 1 << std::min<int>(tex.tw, 10), texH = 1 << std::min<int>(tex.th, 10);
    // buzz-native: CT32, T8 and T4 read a row at a time, indexed formats through their palette computed once
    // (PS2X_DECODE_VERIFY=1 compares with the texel by texel decoding below)
    static const bool s_verify = std::getenv("PS2X_DECODE_VERIFY") != nullptr;
    // PS2X_GPU_LEAN=1: CT24, CT16, CT16S, T8H, T4HL and T4HH too
    static const bool s_lean = std::getenv("PS2X_GPU_LEAN") && std::atoi(std::getenv("PS2X_GPU_LEAN")) > 0;
    const bool four = tex.psm == GS_PSM_T4 || tex.psm == GS_PSM_T4HL || tex.psm == GS_PSM_T4HH;
    const bool indexed = four || tex.psm == GS_PSM_T8 || tex.psm == GS_PSM_T8H;
    const bool color16 = tex.psm == GS_PSM_CT16 || tex.psm == GS_PSM_CT16S;
    if (m_vram && (tex.psm == GS_PSM_CT32 || tex.psm == GS_PSM_T8 || tex.psm == GS_PSM_T4 ||
                   (s_lean && (indexed || color16 || tex.psm == GS_PSM_CT24))))
    {
        uint32_t palette[256];
        for (uint32_t i = 0; indexed && i < (four ? 16u : 256u); ++i)
            palette[i] = LookupCLUT(state, static_cast<u8>(i), tex.cpsm, tex.csm, tex.csa, tex.psm);
        uint32_t row[1024];
        for (int v = 0; v < texH; ++v)
        {
            GSMem::ReadTextureRowAny(m_vram, tex.psm, tex.tbp0, tex.tbw, static_cast<uint32_t>(v), static_cast<uint32_t>(texW), row);
            uint32_t *dst = out + static_cast<size_t>(v) * texW;
            if (indexed)
                for (int u = 0; u < texW; ++u)
                    dst[u] = palette[row[u] & 0xFFu];
            else if (color16)
                for (int u = 0; u < texW; ++u)
                    dst[u] = applyTexa(state.texa, tex.psm, Rgba5551ToRgba8888(row[u]));
            else
                for (int u = 0; u < texW; ++u)
                    dst[u] = applyTexa(state.texa, tex.psm, row[u]);
        }
        if (!s_verify)
            return;
        static std::vector<uint32_t> fast;
        fast.assign(out, out + static_cast<size_t>(texW) * texH);
        DecodeTextureGeneric(state, out);
        static std::atomic<uint64_t> s_checked{0}, s_bad{0};
        const bool same = std::memcmp(fast.data(), out, fast.size() * 4u) == 0;
        if (!same)
            s_bad.fetch_add(1u);
        if ((s_checked.fetch_add(1u) + 1u) % 500u == 0u || (!same && s_bad.load() <= 4u))
            std::fprintf(stderr, "[gs] decode verify: %llu textures, %llu differing (last psm %u)\n",
                         static_cast<unsigned long long>(s_checked.load()), static_cast<unsigned long long>(s_bad.load()), tex.psm);
        return;
    }
    DecodeTextureGeneric(state, out);
}

void GSCpuBackend::DecodeTextureGeneric(const GSDrawState &state, uint32_t *out)
{
    const auto &tex = state.context.tex0;
    const int texW = 1 << std::min<int>(tex.tw, 10), texH = 1 << std::min<int>(tex.th, 10);
    for (int v = 0; v < texH; ++v)
        for (int u = 0; u < texW; ++u)
        {
            const uint32_t raw = ReadTextureVramUnlocked(tex.psm, tex.tbp0, tex.tbw, u, v);
            uint32_t rgba = 0xFFFF00FFu;
            switch (tex.psm)
            {
            case GS_PSM_CT32:
            case GS_PSM_Z32:
            case GS_PSM_CT24:
            case GS_PSM_Z24:
                rgba = applyTexa(state.texa, tex.psm, raw);
                break;
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
            case GS_PSM_Z16:
            case GS_PSM_Z16S:
                rgba = applyTexa(state.texa, tex.psm, Rgba5551ToRgba8888(raw));
                break;
            case GS_PSM_T8:
            case GS_PSM_T8H:
            case GS_PSM_T4:
            case GS_PSM_T4HL:
            case GS_PSM_T4HH:
                rgba = LookupCLUT(state, static_cast<u8>(raw), tex.cpsm, tex.csm, tex.csa, tex.psm);
                break;
            default:
                break;
            }
            out[static_cast<size_t>(v) * texW + u] = rgba;
        }
}

namespace
{
    // byte offset of (x % 64, y % 32) inside a CT32 page; checked once against the generic writer
    struct Ct32PageTable
    {
        uint16_t offset[32][64];
        Ct32PageTable()
        {
            for (uint32_t y = 0; y < 32u; ++y)
                for (uint32_t x = 0; x < 64u; ++x)
                    offset[y][x] = static_cast<uint16_t>(GSPSMCT32::addrPSMCT32(0u, 1u, x, y));
        }
    };
    const Ct32PageTable &ct32Table() { static const Ct32PageTable table; return table; }
    // page-aligned CT32 rectangles go through the table (the presentation write-backs of the GPU backend)
    bool ct32Fast(uint32_t psm, uint32_t baseBlock, uint32_t vramSize)
    {
        return psm == GS_PSM_CT32 && (baseBlock & 31u) == 0u && vramSize == (4u << 20);
    }
}

void GSCpuBackend::ReadRect(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                            uint32_t *out)
{
    if (m_vram && ct32Fast(psm, baseBlock, m_vramSize))
    {
        const Ct32PageTable &t = ct32Table();
        const uint32_t pagesPerRow = std::max<uint32_t>(bw, 1u);
        for (uint32_t row = 0; row < h; ++row)
        {
            const uint32_t py = y + row;
            for (uint32_t col = 0; col < w; ++col)
            {
                const uint32_t px = x + col;
                const uint32_t page = ((baseBlock >> 5) + (py >> 5) * pagesPerRow + (px >> 6)) & 511u;
                std::memcpy(&out[static_cast<size_t>(row) * w + col], m_vram + page * 8192u + t.offset[py & 31u][px & 63u], 4);
            }
        }
        return;
    }
    const ReadVramFunc read = m_readVramFuncs[psm & 0x3Fu];
    if (!m_vram || !read)
        return;
    for (uint32_t row = 0; row < h; ++row)
        for (uint32_t col = 0; col < w; ++col)
            out[static_cast<size_t>(row) * w + col] = read(m_vram, baseBlock, bw, x + col, y + row);
}

void GSCpuBackend::VramWritten()
{
    m_texturePageCache.Invalidate();
    g_texCacheGeneration.fetch_add(1u, std::memory_order_release);
}

void GSCpuBackend::WriteRect(uint32_t psm, uint32_t baseBlock, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                             const uint32_t *in)
{
    m_texturePageCache.Invalidate();
    g_texCacheGeneration.fetch_add(1u, std::memory_order_release);
    if (m_vram && ct32Fast(psm, baseBlock, m_vramSize))
    {
        const Ct32PageTable &t = ct32Table();
        const uint32_t pagesPerRow = std::max<uint32_t>(bw, 1u);
        for (uint32_t row = 0; row < h; ++row)
        {
            const uint32_t py = y + row;
            for (uint32_t col = 0; col < w; ++col)
            {
                const uint32_t px = x + col;
                const uint32_t page = ((baseBlock >> 5) + (py >> 5) * pagesPerRow + (px >> 6)) & 511u;
                std::memcpy(m_vram + page * 8192u + t.offset[py & 31u][px & 63u], &in[static_cast<size_t>(row) * w + col], 4);
            }
        }
        return;
    }
    const WriteVramFunc write = m_writeVramFuncs[psm & 0x3Fu];
    if (!m_vram || !write)
        return;
    for (uint32_t row = 0; row < h; ++row)
        for (uint32_t col = 0; col < w; ++col)
            write(m_vram, baseBlock, bw, x + col, y + row, in[static_cast<size_t>(row) * w + col]);
}

void GSCpuBackend::DrawSprite(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;
    u32 z1 = static_cast<u32>(v1.z);

    if (x0 > x1)
        std::swap(x0, x1);
    if (y0 > y1)
        std::swap(y0, y1);

    const int unclippedX0 = x0;
    const int unclippedY0 = y0;
    const int spanX = std::max(1, x1 - x0);
    const int spanY = std::max(1, y1 - y0);
    const int unclippedX1 = unclippedX0 + spanX - 1;
    const int unclippedY1 = unclippedY0 + spanY - 1;

    // If the sprite rectangle is fully outside scissor, nothing should render.
    if (unclippedX1 < ctx.scissor.x0 || unclippedX0 > ctx.scissor.x1 ||
        unclippedY1 < ctx.scissor.y0 || unclippedY0 > ctx.scissor.y1)
        return;

    const int drawX0 = clampInt(unclippedX0, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY0 = clampInt(unclippedY0, ctx.scissor.y0, ctx.scissor.y1);
    const int drawX1 = clampInt(unclippedX1, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY1 = clampInt(unclippedY1, ctx.scissor.y0, ctx.scissor.y1);

    const uint64_t alphaReg = ctx.alpha;
    const uint8_t alphaMode = static_cast<uint8_t>(alphaReg & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((alphaReg >> 32) & 0xFFu);

    uint8_t r = v1.r, g = v1.g, b = v1.b, a = v1.a;
    const PixelWriter writer = makePixelWriter(state, m_vram, m_readVramFuncs, m_writeVramFuncs);
    if (state.prim.tme && drawX1 - drawX0 + 1 >= 512 && ctx.frame.fbp == 0u && ownsRow(drawY0))
        buzz::g_gsFinishCount.fetch_add(1u, std::memory_order_relaxed); // full-width blit to the display buffer = one game frame (PS2X_VSYNC_LOG)
    if (g_gsStats.enabled && ownsRow(drawY0))
    {
        ++g_gsStats.sprites;
        g_gsStats.spritePixels += static_cast<uint64_t>(std::max(0, drawX1 - drawX0 + 1)) * static_cast<uint64_t>(std::max(0, drawY1 - drawY0 + 1));
    }

    if (state.prim.tme)
    {
        const auto &tex = ctx.tex0;
        const int texW = state.textureWidth;
        const int texH = state.textureHeight;

        float u0f, v0f, u1f, v1f;
        if (state.prim.fst)
        {
            u0f = static_cast<float>(v0.u >> 4);
            v0f = static_cast<float>(v0.v >> 4);
            u1f = static_cast<float>(v1.u >> 4);
            v1f = static_cast<float>(v1.v >> 4);
        }
        else
        {
            const float q0 = fabsQ(v0.q);
            const float q1 = fabsQ(v1.q);
            u0f = (v0.s / q0) * static_cast<float>(texW);
            v0f = (v0.t / q0) * static_cast<float>(texH);
            u1f = (v1.s / q1) * static_cast<float>(texW);
            v1f = (v1.t / q1) * static_cast<float>(texH);
        }

        float spriteW = static_cast<float>(spanX);
        float spriteH = static_cast<float>(spanY);
        if (spriteW < 1.0f)
            spriteW = 1.0f;
        if (spriteH < 1.0f)
            spriteH = 1.0f;

        const auto spriteRow = [&](int y)
        {
            float ty = (static_cast<float>(y - unclippedY0) + 0.5f) / spriteH;
            float texVf = v0f + (v1f - v0f) * ty;

            for (int x = drawX0; x <= drawX1; ++x)
            {
                float tx = (static_cast<float>(x - unclippedX0) + 0.5f) / spriteW;
                float texUf = u0f + (u1f - u0f) * tx;
                uint32_t texel = 0xFFFF00FFu;
                if (state.prim.fst)
                {
                    const int fixedU = static_cast<int>((texUf * 16.0f) + 0.5f);
                    const int fixedV = static_cast<int>((texVf * 16.0f) + 0.5f);
                    const uint16_t sampleU = static_cast<uint16_t>(clampInt(fixedU, 0, 0xFFFF));
                    const uint16_t sampleV = static_cast<uint16_t>(clampInt(fixedV, 0, 0xFFFF));
                    texel = SampleTexture(state, 0.0f, 0.0f, 1.0f, sampleU, sampleV);
                }
                else
                {
                    texel = SampleTexture(state, texUf / static_cast<float>(texW), texVf / static_cast<float>(texH), 1.0f, 0u, 0u);
                }

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const TextureCombineResult color = combineTexture(tex, r, g, b, a, tr, tg, tb, ta);
                writer.write(x, y, z1, color.r, color.g, color.b, color.a, v1.fog);
            }
        };
        static const bool s_verify = std::getenv("PS2X_GS_VERIFY") != nullptr;
        static uint32_t s_spriteCount = 0;
        if (s_verify && (++s_spriteCount % 4u) == 0u)
        {
            // reference: serial rows on the main thread, then the parallel path from the same VRAM
            std::vector<uint8_t> before(m_vram, m_vram + m_vramSize);
            m_texturePageCache.Invalidate();
            for (int y = drawY0; y <= drawY1; ++y)
                spriteRow(y);
            std::vector<uint8_t> ref(m_vram, m_vram + m_vramSize);
            std::memcpy(m_vram, before.data(), m_vramSize);
            m_texturePageCache.Invalidate();
            g_texCacheGeneration.fetch_add(1u, std::memory_order_release);
            rasterRowsParallel(drawX0, drawY0, drawX1, drawY1, spriteRow);
            size_t diff = 0;
            for (uint32_t i = 0; i < m_vramSize; ++i)
                diff += m_vram[i] != ref[i] ? 1u : 0u;
            std::fprintf(stderr, "[gs-verify] sprite #%u %dx%d tex fbp=%u tbp0=%u: %zu bytes differ\n", s_spriteCount,
                         drawX1 - drawX0 + 1, drawY1 - drawY0 + 1, ctx.frame.fbp, ctx.tex0.tbp0, diff);
        }
        else
            rasterRowsParallel(drawX0, drawY0, drawX1, drawY1, spriteRow);
    }
    else
    {
        rasterRowsParallel(drawX0, drawY0, drawX1, drawY1, [&](int y)
                           {
            for (int x = drawX0; x <= drawX1; ++x)
                writer.write(x, y, z1, r, g, b, a, v1.fog); });
    }
}

void GSCpuBackend::DrawTriangle(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const GSVertex &v2 = batch.vertices[2];
    const auto &ctx = state.context;

    // buzz-native: the offset keeps its 1/16 pixel fraction, as the vertices do (Buzz draws its second field with
    // Y and OFY both half a pixel higher: truncating OFY alone shifted that field by half a line)
    const float ofx = static_cast<float>(ctx.xyoffset.ofx) / 16.0f;
    const float ofy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;

    float fx0 = v0.x - ofx;
    float fy0 = v0.y - ofy;
    float fx1 = v1.x - ofx;
    float fy1 = v1.y - ofy;
    float fx2 = v2.x - ofx;
    float fy2 = v2.y - ofy;

    int minX = static_cast<int>(std::floor(std::min({fx0, fx1, fx2})));
    int maxX = static_cast<int>(std::ceil(std::max({fx0, fx1, fx2})));
    int minY = static_cast<int>(std::floor(std::min({fy0, fy1, fy2})));
    int maxY = static_cast<int>(std::ceil(std::max({fy0, fy1, fy2})));

    minX = clampInt(minX, ctx.scissor.x0, ctx.scissor.x1);
    maxX = clampInt(maxX, ctx.scissor.x0, ctx.scissor.x1);
    minY = clampInt(minY, ctx.scissor.y0, ctx.scissor.y1);
    maxY = clampInt(maxY, ctx.scissor.y0, ctx.scissor.y1);

    float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
    if (std::fabs(denom) < 0.001f)
        return;

    const float winding = (denom < 0.0f) ? -1.0f : 1.0f;
    const float invAbsDenom = 1.0f / std::fabs(denom);
    constexpr float kEdgeEpsilon = 1.0e-4f;
    std::array<uint64_t, 3> *statSlot = nullptr;
    std::atomic<uint64_t> triCovered{0};
    if (g_gsStats.enabled && ownsRow(minY))
    {
        ++g_gsStats.tris;
        const uint64_t bbox = static_cast<uint64_t>(std::max(0, maxX - minX + 1)) * static_cast<uint64_t>(std::max(0, maxY - minY + 1));
        g_gsStats.bboxPixels += bbox;
        g_gsStats.maybePrint();
        statSlot = &g_gsStats.byState[{ctx.frame.fbp, ctx.frame.psm, state.prim.tme, state.prim.abe,
                                       static_cast<uint32_t>((ctx.test >> 17) & 3u) | (ctx.zbuf.zmask ? 4u : 0u), ctx.frame.fbw}];
        (*statSlot)[0] += 1;
        (*statSlot)[1] += bbox;
    }

    // Per-row span: w_i(px) = A_i * px + B_i(py) is linear, so the pixels passing the edge tests form one
    // interval per row. It is solved in double and widened by 2 pixels; each pixel is still tested with the
    // exact float expressions below, so coverage is unchanged (only empty bounding-box pixels are skipped).
    const double A0 = static_cast<double>(fy1 - fy2) * winding * invAbsDenom;
    const double A1 = static_cast<double>(fy2 - fy0) * winding * invAbsDenom;
    const double A2 = -A0 - A1;
    const auto spanForRow = [&](float py, int &x0, int &x1)
    {
        const double B0 = (static_cast<double>(fy1 - fy2) * -fx2 + static_cast<double>(fx2 - fx1) * (py - fy2)) * winding * invAbsDenom;
        const double B1 = (static_cast<double>(fy2 - fy0) * -fx2 + static_cast<double>(fx0 - fx2) * (py - fy2)) * winding * invAbsDenom;
        const double B2 = 1.0 - B0 - B1;
        double lo = static_cast<double>(minX), hi = static_cast<double>(maxX) + 1.0;
        const double A[3] = {A0, A1, A2};
        const double B[3] = {B0, B1, B2};
        for (int i = 0; i < 3; ++i)
        {
            if (std::fabs(A[i]) < 1.0e-6)
                continue; // edge almost parallel to the row: keep the per-pixel test only
            // float rounding of w (~1e-5) moves the bound by ~1e-5 / |A| pixels
            const double margin = 1.0e-5 / std::fabs(A[i]);
            const double bound = (-static_cast<double>(kEdgeEpsilon) - B[i]) / A[i];
            if (A[i] > 0.0)
                lo = std::max(lo, bound - margin);
            else
                hi = std::min(hi, bound + margin);
        }
        // px = x + 0.5
        x0 = std::max(minX, static_cast<int>(std::floor(std::max(lo - 0.5, -1.0e9))) - 2);
        x1 = std::min(maxX, static_cast<int>(std::ceil(std::min(hi - 0.5, 1.0e9))) + 2);
    };

    const PixelWriter writer = makePixelWriter(state, m_vram, m_readVramFuncs, m_writeVramFuncs);
    bool useSpans = true;
    const bool needZ = ((ctx.test >> 17) & 3u) >= 2u || !ctx.zbuf.zmask;
    // vertex attributes as the interpolation reads them, loaded once (the pixel writes go through function
    // pointers, so the compiler cannot keep them in registers across pixels by itself)
    struct VertexAttributes
    {
        float r, g, b, a, u, v, s, t, q, fog;
        double z;
    };
    const auto attributes = [](const GSVertex &vertex)
    {
        return VertexAttributes{static_cast<float>(vertex.r), static_cast<float>(vertex.g), static_cast<float>(vertex.b),
                                static_cast<float>(vertex.a), static_cast<float>(vertex.u), static_cast<float>(vertex.v),
                                vertex.s, vertex.t, vertex.q, static_cast<float>(vertex.fog), vertex.z};
    };
    const VertexAttributes at0 = attributes(v0), at1 = attributes(v1), at2 = attributes(v2);
    const bool iip = state.prim.iip, tme = state.prim.tme, fst = state.prim.fst, fge = state.prim.fge;
    const auto rasterRow = [&](int y)
    {
        float py = static_cast<float>(y) + 0.5f;
        int spanX0 = minX, spanX1 = maxX;
        if (useSpans)
            spanForRow(py, spanX0, spanX1);
        uint32_t covered = 0;
        if (g_gsStats.enabled && spanX1 >= spanX0)
            g_gsStats.spanPixels.fetch_add(static_cast<uint64_t>(spanX1 - spanX0 + 1), std::memory_order_relaxed);
        for (int x = spanX0; x <= spanX1; ++x)
        {
            float px = static_cast<float>(x) + 0.5f;

            float w0 = (((fy1 - fy2) * (px - fx2) + (fx2 - fx1) * (py - fy2)) * winding) * invAbsDenom;
            float w1 = (((fy2 - fy0) * (px - fx2) + (fx0 - fx2) * (py - fy2)) * winding) * invAbsDenom;
            float w2 = 1.0f - w0 - w1;

            if (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon)
                continue;
            ++covered;

            // depth only matters to a depth test or a depth write (WritePixel ignores it otherwise)
            const double z = needZ ? at0.z * w0 + at1.z * w1 + at2.z * w2 : 0.0;

            uint8_t r, g, b, a;
            if (iip)
            {
                r = clampU8(static_cast<int>(at0.r * w0 + at1.r * w1 + at2.r * w2));
                g = clampU8(static_cast<int>(at0.g * w0 + at1.g * w1 + at2.g * w2));
                b = clampU8(static_cast<int>(at0.b * w0 + at1.b * w1 + at2.b * w2));
                a = clampU8(static_cast<int>(at0.a * w0 + at1.a * w1 + at2.a * w2));
            }
            else
            {
                r = v2.r;
                g = v2.g;
                b = v2.b;
                a = v2.a;
            }

            if (tme)
            {
                float is, it, iq;
                uint16_t iu, iv;
                if (fst)
                {
                    iu = static_cast<uint16_t>(at0.u * w0 + at1.u * w1 + at2.u * w2);
                    iv = static_cast<uint16_t>(at0.v * w0 + at1.v * w1 + at2.v * w2);
                    is = 0.0f;
                    it = 0.0f;
                    iq = 1.0f;
                }
                else
                {
                    // The GS DDA interpolates the homogeneous S, T and Q
                    // values. Texel coordinates are calculated from S/Q and
                    // T/Q only after interpolation.
                    is = at0.s * w0 + at1.s * w1 + at2.s * w2;
                    it = at0.t * w0 + at1.t * w1 + at2.t * w2;
                    iq = at0.q * w0 + at1.q * w1 + at2.q * w2;
                    iu = 0;
                    iv = 0;
                }

                uint32_t texel = SampleTexture(state, is, it, iq, iu, iv);

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const auto &tex = ctx.tex0;
                const uint8_t shadeR = r;
                const uint8_t shadeG = g;
                const uint8_t shadeB = b;
                const uint8_t shadeA = a;
                const TextureCombineResult color = combineTexture(tex, shadeR, shadeG, shadeB, shadeA, tr, tg, tb, ta);

                r = color.r;
                g = color.g;
                b = color.b;
                a = color.a;
            }

            const uint8_t fog = fge ? clampU8(static_cast<int>(at0.fog * w0 + at1.fog * w1 + at2.fog * w2)) : 0u;
            writer.write(x, y, static_cast<u32>(z + 0.5), r, g, b, a, fog);
        }
        if (g_gsStats.enabled)
        {
            g_gsStats.coveredPixels.fetch_add(covered, std::memory_order_relaxed);
            triCovered.fetch_add(covered, std::memory_order_relaxed);
        }
    };

    // PS2X_GS_VERIFY=N: every Nth triangle is also drawn by the reference serial bounding-box loop on a copy
    // of VRAM and the two results are compared byte for byte.
    static const uint32_t s_verifyEvery = []
    {
        const char *env = std::getenv("PS2X_GS_VERIFY");
        return env ? static_cast<uint32_t>(std::max(1, std::atoi(env))) : 0u;
    }();
    static uint32_t s_verifyCount = 0, s_verified = 0, s_mismatches = 0;
    std::vector<uint8_t> verifyBefore, verifyRef;
    const bool verify = s_verifyEvery != 0u && (++s_verifyCount % s_verifyEvery) == 0u;
    if (verify)
    {
        verifyBefore.assign(m_vram, m_vram + m_vramSize);
        m_texturePageCache.Invalidate();
        useSpans = false;
        for (int y = minY; y <= maxY; ++y)
            rasterRow(y);
        verifyRef.assign(m_vram, m_vram + m_vramSize);
        std::memcpy(m_vram, verifyBefore.data(), m_vramSize);
        m_texturePageCache.Invalidate();
        g_texCacheGeneration.fetch_add(1u, std::memory_order_release);
        useSpans = true;
    }

    if (g_gsStats.enabled && ownsRow(minY) && static_cast<int64_t>(maxX - minX + 1) * (maxY - minY + 1) >= 12000)
        g_gsStats.parallelTris.fetch_add(1u, std::memory_order_relaxed);
    rasterRowsParallel(minX, minY, maxX, maxY, rasterRow);
    if (statSlot)
        (*statSlot)[2] += triCovered.load(std::memory_order_relaxed);

    if (verify)
    {
        size_t diff = 0;
        for (uint32_t i = 0; i < m_vramSize; ++i)
            diff += m_vram[i] != verifyRef[i] ? 1u : 0u;
        ++s_verified;
        if (diff != 0u)
            ++s_mismatches;
        if (diff != 0u || (s_verified % 500u) == 0u)
            std::fprintf(stderr, "[gs-verify] tri #%u bbox=%dx%d tme=%u: %zu bytes differ (%u mismatching of %u checked)\n",
                         s_verifyCount, maxX - minX + 1, maxY - minY + 1, state.prim.tme, diff, s_mismatches, s_verified);
    }
}

void GSCpuBackend::DrawLine(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;

    int dx = std::abs(x1 - x0);
    int dy = -std::abs(y1 - y0);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    int totalSteps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    if (totalSteps == 0)
        totalSteps = 1;
    int step = 0;

    for (;;)
    {
        float t = static_cast<float>(step) / static_cast<float>(totalSteps);
        uint8_t r, g, b, a;
        if (state.prim.iip)
        {
            r = clampU8(static_cast<int>(v0.r + (v1.r - v0.r) * t));
            g = clampU8(static_cast<int>(v0.g + (v1.g - v0.g) * t));
            b = clampU8(static_cast<int>(v0.b + (v1.b - v0.b) * t));
            a = clampU8(static_cast<int>(v0.a + (v1.a - v0.a) * t));
        }
        else
        {
            r = v1.r;
            g = v1.g;
            b = v1.b;
            a = v1.a;
        }

        double z = (v0.z + (v1.z - v0.z) * t);
        const uint8_t fog = clampU8(static_cast<int>(v0.fog + (v1.fog - v0.fog) * t));
        if (ownsRow(y0))
            WritePixel(state, x0, y0, static_cast<u32>(z), r, g, b, a, fog);

        if (x0 == x1 && y0 == y1)
            break;

        int e2 = 2 * err;
        if (e2 >= dy)
        {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx)
        {
            err += dx;
            y0 += sy;
        }
        ++step;
    }
}

void GSCpuBackend::BeginTransferNow(const GSTransferCommand &command)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_transfer = command;
    m_transferState.x = command.trxpos.dsax;
    m_transferState.y = command.trxpos.dsay;
    m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
    m_transferState.copiedPixels = 0u;
    m_transferState.direction = command.direction;
    m_transferState.localToHostPendingBytes = 0u;
    m_uploadCarryBytes = 0u;

    if (command.direction == 2u)
        PerformLocalToLocalTransfer();
    else if (command.direction == 1u)
        PerformLocalToHostTransfer();
}

void GSCpuBackend::UploadImageNow(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!data || sizeBytes == 0u || !m_vram || m_transferState.direction != 0u)
        return;
    if (m_transfer.trxreg.rrw == 0u || m_transfer.trxreg.rrh == 0u || m_transferState.totalPixels == 0u)
        return;
    // the host data is one stream: a 24-bit pixel split by the previous upload is completed with this one's bytes
    std::vector<uint8_t> joined;
    if (m_uploadCarryBytes != 0u)
    {
        joined.assign(m_uploadCarry, m_uploadCarry + m_uploadCarryBytes);
        joined.insert(joined.end(), data, data + sizeBytes);
        m_uploadCarryBytes = 0u;
        data = joined.data();
        sizeBytes = static_cast<uint32_t>(joined.size());
    }

    // This is a software read cache, not the GS hardware texture cache. New
    // uploads must not leave its copied page behind for DecodeTexture/CLUT.
    m_texturePageCache.Invalidate();
    g_texCacheGeneration.fetch_add(1u, std::memory_order_release);
    const uint32_t dbp = m_transfer.bitbltbuf.dbp;
    const uint32_t dbw = std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u);
    const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t dsax = m_transfer.trxpos.dsax;
    uint32_t offset = 0u;

    // buzz-native: the position advances incrementally (x = dsax + copied % rrw, y = dsay + copied / rrw), one
    // division per packet instead of two per pixel
    uint32_t column = m_transferState.copiedPixels % rrw;
    m_transferState.x = dsax + column;
    m_transferState.y = m_transfer.trxpos.dsay + m_transferState.copiedPixels / rrw;
    auto advancePixel = [&](uint32_t count)
    {
        const uint32_t totalPixels = m_transferState.totalPixels;
        const uint32_t before = m_transferState.copiedPixels;
        m_transferState.copiedPixels = std::min<uint32_t>(totalPixels, before + count);

        if (m_transferState.copiedPixels >= totalPixels)
        {
            m_transferState.direction = 3u;
            m_transferState.totalPixels = 0u;
            return;
        }

        column += m_transferState.copiedPixels - before;
        while (column >= rrw)
        {
            column -= rrw;
            ++m_transferState.y;
        }
        m_transferState.x = dsax + column;
    };

    while (offset < sizeBytes && m_transferState.direction == 0u)
    {
        switch (dpsm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        {
            if (sizeBytes - offset < 4u)
                return;
            if (dpsm == GS_PSM_CT32)
            {
                // buzz-native: the rest of the row (or of the data) at once, RenderWare uploads its textures each frame
                const uint32_t run = std::min<uint32_t>({(sizeBytes - offset) / 4u, rrw - column,
                                                         m_transferState.totalPixels - m_transferState.copiedPixels});
                GSMem::WriteCT32Row(m_vram, dbp, dbw, m_transferState.x, m_transferState.y, data + offset, run);
                offset += 4u * run;
                advancePixel(run);
                break;
            }
            uint32_t value = 0u;
            std::memcpy(&value, data + offset, sizeof(value));
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 4u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_CT24:
        case GS_PSM_Z24:
        {
            if (sizeBytes - offset < 3u)
            {
                m_uploadCarryBytes = sizeBytes - offset;
                std::memcpy(m_uploadCarry, data + offset, m_uploadCarryBytes);
                return;
            }
            const uint32_t value = static_cast<uint32_t>(data[offset]) |
                                   (static_cast<uint32_t>(data[offset + 1u]) << 8u) |
                                   (static_cast<uint32_t>(data[offset + 2u]) << 16u);
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 3u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
        {
            if (sizeBytes - offset < 2u)
                return;
            if (dpsm == GS_PSM_CT16 || dpsm == GS_PSM_CT16S)
            {
                const uint32_t run = std::min<uint32_t>({(sizeBytes - offset) / 2u, rrw - column,
                                                         m_transferState.totalPixels - m_transferState.copiedPixels});
                (dpsm == GS_PSM_CT16 ? GSMem::WriteCT16Row : GSMem::WriteCT16SRow)(m_vram, dbp, dbw, m_transferState.x,
                                                                                   m_transferState.y, data + offset, run);
                offset += 2u * run;
                advancePixel(run);
                break;
            }
            uint16_t value = 0u;
            std::memcpy(&value, data + offset, sizeof(value));
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 2u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_T8:
        case GS_PSM_T8H:
            if (dpsm == GS_PSM_T8)
            {
                const uint32_t run = std::min<uint32_t>({sizeBytes - offset, rrw - column,
                                                         m_transferState.totalPixels - m_transferState.copiedPixels});
                GSMem::WriteT8Row(m_vram, dbp, dbw, m_transferState.x, m_transferState.y, data + offset, run);
                offset += run;
                advancePixel(run);
                break;
            }
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, data[offset++]);
            advancePixel(1u);
            break;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
        {
            const uint8_t packed = data[offset++];
            const uint32_t firstPixel = m_transferState.copiedPixels;
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, packed & 0x0Fu);
            if (firstPixel + 1u < m_transferState.totalPixels)
            {
                const bool wraps = column + 1u >= rrw;
                WriteVramUnlocked(dpsm, dbp, dbw, wraps ? dsax : m_transferState.x + 1u,
                                  wraps ? m_transferState.y + 1u : m_transferState.y, (packed >> 4u) & 0x0Fu);
            }
            advancePixel(std::min<uint32_t>(2u, m_transferState.totalPixels - firstPixel));
            break;
        }
        default:
            return;
        }
    }
}

void GSCpuBackend::PerformLocalToLocalTransfer()
{
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t total = rrw * rrh;
    if (total == 0u)
    {
        m_transferState.direction = 3u;
        return;
    }

    m_texturePageCache.Invalidate();
    g_texCacheGeneration.fetch_add(1u, std::memory_order_release);
    for (uint32_t pixel = 0; pixel < total; ++pixel)
    {
        uint32_t x = pixel % rrw;
        uint32_t y = pixel / rrw;
        if ((m_transfer.trxpos.dir & 0x2u) != 0u)
            x = rrw - x - 1u;
        if ((m_transfer.trxpos.dir & 0x1u) != 0u)
            y = rrh - y - 1u;

        const uint32_t value = ReadVramUnlocked(m_transfer.bitbltbuf.spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u),
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        WriteVramUnlocked(m_transfer.bitbltbuf.dpsm,
                          m_transfer.bitbltbuf.dbp,
                          std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u),
                          x + m_transfer.trxpos.dsax,
                          y + m_transfer.trxpos.dsay,
                          value);
    }

    m_transferState.copiedPixels = total;
    m_transferState.direction = 3u;
}

void GSCpuBackend::PerformLocalToHostTransfer()
{
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t sbw = std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u);
    const uint8_t spsm = m_transfer.bitbltbuf.spsm;
    const uint32_t bpp = static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(spsm)));
    const uint32_t total = rrw * rrh;
    m_localToHostBuffer.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);

    for (uint32_t pixel = 0u; pixel < total; ++pixel)
    {
        const uint32_t x = pixel % rrw;
        const uint32_t y = pixel / rrw;
        const uint32_t value = ReadVramUnlocked(spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                sbw,
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        switch (bpp)
        {
        case 32:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 24u));
            break;
        case 24:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            break;
        case 16:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            break;
        case 8:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            break;
        case 4:
        {
            if ((pixel & 1u) != 0u)
                break;
            uint32_t next = 0u;
            if (pixel + 1u < total)
            {
                const uint32_t nextPixel = pixel + 1u;
                const uint32_t nextX = nextPixel % rrw;
                const uint32_t nextY = nextPixel / rrw;
                next = ReadVramUnlocked(spsm, m_transfer.bitbltbuf.sbp, sbw,
                                        nextX + m_transfer.trxpos.ssax,
                                        nextY + m_transfer.trxpos.ssay);
            }
            m_localToHostBuffer.push_back(static_cast<uint8_t>((value & 0x0Fu) | ((next & 0x0Fu) << 4u)));
            break;
        }
        default:
            break;
        }
    }

    m_transferState.copiedPixels = total;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size();
}

uint32_t GSCpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    Drain();
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!dst || maxBytes == 0u || m_localToHostReadPos >= m_localToHostBuffer.size())
        return 0u;
    const size_t count = std::min<size_t>(maxBytes, m_localToHostBuffer.size() - m_localToHostReadPos);
    std::memcpy(dst, m_localToHostBuffer.data() + m_localToHostReadPos, count);
    m_localToHostReadPos += count;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size() - m_localToHostReadPos;
    return static_cast<uint32_t>(count);
}

bool GSCpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    Drain();
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || context.frame.fbw == 0u)
        return false;

    const uint32_t x0 = context.scissor.x0;
    const uint32_t x1 = std::max<uint32_t>(x0, context.scissor.x1);
    const uint32_t y0 = context.scissor.y0;
    const uint32_t y1 = std::max<uint32_t>(y0, context.scissor.y1);
    uint8_t r = static_cast<uint8_t>(rgba);
    uint8_t g = static_cast<uint8_t>(rgba >> 8u);
    uint8_t b = static_cast<uint8_t>(rgba >> 16u);
    uint8_t a = static_cast<uint8_t>(rgba >> 24u);
    if ((context.fba & 1ull) != 0ull && context.frame.psm != GS_PSM_CT24)
        a |= 0x80u;

    const uint32_t fbp = GSInternal::framePageBaseToBlock(context.frame.fbp);
    const uint32_t fbw = std::max<uint32_t>(context.frame.fbw, 1u);
    if (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT24)
    {
        const uint32_t source = static_cast<uint32_t>(r) |
                                (static_cast<uint32_t>(g) << 8u) |
                                (static_cast<uint32_t>(b) << 16u) |
                                (static_cast<uint32_t>(a) << 24u);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint32_t pixel = source;
                if (context.frame.fbmsk != 0u)
                {
                    const uint32_t old = ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y);
                    pixel = (pixel & ~context.frame.fbmsk) | (old & context.frame.fbmsk);
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }

    if (context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S)
    {
        const uint16_t source = encodeFramePixelPSMCT16(r, g, b, a);
        const uint16_t mask = static_cast<uint16_t>(context.frame.fbmsk);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint16_t pixel = source;
                if (mask != 0u)
                {
                    const uint16_t old = static_cast<uint16_t>(ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y));
                    pixel = static_cast<uint16_t>((pixel & ~mask) | (old & mask));
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }
    return false;
}

bool GSCpuBackend::CopyFrameToHostRgba(const GSFrameReg &frame,
                                       uint32_t width,
                                       uint32_t height,
                                       std::vector<uint8_t> &outPixels,
                                       bool preserveAlpha,
                                       bool useLocalMemoryLayout,
                                       bool frameBaseIsPages,
                                       uint32_t sourceOriginX,
                                       uint32_t sourceOriginY) const
{
    if (!m_vram || m_vramSize == 0u)
        return false;

    outPixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
    const uint32_t baseBytes = frameBaseIsPages ? frame.fbp * 8192u : frame.fbp * 256u;
    const uint32_t basePtr = frameBaseIsPages ? GSInternal::framePageBaseToBlock(frame.fbp) : frame.fbp;
    const uint32_t fbw = frame.fbw ? frame.fbw : kHostFrameWidth / 64u;
    const uint32_t bytesPerPixel = (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S) ? 2u : 4u;
    const uint32_t stride = fbw * 64u * bytesPerPixel;

    for (uint32_t y = 0; y < height; ++y)
    {
        uint8_t *dst = outPixels.data() + y * kHostFrameWidth * 4u;
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint32_t sx = sourceOriginX + x;
            const uint32_t sy = sourceOriginY + y;
            if (frame.psm == GS_PSM_CT32 || frame.psm == GS_PSM_CT24)
            {
                uint32_t color = 0u;
                if (useLocalMemoryLayout)
                    color = ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy);
                else
                {
                    const uint32_t pixelBytes = frame.psm == GS_PSM_CT24 ? 3u : 4u;
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * pixelBytes;
                    if (offset + pixelBytes > m_vramSize)
                        return false;
                    color = m_vram[offset] | (static_cast<uint32_t>(m_vram[offset + 1u]) << 8u) |
                            (static_cast<uint32_t>(m_vram[offset + 2u]) << 16u);
                    if (pixelBytes == 4u)
                        color |= static_cast<uint32_t>(m_vram[offset + 3u]) << 24u;
                }
                dst[x * 4u] = static_cast<uint8_t>(color);
                dst[x * 4u + 1u] = static_cast<uint8_t>(color >> 8u);
                dst[x * 4u + 2u] = static_cast<uint8_t>(color >> 16u);
                dst[x * 4u + 3u] = preserveAlpha && frame.psm != GS_PSM_CT24 ? static_cast<uint8_t>(color >> 24u) : 255u;
            }
            else if (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S)
            {
                uint16_t color = 0u;
                if (useLocalMemoryLayout)
                    color = static_cast<uint16_t>(ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy));
                else
                {
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * 2u;
                    if (offset + 2u > m_vramSize)
                        return false;
                    std::memcpy(&color, m_vram + offset, sizeof(color));
                }
                const uint32_t r = color & 31u;
                const uint32_t g = (color >> 5u) & 31u;
                const uint32_t b = (color >> 10u) & 31u;
                dst[x * 4u] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
                dst[x * 4u + 1u] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
                dst[x * 4u + 2u] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
                dst[x * 4u + 3u] = preserveAlpha ? ((color & 0x8000u) ? 0x80u : 0u) : 255u;
            }
            else
            {
                outPixels.clear();
                return false;
            }
        }
    }
    return true;
}

PresentationFrame GSCpuBackend::Present(const GSPresentationRequest &request)
{
    Drain();
    // Snapshot local memory under the backend lock, then perform the expensive
    // display conversion without holding the producer-side raster lock.
    thread_local std::vector<uint8_t> snapshot;
    SnapshotVram(snapshot);
    if (snapshot.empty())
        return {};

    thread_local GSCpuBackend snapshotBackend;
    snapshotBackend.Initialize(snapshot.data(), static_cast<uint32_t>(snapshot.size()));
    return snapshotBackend.PresentFromLocalMemory(request);
}

PresentationFrame GSCpuBackend::PresentFromLocalMemory(const GSPresentationRequest &request)
{
    PresentationFrame result{};
    const GSPmodeState pmode = decodePmode(request.pmode);
    const GSSmode2State smode2 = decodeSMode2(request.smode2);
    const bool fieldMode = smode2.interlaced && !smode2.frameMode;
    const bool oddField = (request.vsyncTick & 1ull) != 0ull;
    const GSFrameReg displayFrame1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg displayFrame2 = decodeDisplayFrame(request.dispfb2);
    const GSDisplayReadOrigin origin1 = decodeDisplayReadOrigin(request.dispfb1);
    const GSDisplayReadOrigin origin2 = decodeDisplayReadOrigin(request.dispfb2);
    uint32_t width1 = 0u, height1 = 0u, width2 = 0u, height2 = 0u;
    decodeDisplaySize(request.display1, width1, height1);
    decodeDisplaySize(request.display2, width2, height2);
    const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, displayFrame1);
    const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, displayFrame2);
    if (!valid1 && !valid2)
        return result;

    auto copySource = [&](const GSFrameReg &displayFrame,
                          const GSDisplayReadOrigin &origin,
                          uint32_t width,
                          uint32_t height,
                          bool allowPreferred,
                          bool preserveAlpha,
                          GSFrameReg &selected,
                          std::vector<uint8_t> &pixels,
                          bool &usedPreferred) -> bool
    {
        selected = displayFrame;
        pixels.clear();
        usedPreferred = false;
        if (allowPreferred && request.hasPreferredSource && request.preferredDestFbp == displayFrame.fbp &&
            (request.preferredSource.fbw != 0u || request.preferredSource.fbp != displayFrame.fbp) &&
            CopyFrameToHostRgba(request.preferredSource, width, height, pixels, preserveAlpha, true, false, 0u, 0u))
        {
            selected = request.preferredSource;
            usedPreferred = true;
        }
        if (pixels.empty() && !CopyFrameToHostRgba(displayFrame, width, height, pixels, preserveAlpha, true, true, origin.x, origin.y))
            return false;

        if (!usedPreferred && displayFrame.fbp == 0u && countNonBlackPixels(pixels, width, height) == 0u)
        {
            for (const GSFrameReg &candidate : request.contextFrames)
            {
                if (candidate.fbp == selected.fbp && candidate.fbw == selected.fbw && candidate.psm == selected.psm)
                    continue;
                std::vector<uint8_t> candidatePixels;
                if (!CopyFrameToHostRgba(candidate, width, height, candidatePixels, preserveAlpha, true, true, 0u, 0u))
                    continue;
                if (countNonBlackPixels(candidatePixels, width, height) == 0u)
                    continue;
                selected = candidate;
                pixels.swap(candidatePixels);
                break;
            }
        }
        return true;
    };

    if (valid1 && valid2)
    {
        GSFrameReg selected1{}, selected2{};
        std::vector<uint8_t> crt1, crt2;
        bool preferred1 = false, preferred2 = false;
        if (copySource(displayFrame1, origin1, width1, height1, false, true, selected1, crt1, preferred1) &&
            copySource(displayFrame2, origin2, width2, height2, false, true, selected2, crt2, preferred2))
        {
            result.width = std::max(width1, width2);
            result.height = std::max(height1, height2);
            result.pixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
            const uint8_t bgR = static_cast<uint8_t>(request.bgcolor);
            const uint8_t bgG = static_cast<uint8_t>(request.bgcolor >> 8u);
            const uint8_t bgB = static_cast<uint8_t>(request.bgcolor >> 16u);
            for (uint32_t y = 0; y < result.height; ++y)
                for (uint32_t x = 0; x < result.width; ++x)
                {
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    dst[0] = bgR;
                    dst[1] = bgG;
                    dst[2] = bgB;
                    dst[3] = pmode.alp;
                }
            if (!pmode.slbg)
                for (uint32_t y = 0; y < height2; ++y)
                    std::memcpy(result.pixels.data() + y * kHostFrameWidth * 4u, crt2.data() + y * kHostFrameWidth * 4u, width2 * 4u);
            for (uint32_t y = 0; y < height1; ++y)
                for (uint32_t x = 0; x < width1; ++x)
                {
                    const uint8_t *src = crt1.data() + (y * kHostFrameWidth + x) * 4u;
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    const uint32_t factor = pmode.mmod ? pmode.alp : std::min<uint32_t>(255u, static_cast<uint32_t>(src[3]) * 2u);
                    dst[0] = blendPresentationChannel(src[0], dst[0], factor);
                    dst[1] = blendPresentationChannel(src[1], dst[1], factor);
                    dst[2] = blendPresentationChannel(src[2], dst[2], factor);
                    dst[3] = pmode.amod ? dst[3] : src[3];
                }
            normalizePresentationAlpha(result.pixels, result.width, result.height);
            if (fieldMode)
                applyFieldPresentation(result.pixels, result.width, result.height, oddField);
            result.displayFbp = displayFrame1.fbp;
            result.sourceFbp = selected1.fbp;
            return result;
        }
    }

    const GSFrameReg &displayFrame = valid1 ? displayFrame1 : displayFrame2;
    const GSDisplayReadOrigin &origin = valid1 ? origin1 : origin2;
    result.width = valid1 ? width1 : width2;
    result.height = valid1 ? height1 : height2;
    GSFrameReg selected = displayFrame;
    const bool halfHeightFields = smode2.interlaced && smode2.frameMode && result.height >= 2u;
    if (!copySource(displayFrame, origin, result.width, halfHeightFields ? result.height / 2u : result.height, true,
                    false, selected, result.pixels, result.usedPreferred))
        return {};
    if (halfHeightFields)
        doublePresentationLines(result.pixels, result.width, result.height);
    if (fieldMode)
        applyFieldPresentation(result.pixels, result.width, result.height, oddField);
    normalizePresentationAlpha(result.pixels, result.width, result.height);
    result.displayFbp = displayFrame.fbp;
    result.sourceFbp = selected.fbp;
    return result;
}
