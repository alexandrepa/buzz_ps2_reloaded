// buzz-native: texture uploads of RenderWare identified by their RwRaster, see rw_raster.h.
//
// The texture cache of sky2 uploads a raster each time a material needs it and it is not resident in its VRAM area:
// mostly the same few dozen rasters each frame, unchanged (voie V6: 98.5 % of the uploads in a round). The upload
// hook registers the raster's pixels and palette addresses; the native image upload path asks about each upload.
#include "rw_raster.h"
#include "rw_trace_format.h"
#include "ps2_runtime.h"
#include "../game_profile.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <unordered_map>

namespace
{
    using namespace rwtrace;
    uint32_t kUploadRaster = 0; // rw._skyTexCacheUploadRaster(RwRaster *, ...)
    // functions after which a raster's content may differ: (void *, RwRaster *, flags) driver entries, and
    // _rwSkyRasterSetImage(RwRaster *, RwImage *, flags); both a0 and a1 count as rasters (an extra version is harmless)
    constexpr const char *kVersionHookNames[] = {
        "rw.SkyRasterLock", "rw.SkyRasterUnlock", "rw.SkyRasterLockPalette", "rw.SkyRasterUnlockPalette",
        "rw.SkyRasterCreate", "rw.SkyRasterDestroy", "rw._rwSkyRasterSetImage",
    };
    uint32_t kVersionHooks[std::size(kVersionHookNames)] = {};

    constexpr uint32_t kBlockHeader = 0x50u; // A+D tag, TRXPOS, TRXREG, TRXDIR, IMAGE tag before the pixels (palette)
    constexpr uint32_t kMaxParts = 4u;      // IMAGE packets in one block
    // IMAGE packets up to this size (a palette of 256 colours) go as they are: the game animates some palettes by
    // writing them directly, without RwRasterLockPalette (menu: raster 0136a5b0)
    constexpr uint32_t kSmallImage = 64u;

    struct Image
    {
        uint32_t raster = 0, version = 0, qwc = 0; // version recorded (0: none)
        uint32_t ids[kMaxParts] = {};
    };

    PS2Runtime *g_rt = nullptr;
    std::unordered_map<uint32_t, PS2Runtime::RecompiledFunction> g_original;
    std::mutex g_mutex; // EE thread in practice: hooks and DMA kicks
    std::unordered_map<uint32_t, uint32_t> g_version; // raster -> version (from 1)
    std::unordered_map<uint32_t, Image> g_images;     // block of the pixels or palette -> its raster
    uint32_t g_nextId = 1;
    bool g_verify = false;
    uint64_t g_reportEvery = 20000; // uploads, PS2X_RWRASTER_REPORT
    uint64_t g_uploads = 0, g_records = 0, g_replays = 0, g_verifies = 0, g_refused = 0, g_replayBytes = 0;

    uint32_t &version(uint32_t raster)
    {
        uint32_t &v = g_version[raster];
        if (!v)
            v = 1;
        return v;
    }

    void report()
    {
        std::fprintf(stderr, "[rwraster] %llu envois de rasters ; blocs enregistrés %llu, rejoués %llu (%.0f Kio en moins), "
                             "vérifiés %llu, refusés %llu ; %zu rasters\n",
                     static_cast<unsigned long long>(g_uploads), static_cast<unsigned long long>(g_records),
                     static_cast<unsigned long long>(g_replays), g_replayBytes / 1024.0, static_cast<unsigned long long>(g_verifies),
                     static_cast<unsigned long long>(g_refused), g_version.size());
    }

    // the A+D packet carrying a marker; eop: the IMAGE packet's it stands for
    void marker(std::vector<uint8_t> &out, uint32_t op, uint32_t id, uint64_t eop)
    {
        const uint64_t q[4] = {1ull | eop | (1ull << 60), 0xEull, (static_cast<uint64_t>(op) << 24) | id, buzz::rwraster::kMarkerReg};
        const uint8_t *b = reinterpret_cast<const uint8_t *>(q);
        out.insert(out.end(), b, b + sizeof(q));
    }

