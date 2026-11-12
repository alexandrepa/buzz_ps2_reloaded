// buzz-native: native RenderWare meshes in game, see rw_hooks.h.
//
// The registry holds the batches of every mesh drawn so far (rw_mesh.h), found by the hash of their positions
// (rw_native, VuWorker thread) and by their identifier (GPU backend, GS frontend). It only grows: a batch's
// identifier stays valid, and a resource entry the game frees and reuses for another mesh just adds new batches.
// PS2X_RWGPU=3: the bridge callbacks of GenericPER meshes also mark their instance data; when the game starts the VIF1
// DMA, the call of marked instance data goes as a marker of the mesh (gs_rw_object.h, g_meshBatches): no vertex upload,
// no VU1 program, rw_native draws the mesh's batches as tokens from the VU constants (PS2X_RWTOKEN_VERIFY=1 keeps the
// call and only checks). Not in the bridge's own packet: RenderWare builds it in scratchpad halves that may already
// have left for RAM when the callback returns.
#include "rw_hooks.h"
#include "rw_mesh.h"
#include "rw_trace_format.h"
#include "ps2_runtime.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace
{
    using namespace rwtrace;

    struct Entry
    {
        std::vector<rwobj::RwObjectVertex> verts;
        std::vector<float> skin; // Skin layout (PS2X_RWSKIN=1): the weights field, 4 words per vertex
    };

    std::shared_mutex g_mutex;
    std::deque<Entry> g_entries;                        // identifier - 1
    std::deque<std::vector<rwobj::MeshBatch>> g_meshTable; // mesh - 1: its batches
    std::unordered_multimap<uint64_t, uint32_t> g_byXyz; // hash of the positions -> identifier
    uint64_t g_bytes = 0;
    constexpr uint64_t kBudget = 96ull << 20;

    // EE thread only
    PS2Runtime *g_rt = nullptr;
    std::unordered_map<uint32_t, PS2Runtime::RecompiledFunction> g_original;
    std::unordered_map<uint64_t, uint32_t> g_seen; // (resource entry, chain) -> mesh, 0: not decoded
    std::atomic<uint64_t> g_found{0}, g_missed{0};
    uint32_t g_meshes = 0, g_failed = 0;
    uint32_t g_bridgePc = 0; // the bridge callback being run (reports)
    bool g_skin = false; // PS2X_RWSKIN=1: Skin layout meshes too (skinned tokens), never marked
    bool g_xd = false;   // PS2X_RWXD=1: Xd layout meshes too (G3xd tokens, rw_native)

    // PS2X_RWGPU=3
    constexpr uint32_t kMeshBridge = 0x003be358u, kMatfxBridge = 0x003963a8u, kUvaBridge = 0x00396cd0u; // rw_trace_format.h
    constexpr uint32_t kXdBridge = 0x0039be30u; // RpPDS_G3x_Gem_MeshPS2AllBridgeCallBack: the G3xd meshes (PS2X_RWXD)
    int g_tokenMode = 0; // 1: markers, 2: verify (the call stays)
    // instance data (DMA chain) -> its mesh when the bridges that call it are GenericPER ones, 0 for good once a Uva
    // bridge calls it too (its Matfx pass reads the UVs the Uva pass animated in VU memory); under g_mutex
    std::unordered_map<uint32_t, uint32_t> g_marked;
    // PS2X_RWUVA=1: a chain the Uva bridge calls is marked too (its batches: tokens with the UV transform; rw_native
    // applies the last one to the passes of other bridges that follow, which read the animated UVs). Bits: 1 Uva, 2
    // another bridge; under g_mutex
    bool g_uvaTokens = false;
    std::unordered_map<uint32_t, uint8_t> g_chainBridges;
    enum TokenReason { TMarked, TBridge, TUva, TUnknown, TCount };
    const char *kTokenReasonNames[TCount] = {"marked", "bridge", "uva", "unknown-mesh"};
    uint64_t g_tokenReasons[TCount] = {}; // EE thread
    std::atomic<uint64_t> g_callsMarked{0}, g_callCodes{0};

    uint32_t findMesh(uint64_t hash, uint32_t nVerts)
    {
        std::shared_lock<std::shared_mutex> lock(g_mutex);
        auto [lo, hi] = g_byXyz.equal_range(hash);
        for (auto it = lo; it != hi; ++it)
            if (g_entries[it->second - 1u].verts.size() == nVerts)
            {
                g_found.fetch_add(1, std::memory_order_relaxed);
                return it->second;
            }
        g_missed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    const rwobj::RwObjectVertex *mesh(uint32_t source, uint32_t nVerts)
    {
        std::shared_lock<std::shared_mutex> lock(g_mutex);
        if (!source || source > g_entries.size() || g_entries[source - 1u].verts.size() != nVerts)
            return nullptr;
        return g_entries[source - 1u].verts.data(); // stable: entries are never moved nor changed
    }

    const float *meshSkin(uint32_t source, uint32_t nVerts)
    {
        std::shared_lock<std::shared_mutex> lock(g_mutex);
        if (!source || source > g_entries.size() || g_entries[source - 1u].skin.size() != 4u * nVerts || !nVerts)
            return nullptr;
        return g_entries[source - 1u].skin.data();
    }

    const rwobj::MeshBatch *meshBatches(uint32_t mesh, uint32_t &count)
    {
        std::shared_lock<std::shared_mutex> lock(g_mutex);
        if (!mesh || mesh > g_meshTable.size())
            return nullptr;
        count = static_cast<uint32_t>(g_meshTable[mesh - 1u].size());
        return g_meshTable[mesh - 1u].data(); // stable as the entries
    }

    // the mesh of the resource entry (decoded the first time), 0 if not in the Generic layout (or Skin, PS2X_RWSKIN=1);
    // chain: its instance data; skinned: in the Skin layout
    std::unordered_map<uint32_t, bool> g_skinned; // mesh -> Skin layout (EE thread)
    std::unordered_map<uint32_t, bool> g_xdMeshes; // mesh -> Xd layout (EE thread)
    uint32_t registerEntry(const Mem &m, uint32_t entry, uint32_t &chain, bool &skinned)
    {
        skinned = false;
        chain = m.r32(entry + buzz::rwmesh::kResEntryHeader + buzz::rwmesh::kHeaderData);
        const uint64_t key = (static_cast<uint64_t>(entry) << 32) | chain;
        if (!chain)
            return 0;
        if (const auto it = g_seen.find(key); it != g_seen.end())
        {
            skinned = it->second && g_skinned.count(it->second);
            return it->second;
        }
        static thread_local buzz::rwmesh::Mesh decoded;
        const bool ok = g_bytes < kBudget && buzz::rwmesh::decode([&](uint32_t a, uint32_t n) { return m.at(a, n); }, chain, decoded) &&
                        (decoded.layout == buzz::rwmesh::Layout::Generic || (g_skin && decoded.layout == buzz::rwmesh::Layout::Skin) ||
                         (g_xd && decoded.layout == buzz::rwmesh::Layout::Xd));
        if (!ok)
        {
            g_seen[key] = 0;
            ++g_failed;
            if (g_failed <= 16u)
                std::fprintf(stderr, "[rwhooks] mesh not decoded (bridge %08x, chain %08x): %s\n", g_bridgePc, chain,
                             buzz::rwmesh::g_refused[0] ? buzz::rwmesh::g_refused : "chain");
            buzz::rwmesh::g_refused[0] = 0;
            return 0;
        }
        skinned = decoded.layout == buzz::rwmesh::Layout::Skin || decoded.layout == buzz::rwmesh::Layout::Xd;
        ++g_meshes;
        std::unique_lock<std::shared_mutex> lock(g_mutex);
        std::vector<rwobj::MeshBatch> batches;
        for (const buzz::rwmesh::Batch &b : decoded.batches)
        {
            Entry &e = g_entries.emplace_back();
            e.verts.assign(decoded.verts.begin() + b.first, decoded.verts.begin() + b.first + b.count);
            g_bytes += b.count * sizeof(rwobj::RwObjectVertex);
            if (skinned)
            {
                e.skin.assign(decoded.extra.begin() + 4u * b.first, decoded.extra.begin() + 4u * (b.first + b.count));
                g_bytes += 16u * b.count;
            }
            const uint32_t id = static_cast<uint32_t>(g_entries.size());
            g_byXyz.emplace(rwobj::xyzHash(reinterpret_cast<const uint8_t *>(e.verts.data()), b.count, sizeof(rwobj::RwObjectVertex)), id);
            rwobj::MeshBatch mb{id, b.count, {3.4e38f, 3.4e38f, 3.4e38f}, {-3.4e38f, -3.4e38f, -3.4e38f}, b.mscal};
            for (const rwobj::RwObjectVertex &v : e.verts)
                for (int i = 0; i < 3; ++i)
                    mb.lo[i] = std::min(mb.lo[i], v.pos[i]), mb.hi[i] = std::max(mb.hi[i], v.pos[i]);
            batches.push_back(mb);
        }
        g_meshTable.push_back(std::move(batches));
        const uint32_t mesh = static_cast<uint32_t>(g_meshTable.size());
        g_seen[key] = mesh;
        if (skinned)
            g_skinned[mesh] = true;
        if (decoded.layout == buzz::rwmesh::Layout::Xd)
        {
            g_xdMeshes[mesh] = true;
        }
        return mesh;
    }

    // VIF1 DMA (EE thread, ps2_memory.cpp): a CALL of instance data the bridges marked, whose VIF codes only set the
    // double buffer (BASE, OFFSET) or wait (NOP, FLUSH*), which the VU1 running synchronously does not need, goes as
    // the mesh's marker instead (codes: ITOP, MSCAL; verify: the call stays)
    bool callMarker(uint32_t target, const uint8_t *codes, uint32_t out[2], bool &keepCall)
    {
        uint32_t mesh = 0;
        {
            std::shared_lock<std::shared_mutex> lock(g_mutex);
            const auto it = g_marked.find(target);
            if (it == g_marked.end() || !it->second)
                return false;
            mesh = it->second;
        }
        for (int i = 0; i < 2; ++i)
        {
            uint32_t code;
            std::memcpy(&code, codes + 4 * i, 4);
            const uint32_t cmd = (code >> 24) & 0x7Fu;
            if (cmd != 0x00u && cmd != 0x02u && cmd != 0x03u && cmd != 0x10u && cmd != 0x11u && cmd != 0x13u)
            {
                g_callCodes.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
        out[0] = 0x04000000u | (mesh & 0x3FFu);
        out[1] = 0x14000000u | rwobj::kTokenMscal | (g_tokenMode == 2 ? rwobj::kTokenVerify : 0u) | (mesh >> 10);
        keepCall = g_tokenMode == 2;
        g_callsMarked.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void report()
    {
        static const uint64_t s_every = std::getenv("PS2X_RWNATIVE_REPORT") ? std::strtoull(std::getenv("PS2X_RWNATIVE_REPORT"), nullptr, 10) : 10;
        static uint64_t s_calls = 0;
        if (!s_every || ++s_calls % (s_every * 20000u) != 0u)
            return;
        std::shared_lock<std::shared_mutex> lock(g_mutex);
        const uint64_t found = g_found.load(), missed = g_missed.load();
        std::fprintf(stderr, "[rwhooks] %u meshes (%u not decoded), %zu batches, %.1f MB | batches as tokens %llu, not found %llu (%.1f%%)\n",
                     g_meshes, g_failed, g_entries.size(), g_bytes / 1048576.0, static_cast<unsigned long long>(found),
                     static_cast<unsigned long long>(missed), 100.0 * found / std::max<uint64_t>(1, found + missed));
        if (g_tokenMode)
        {
            char line[256];
            int n = 0;
            for (int i = 0; i < TCount; ++i)
                n += std::snprintf(line + n, sizeof(line) - n, " %s=%llu", kTokenReasonNames[i], static_cast<unsigned long long>(g_tokenReasons[i]));
            std::fprintf(stderr, "[rwhooks] bridge calls:%s | DMA calls as markers %llu, kept for their VIF codes %llu\n", line,
                         static_cast<unsigned long long>(g_callsMarked.load()), static_cast<unsigned long long>(g_callCodes.load()));
            if (g_uvaTokens)
            {
                size_t uvaOnly = 0, shared = 0;
                for (const auto &[chain, bridges] : g_chainBridges)
                    uvaOnly += bridges == 1u, shared += bridges == 3u;
                std::fprintf(stderr, "[rwhooks] PS2X_RWUVA: instance data called by the Uva bridge only %zu, by it and another bridge %zu\n",
                             uvaOnly, shared);
            }
        }
    }

    // PS2X_RWDIRECT_STAT=1 (chantier 2, étape N): inclusive time of the GameThread in the PS2All rendering (node body,
    // object setups, bridges by callback, texture cache), per image: the ceiling of what a direct path could take away
    struct Timed
    {
        const char *name;
        PS2Runtime::RecompiledFunction original;
        uint64_t ns = 0, calls = 0;
    };
    bool g_stat = false;
    std::unordered_map<uint32_t, Timed> g_timed; // EE thread
    uint64_t g_statFrames = 0;
    inline uint64_t nowNs()
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    void statReport()
    {
        if (++g_statFrames % 600u != 0u)
            return;
        std::vector<const Timed *> rows;
        for (const auto &[pc, t] : g_timed)
            if (t.calls)
                rows.push_back(&t);
        std::sort(rows.begin(), rows.end(), [](const Timed *a, const Timed *b) { return a->ns > b->ns; });
        std::fprintf(stderr, "[rwdirect-stat] inclusive per image over 600 images (us / calls):");
        for (const Timed *t : rows)
            std::fprintf(stderr, " %s %.1f/%.1f", t->name, t->ns / 600e3, t->calls / 600.0);
        std::fprintf(stderr, "\n");
        for (auto &[pc, t] : g_timed)
            t.ns = t.calls = 0;
    }
    void onTimed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t pc = ctx->pc;
        Timed &t = g_timed.at(pc);
        if (pc == 0x0032f3e0u) // RwCameraShowRaster: an image
            statReport();
        const uint64_t t0 = nowNs();
        t.original(rdram, ctx, runtime);
        t.ns += nowNs() - t0;
        ++t.calls;
    }

    // a PS2All bridge callback(RxPS2AllPipeData *): the mesh's resource entry, then the callback
    void onBridge(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t pc = ctx->pc;
        const auto it = g_original.find(pc);
        if (it == g_original.end())
        {
            std::fprintf(stderr, "[rwhooks] entrée inconnue %08x\n", pc);
            std::abort();
        }
        const PS2Runtime::RecompiledFunction original = it->second;
        const Mem m{rdram, g_rt->memory().getScratchpad()};
        const uint32_t pipeData = getRegU32(ctx, 4);
        g_bridgePc = pc;
        uint32_t mesh = 0, chain = 0;
        bool skinned = false;
        if (const uint32_t ref = m.r32(pipeData + 0x30))
            if (const uint32_t entry = m.r32(ref))
                mesh = registerEntry(m, entry, chain, skinned);
        report();
        if (!g_tokenMode)
        {
            original(rdram, ctx, runtime);
            return;
        }
        // PS2X_RWXD=1: a G3xd mesh's instance data is marked too (rw_native resumes its program at each batch)
        const bool xdMarked = g_xd && pc == kXdBridge && mesh && g_xdMeshes.count(mesh);
        const TokenReason why = pc == kUvaBridge                            ? TUva
                                : xdMarked                                       ? TMarked
                                : (pc != kMeshBridge && pc != kMatfxBridge) || skinned ? TBridge
                                : !mesh                                          ? TUnknown
                                                                                 : TMarked;
        ++g_tokenReasons[why];
        if (chain && (why == TMarked || why == TUva))
        {
            std::unique_lock<std::shared_mutex> lock(g_mutex);
            const bool uvaMarked = why == TUva && g_uvaTokens && mesh && !skinned;
            uint8_t &bridges = g_chainBridges[chain];
            bridges |= why == TUva ? 1u : 2u;
            const auto [it, added] = g_marked.try_emplace(chain, why == TMarked || uvaMarked ? mesh : 0u);
            if (why == TUva && !uvaMarked)
                it->second = 0;
            else if (it->second)
                it->second = mesh;
        }
        original(rdram, ctx, runtime);
    }
}

namespace buzz::rwhooks
{
    void install(PS2Runtime &runtime)
    {
        const char *env = std::getenv("PS2X_RWGPU");
        if (!env || std::atoi(env) < 2)
            return;
        g_rt = &runtime;
        g_stat = std::getenv("PS2X_RWDIRECT_STAT") && std::atoi(std::getenv("PS2X_RWDIRECT_STAT")) != 0;
        const auto timed = [&](uint32_t addr, const char *name)
        {
            if (!g_stat || !runtime.hasFunction(addr) || g_timed.count(addr))
                return;
            g_timed[addr] = Timed{name, runtime.lookupFunction(addr)};
            runtime.replaceFunction(addr, &onTimed);
        };
        for (const Hook &h : kHooks)
        {
            // Im3D: client vertices of the image, no persistent mesh
            if (h.kind != kBridge || h.addr == 0x00323188u || !runtime.hasFunction(h.addr))
                continue;
            g_original[h.addr] = runtime.lookupFunction(h.addr); // the trace's entry when it is on: chained
            runtime.replaceFunction(h.addr, &onBridge);
        }
        // after the bridges: a bridge's time is its entry onBridge (mesh registry included)
        for (const Hook &h : kHooks)
            if (h.kind == kBridge || h.kind == kSetup || h.kind == kNode || h.kind == kShow || h.kind == kUpload)
                timed(h.addr, h.name);
        timed(0x00397460u, "fn_397460(G3x bridge)");
        timed(0x00354d18u, "RpSkyTexCacheAccessRaster");
        timed(0x00355850u, "RpSkyTexCacheAccessSpeculate");
        timed(0x0033b328u, "_rwDMAOpenVIFPkt");
        timed(0x0031fb18u, "WorldSectorRender");
        timed(0x00315e18u, "RpClumpRender");
        timed(0x00315c10u, "AtomicDefaultRenderCallBack");
        timed(0x0031f8c8u, "RpWorldRender");
        rwobj::g_findMesh = &findMesh;
        rwobj::g_mesh = &mesh;
        g_skin = std::getenv("PS2X_RWSKIN") && std::atoi(std::getenv("PS2X_RWSKIN")) != 0;
        g_xd = std::getenv("PS2X_RWXD") && std::atoi(std::getenv("PS2X_RWXD")) != 0;
        if (g_skin || g_xd)
            rwobj::g_meshSkin = &meshSkin;
        if (std::atoi(env) >= 3)
        {
            g_tokenMode = std::getenv("PS2X_RWTOKEN_VERIFY") && std::atoi(std::getenv("PS2X_RWTOKEN_VERIFY")) != 0 ? 2 : 1;
            rwobj::g_meshBatches = &meshBatches;
            g_uvaTokens = std::getenv("PS2X_RWUVA") && std::atoi(std::getenv("PS2X_RWUVA")) != 0;
            g_callMarker = &callMarker;
        }
        std::fprintf(stderr, "[rwhooks] %zu rappels PS2All interposés : maillages invités en jetons%s%s\n", g_original.size(),
                     g_tokenMode == 1 ? ", marqueurs au pont (sans VIF ni VU1)" : g_tokenMode == 2 ? ", marqueurs vérifiés" : "",
                     g_skin ? ", maillages skinnés (palette dans le jeton)" : "");
    }
}
