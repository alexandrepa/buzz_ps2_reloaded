// buzz-native: survey of the texture uploads of RenderWare, see rw_textures.h.
//
// The texture cache of sky2 (texcache.obj) uploads a raster to GS memory when a material needs it and it is not
// resident; the GPU backend then finds the texture again by the hashes of the VRAM pages it lies in (resolveTexture),
// but every upload still goes through the GIF as an IMAGE transfer and dirties those pages. This counts what an
// identification by RwRaster would save: uploads whose pixels and palette are those of the raster's previous upload.
#include "rw_textures.h"
#include "rw_trace_format.h"
#include "ps2_runtime.h"
#include "../game_profile.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
    using namespace rwtrace;
    uint32_t kUploadRaster = 0, kShowRaster = 0; // rw._skyTexCacheUploadRaster, rw.RwCameraShowRaster (game_profile.h)

    enum Class { CIdentical, CChanged, CNew, CNewSeen, CUnread, CCount };
    const char *kClassNames[CCount] = {"identiques", "modifiés", "nouveaux", "nouveaux au contenu déjà vu", "illisibles"};

    struct Raster
    {
        uint64_t content = 0;
        uint32_t w = 0, h = 0, depth = 0, bytes = 0;
        uint64_t uploads = 0, identicalBytes = 0;
    };

    // EE thread only
    PS2Runtime *g_rt = nullptr;
    std::unordered_map<uint32_t, PS2Runtime::RecompiledFunction> g_original;
    std::unordered_map<uint32_t, Raster> g_rasters;
    std::unordered_set<uint64_t> g_contents;
    std::unordered_set<uint32_t> g_frameRasters;
    uint64_t g_frames = 0, g_report = 600;
    uint64_t g_count[CCount] = {}, g_bytes[CCount] = {}, g_framesWithUpload = 0, g_maxPerFrame = 0, g_distinct = 0;
    uint64_t g_frameUploads = 0, g_ns = 0;
    bool g_skipIdentical = false; // PS2X_RWTEXSTAT=2, measure only: the GS gets no identical upload (wrong images)
    std::chrono::steady_clock::time_point g_skipFrom; // PS2X_RWTEXSTAT_SKIP_AFTER seconds after install: the screens
                                                      // the scripted navigation waits for are not drawn wrong

    uint64_t hash64(const uint8_t *p, size_t n, uint64_t h)
    {
        for (size_t i = 0; i < n; ++i)
            h = (h ^ p[i]) * 0x100000001B3ull;
        return h;
    }

    // pixels (top level, stride × height) and palette (16 or 256 entries of 32 bits) of the raster; 0: unreadable
    uint64_t content(const Mem &m, uint32_t r, Raster &out)
    {
        out.w = m.r32(r + 0x0c);
        out.h = m.r32(r + 0x10);
        out.depth = m.r32(r + 0x14);
        const uint32_t stride = m.r32(r + 0x18), pixels = m.r32(r + 0x04), palette = m.r32(r + 0x08);
        const uint32_t rowBytes = stride ? stride : out.w * out.depth / 8u;
        const uint32_t n = rowBytes * out.h, nPal = out.depth == 4 ? 64u : out.depth == 8 ? 1024u : 0u;
        const uint8_t *p = m.at(pixels, n);
        if (!p || !n)
            return 0;
        uint64_t h = hash64(p, n, 0xCBF29CE484222325ull);
        if (nPal)
            if (const uint8_t *q = m.at(palette, nPal))
                h = hash64(q, nPal, h);
        out.bytes = n + nPal;
        return h | 1u;
    }

    void report()
    {
        uint64_t total = 0, bytes = 0;
        for (int c = 0; c < CCount; ++c)
            total += g_count[c], bytes += g_bytes[c];
        std::fprintf(stderr, "[rwtex] %llu images (%llu avec envoi) : %.1f envois/image (max %llu), %.0f Kio/image, "
                             "%llu rasters distincts, %.2f µs EE/envoi\n",
                     static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(g_framesWithUpload),
                     g_frames ? static_cast<double>(total) / g_frames : 0.0, static_cast<unsigned long long>(g_maxPerFrame),
                     g_frames ? static_cast<double>(bytes) / g_frames / 1024.0 : 0.0,
                     static_cast<unsigned long long>(g_rasters.size()), total ? g_ns / 1000.0 / total : 0.0);
        std::string line;
        for (int c = 0; c < CCount; ++c)
        {
            char b[128];
            std::snprintf(b, sizeof(b), "%s%s %.1f %% (%.1f %% des octets)", c ? ", " : "", kClassNames[c],
                          total ? 100.0 * g_count[c] / total : 0.0, bytes ? 100.0 * g_bytes[c] / bytes : 0.0);
            line += b;
        }
        std::fprintf(stderr, "[rwtex] envois : %s ; rasters distincts par image %.1f\n", line.c_str(),
                     g_frames ? static_cast<double>(g_distinct) / g_frames : 0.0);
        std::vector<std::pair<uint32_t, const Raster *>> top;
        for (const auto &[addr, r] : g_rasters)
            top.emplace_back(addr, &r);
        std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.second->identicalBytes > b.second->identicalBytes; });
        line.clear();
        for (size_t i = 0; i < std::min<size_t>(top.size(), 5u); ++i)
        {
            char b[96];
            std::snprintf(b, sizeof(b), "%s%08x %ux%u/%u ×%llu", i ? ", " : "", top[i].first, top[i].second->w, top[i].second->h,
                          top[i].second->depth, static_cast<unsigned long long>(top[i].second->uploads));
            line += b;
        }
        std::fprintf(stderr, "[rwtex] plus renvoyés à l'identique : %s\n", line.c_str());
    }

    void onShow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_frames; // before the call: a resumption after a scheduler checkpoint returns into the original function
        g_framesWithUpload += g_frameUploads != 0;
        g_maxPerFrame = std::max(g_maxPerFrame, g_frameUploads);
        g_distinct += g_frameRasters.size();
        g_frameUploads = 0;
        g_frameRasters.clear();
        if (g_frames % g_report == 0)
            report();
        g_original[kShowRaster](rdram, ctx, runtime);
    }

    void onUpload(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const Mem m{rdram, g_rt->memory().getScratchpad()};
        const uint32_t addr = getRegU32(ctx, 4);
        Raster now;
        const uint64_t h = content(m, addr, now);
        auto [it, added] = g_rasters.try_emplace(addr);
        Raster &r = it->second;
        Class c;
        if (!h)
            c = CUnread;
        else if (added || r.w != now.w || r.h != now.h || r.depth != now.depth)
            c = g_contents.count(h) ? CNewSeen : CNew;
        else
            c = r.content == h ? CIdentical : CChanged;
        if (h)
        {
            g_contents.insert(h);
            r.content = h;
            r.w = now.w, r.h = now.h, r.depth = now.depth, r.bytes = now.bytes;
        }
        ++r.uploads;
        if (c == CIdentical)
            r.identicalBytes += now.bytes;
        ++g_count[c];
        g_bytes[c] += now.bytes;
        ++g_frameUploads;
        g_frameRasters.insert(addr);
        if (g_skipIdentical && c == CIdentical && std::chrono::steady_clock::now() >= g_skipFrom)
        {
            ctx->pc = getRegU32(ctx, 31); // as _skyTexCacheNullUploadRaster
            return;
        }
        const auto t0 = std::chrono::steady_clock::now();
        g_original[kUploadRaster](rdram, ctx, runtime);
        g_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    }
}