    bool gifRef(uint32_t addr, uint32_t qwc, bool capturing, std::vector<uint8_t> &out)
    {
        // a capture keeps the chain's sources, not the chain: its uploads go as they are
        if (capturing || !buzz::rwraster::g_backendReady.load(std::memory_order_relaxed))
            return false;
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = g_images.find(addr);
        if (it == g_images.end())
            return false;
        const uint8_t *data = Mem{g_rt->memory().getRDRAM(), g_rt->memory().getScratchpad()}.at(addr, 16u * qwc);
        if (!data)
            return false;
        // GIF packets: A+D (kept as they are) and IMAGE
        uint32_t at[kMaxParts], n[kMaxParts], parts = 0;
        for (uint32_t q = 0; q < qwc;)
        {
            uint64_t lo, hi;
            std::memcpy(&lo, data + 16u * q, 8);
            std::memcpy(&hi, data + 16u * q + 8u, 8);
            const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu), flg = static_cast<uint32_t>((lo >> 58) & 3u);
            const uint32_t nreg = static_cast<uint32_t>((lo >> 60) & 0xFu);
            const bool ad = flg == 0u && nreg == 1u && (hi & 0xFu) == 0xEu;
            if ((!ad && flg < 2u) || (flg >= 2u && nloop > kSmallImage && parts == kMaxParts) || q + 1u + nloop > qwc)
            {
                ++g_refused;
                return false;
            }
            if (flg >= 2u && nloop > kSmallImage)
                at[parts] = q, n[parts++] = nloop;
            q += 1u + nloop;
        }
        if (!parts)
            return false;
        Image &im = it->second;
        const uint32_t v = version(im.raster);
        uint32_t op = buzz::rwraster::kRecord;
        if (im.version == v && im.qwc == qwc)
        {
            op = g_verify ? buzz::rwraster::kVerify : buzz::rwraster::kReplay;
            ++(g_verify ? g_verifies : g_replays);
        }
        else
        {
            for (uint32_t k = 0; k < parts; ++k)
                if (!im.ids[k])
                    im.ids[k] = g_nextId++ & 0xFFFFFFu;
            im.version = v;
            im.qwc = qwc;
            ++g_records;
            static int s_debug = std::getenv("PS2X_RWRASTER_DEBUG") ? std::atoi(std::getenv("PS2X_RWRASTER_DEBUG")) : 0;
            if (s_debug > 0)
                --s_debug, std::fprintf(stderr, "[rwraster] enregistré raster %08x bloc %08x version %u ids %u %u\n", im.raster, addr, v,
                                        im.ids[0], parts > 1 ? im.ids[1] : 0u);
        }
        uint32_t q = 0;
        for (uint32_t k = 0; k < parts; ++k)
        {
            out.insert(out.end(), data + 16u * q, data + 16u * at[k]);
            uint64_t tag;
            std::memcpy(&tag, data + 16u * at[k], 8);
            marker(out, op, im.ids[k], tag & 0x8000u);
            q = at[k] + 1u + n[k];
            if (op == buzz::rwraster::kReplay)
                g_replayBytes += 16u * (1u + n[k]);
            else
                out.insert(out.end(), data + 16u * at[k], data + 16u * q);
        }
        out.insert(out.end(), data + 16u * q, data + 16u * qwc);
        return true;
    }

    // before the call: a resumption after a scheduler checkpoint returns into the original function
    void onUpload(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const Mem m{rdram, g_rt->memory().getScratchpad()};
        const uint32_t raster = getRegU32(ctx, 4);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (++g_uploads % g_reportEvery == 0u)
                report();
            for (const uint32_t addr : {m.r32(raster + 0x04u), m.r32(raster + 0x08u)}) // cpPixels, palette
            {
                if (addr < kBlockHeader)
                    continue;
                Image &im = g_images[addr - kBlockHeader];
                if (im.raster != raster) // new, or memory of another raster: recorded again (the ids stay)
                    im.raster = raster, im.version = 0;
            }
        }
        g_original[kUploadRaster](rdram, ctx, runtime);
    }

    // before and after the call: unlocks write the pixels before returning (the second bump is lost when a scheduler
    // checkpoint resumes into the original function, the first one stays)
    void onVersion(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t a0 = getRegU32(ctx, 4), a1 = getRegU32(ctx, 5), pc = ctx->pc;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            ++version(a0);
            ++version(a1);
        }
        g_original[pc](rdram, ctx, runtime);
        std::lock_guard<std::mutex> lock(g_mutex);
        ++version(a0);
        ++version(a1);
    }
}

namespace buzz::rwraster
{
    void install(PS2Runtime &runtime)
    {
        const char *env = std::getenv("PS2X_RWRASTER");
        if (!env || std::atoi(env) == 0 ||
            !gameprofile::require("PS2X_RWRASTER", {"rw._skyTexCacheUploadRaster", kVersionHookNames[0], kVersionHookNames[1],
                                                    kVersionHookNames[2], kVersionHookNames[3], kVersionHookNames[4],
                                                    kVersionHookNames[5], kVersionHookNames[6]}))
            return;
        kUploadRaster = gameprofile::addr("rw._skyTexCacheUploadRaster");
        for (size_t i = 0; i < std::size(kVersionHookNames); ++i)
            kVersionHooks[i] = gameprofile::addr(kVersionHookNames[i]);
        if (!runtime.hasFunction(kUploadRaster))
            return;
        for (uint32_t addr : kVersionHooks)
            if (!runtime.hasFunction(addr))
            {
                std::fprintf(stderr, "[rwraster] fonction %08x absente : désactivé\n", addr);
                return;
            }
        g_rt = &runtime;
        g_verify = std::getenv("PS2X_RWRASTER_VERIFY") && std::atoi(std::getenv("PS2X_RWRASTER_VERIFY")) != 0;
        if (const char *r = std::getenv("PS2X_RWRASTER_REPORT"))
            g_reportEvery = std::max(1, std::atoi(r));
        g_original[kUploadRaster] = runtime.lookupFunction(kUploadRaster); // rw_textures / the trace when on: chained
        runtime.replaceFunction(kUploadRaster, &onUpload);
        for (uint32_t addr : kVersionHooks)
        {
            g_original[addr] = runtime.lookupFunction(addr);
            runtime.replaceFunction(addr, &onVersion);
        }
        g_gifRef = &gifRef;
        std::fprintf(stderr, "[rwraster] envois de textures par RwRaster (enregistrés et rejoués par le backend GPU)%s\n",
                     g_verify ? ", vérifiés contre l'enregistrement" : "");
    }
}
