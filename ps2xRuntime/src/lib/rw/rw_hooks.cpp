// buzz-native: native RenderWare meshes in game, see rw_hooks.h.
//
// The registry holds the batches of every mesh drawn so far (rw_mesh.h), found by the hash of their positions
// (rw_native, VuWorker thread) and by their identifier (GPU backend, GS frontend). It only grows: a batch's
// identifier stays valid, and a resource entry the game frees and reuses for another mesh just adds new batches.
#include "rw_hooks.h"
#include "rw_mesh.h"
#include "rw_trace_format.h"
#include "ps2_runtime.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <shared_mutex>
#include <unordered_map>

namespace
{
    using namespace rwtrace;

    struct Entry
    {
        std::vector<rwobj::RwObjectVertex> verts;
    };

    std::shared_mutex g_mutex;
    std::deque<Entry> g_entries;                        // identifier - 1
    std::unordered_multimap<uint64_t, uint32_t> g_byXyz; // hash of the positions -> identifier
    uint64_t g_bytes = 0;
    constexpr uint64_t kBudget = 96ull << 20;

    // EE thread only
    PS2Runtime *g_rt = nullptr;
    std::unordered_map<uint32_t, PS2Runtime::RecompiledFunction> g_original;
    std::unordered_map<uint64_t, bool> g_seen; // (resource entry, chain) -> decoded
    std::atomic<uint64_t> g_found{0}, g_missed{0};
    uint32_t g_meshes = 0, g_failed = 0;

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

    void registerEntry(const Mem &m, uint32_t entry)
    {
        const uint32_t chain = m.r32(entry + buzz::rwmesh::kResEntryHeader + buzz::rwmesh::kHeaderData);
        const uint64_t key = (static_cast<uint64_t>(entry) << 32) | chain;
        if (!chain || g_seen.count(key))
            return;
        static thread_local buzz::rwmesh::Mesh decoded;
        const bool ok = g_bytes < kBudget && buzz::rwmesh::decode([&](uint32_t a, uint32_t n) { return m.at(a, n); }, chain, decoded) &&
                        decoded.layout == buzz::rwmesh::Layout::Generic;
        g_seen[key] = ok;
        if (!ok)
        {
            ++g_failed;
            return;
        }
        ++g_meshes;
        std::unique_lock<std::shared_mutex> lock(g_mutex);
        for (const buzz::rwmesh::Batch &b : decoded.batches)
        {
            Entry &e = g_entries.emplace_back();
            e.verts.assign(decoded.verts.begin() + b.first, decoded.verts.begin() + b.first + b.count);
            g_bytes += b.count * sizeof(rwobj::RwObjectVertex);
            g_byXyz.emplace(rwobj::xyzHash(reinterpret_cast<const uint8_t *>(e.verts.data()), b.count, sizeof(rwobj::RwObjectVertex)),
                            static_cast<uint32_t>(g_entries.size()));
        }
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
        if (const uint32_t ref = m.r32(pipeData + 0x30))
            if (const uint32_t entry = m.r32(ref))
                registerEntry(m, entry);
        report();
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
        for (const Hook &h : kHooks)
        {
            // Im3D: client vertices of the image, no persistent mesh
            if (h.kind != kBridge || h.addr == 0x00323188u || !runtime.hasFunction(h.addr))
                continue;
            g_original[h.addr] = runtime.lookupFunction(h.addr); // the trace's entry when it is on: chained
            runtime.replaceFunction(h.addr, &onBridge);
        }
        rwobj::g_findMesh = &findMesh;
        rwobj::g_mesh = &mesh;
        std::fprintf(stderr, "[rwhooks] %zu rappels PS2All interposés : maillages invités en jetons\n", g_original.size());
    }
}