namespace buzz::rwtextures
{
    void install(PS2Runtime &runtime)
    {
        const char *env = std::getenv("PS2X_RWTEXSTAT");
        if (!env || std::atoi(env) == 0 || !gameprofile::require("PS2X_RWTEXSTAT", {"rw._skyTexCacheUploadRaster", "rw.RwCameraShowRaster"}))
            return;
        kUploadRaster = gameprofile::addr("rw._skyTexCacheUploadRaster");
        kShowRaster = gameprofile::addr("rw.RwCameraShowRaster");
        if (!runtime.hasFunction(kUploadRaster) || !runtime.hasFunction(kShowRaster))
            return;
        g_rt = &runtime;
        g_skipIdentical = std::atoi(env) == 2;
        const char *after = std::getenv("PS2X_RWTEXSTAT_SKIP_AFTER");
        g_skipFrom = std::chrono::steady_clock::now() + std::chrono::seconds(after ? std::atoi(after) : 0);
        if (const char *r = std::getenv("PS2X_RWTEXSTAT_REPORT"))
            g_report = std::max(1, std::atoi(r));
        g_original[kUploadRaster] = runtime.lookupFunction(kUploadRaster); // the trace's entry when it is on: chained
        g_original[kShowRaster] = runtime.lookupFunction(kShowRaster);
        runtime.replaceFunction(kUploadRaster, &onUpload);
        runtime.replaceFunction(kShowRaster, &onShow);
        std::fprintf(stderr, "[rwtex] relevé des envois de textures (toutes les %llu images)%s\n", static_cast<unsigned long long>(g_report),
                     g_skipIdentical ? ", envois identiques sautés (mesure seulement)" : "");
    }
}
