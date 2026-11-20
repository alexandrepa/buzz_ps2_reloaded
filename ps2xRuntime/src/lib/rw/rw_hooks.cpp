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
#include "../game_profile.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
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

    // PS2X_RWGPU=3. The game's addresses (game_profile.h), set by install; 0: unknown (never a pc)
    uint32_t kMeshBridge = 0, kMatfxBridge = 0, kUvaBridge = 0; // rw.RpMeshPS2AllBridgeCallBack, rw.RpPDS_G3_{Matfx,Uva}_...
    uint32_t kXdBridge = 0; // rw.RpPDS_G3x_Gem_MeshPS2AllBridgeCallBack: the G3xd meshes (PS2X_RWXD)
    // PS2X_RWXD=2 (chantier 2, étape N): the G3x bridge of A4DSkinGenericPER too (no name in port/rw_symbols.csv; the
    // same as the Gem one without the environment pass), whose meshes were unknown to the registry
    uint32_t kXdGenericBridge = 0; // rw.G3xGenericBridgeCallBack (0x397460 in SCES-553.86)
    uint32_t kShowRaster = 0;      // rw.RwCameraShowRaster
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
    bool g_directVerify = false; // PS2X_RWDIRECT_VERIFY=1 (2: the planned packets too) or PS2X_RWDIRECT=1, see onDirect
    bool g_directPackets = false, g_direct = false;
    std::atomic<uint64_t> g_directPlanned{0}, g_directRefused{0}, g_directLayout{0};
    std::atomic<uint64_t> g_shadowDropped{0}, g_shadowInterrupted{0};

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
        if (g_directVerify)
            std::fprintf(stderr, "[rwhooks] PS2X_RWDIRECT: bridge calls planned %llu, not plannable %llu, packet layout not recognised %llu | callbacks left before their end %llu, constants dropped from the queue %llu\n",
                         static_cast<unsigned long long>(g_directPlanned.load()), static_cast<unsigned long long>(g_directRefused.load()),
                         static_cast<unsigned long long>(g_directLayout.load()),
                         static_cast<unsigned long long>(g_shadowInterrupted.load()), static_cast<unsigned long long>(g_shadowDropped.load()));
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
        if (pc == kShowRaster) // RwCameraShowRaster: an image
            statReport();
        const uint64_t t0 = nowNs();
        t.original(rdram, ctx, runtime);
        t.ns += nowNs() - t0;
        ++t.calls;
    }

    // PS2X_RWDIRECT_VERIFY=1 (chantier 2, étape N): the VU constants of a G3xd skinned object computed here, on the
    // GameThread, from the RenderWare structures, as the guest uploads them (g_shadow: VU memory as the object's
    // batches find it), queued at each marked bridge call for rw_native to compare with VU memory at the marker:
    //   q724, q725..: RpSkin's bone indices row and the matrices _rpSkinMatrixUpdating returns (the G3x skin setup);
    //   q991..q994: the LTM of the atomic's frame, w of the last row 0;
    //   q995..q1003: ambient and 4 directional lights, colours then the at vectors of their frames' LTM
    //     (RpPDS_G3x_A4D_LightingUpload; w of the at rows: whatever the guest's stack held, not compared);
    //   q1008..q1017: openVU1SetupPktNew's matrix (x, y, z, z per row; the camera's view matrix for these objects),
    //     two empty rows, xMaxYMax128, vu1DataXYZScale, vu1DataXYZShift, vu1DataOffset3D;
    //   q1018..q1023: the bridge's strip tag (gifTag128 as it leaves it), material colour and surface properties
    //     scaled, skyClipVect1, skyClipVect2, the switch word (pipeData + 0x28 & 7);
    //   q982..q990 (Gem bridge): the A+D registers and tags of its passes, the environment frame's LTM, its coefficient.
    // the game's addresses (game_profile.h), set by install when PS2X_RWDIRECT(_VERIFY) is on: rw.G3xSkinAtomicSetup,
    // rw._rpSkinMatrixUpdating, rw.RpPDS_G3x_A4D_LightingUpload, rw.openVU1SetupPktNew, rw._rwDMAOpenVIFPkt
    uint32_t kXdSkinSetup = 0, kSkinMatrixUpdating = 0, kA4dLightingUpload = 0, kOpenVU1SetupPktNew = 0, kOpenVIFPkt = 0;
    uint32_t kSkinGeometryOffset = 0; // rw.skinGeometryExtOffset: RpSkin's offset in RpGeometry (read by the setup)
    // rw.ourGlobals (the current camera first), rw.gifTag128, rw.skyClipVect1, rw.xMaxYMax128
    uint32_t kCurrentCamera = 0, kGifTag128 = 0, kClipVect1 = 0, kXMaxYMax = 0;
    uint32_t kEnvConstants = 0; // rw.gemEnvConstants: q990 of the Gem bridge
    // variables read through $gp, as offsets (gp - offset; SCES-553.86 in brackets): rw._rwDMAPktPtr (0x71f8),
    // rw.g3xGemColourScales (0x7c10), rw.g3xColourScales (0x7c60), rw.skyPrim_State (0x7828), rw.skyUserSwitch2
    // (0x77cc), rw.MatFXMaterialDataOffset (0x75f8), rw.skyRasterExt (0x7160), rw.skyFogcol (0x7850, then + 4),
    // rw.skyUploadedCode (0x77d4)
    uint32_t kGpPktPtr = 0, kGpGemScales = 0, kGpScales = 0, kGpPrimState = 0, kGpUserSwitch2 = 0, kGpMatFxOffset = 0,
             kGpRasterExt = 0, kGpFogcol = 0, kGpUploadedCode = 0;
    constexpr uint32_t kFrameLtm = 0x50u, kLightColour = 0x18u;
    uint8_t g_shadow[1024u * 16u]; // EE thread
    uint32_t g_shadowBones = 0, g_shadowAtomic = 0, g_boneMatrices = 0;
    struct Shadow
    {
        uint32_t mesh;
        std::vector<uint8_t> rows;
    };
    std::mutex g_shadowMutex;
    std::deque<Shadow> g_shadows;
    bool xdShadow(uint32_t mesh, std::vector<uint8_t> &rows)
    {
        std::lock_guard<std::mutex> lock(g_shadowMutex);
        while (!g_shadows.empty() && g_shadows.front().mesh != mesh)
        {
            g_shadows.pop_front();
            g_shadowDropped.fetch_add(1, std::memory_order_relaxed);
        }
        if (g_shadows.empty())
            return false;
        rows = std::move(g_shadows.front().rows);
        g_shadows.pop_front();
        return true;
    }
    // PS2X_RWDIRECT=1: the packets planned at a bridge call (rw_native's xdDirectPlan), fetched by the VuWorker at
    // the marker this call's packet ends with
    struct Slot
    {
        uint32_t id = ~0u;
        std::vector<uint8_t> packets;
    };
    constexpr uint32_t kSlots = 4096u;
    std::mutex g_slotMutex;
    Slot g_slots[kSlots];
    uint32_t g_nextSlot = 0;
    alignas(16) uint8_t g_directState[128]; // xdDirectPlan's registers, EE thread
    uint32_t g_bridgePacket = 0;            // where the bridge being run started writing (after its _rwDMAOpenVIFPkt), 1: waiting for it
    uint32_t g_bridgeQwords = 0;            // the size the bridge opens its packet with
    bool xdDirectFetch(uint32_t id, std::vector<uint8_t> &packets)
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        Slot &slot = g_slots[id % kSlots];
        if (slot.id != id)
            return false;
        packets.swap(slot.packets);
        slot.id = ~0u;
        return true;
    }
    inline void shadowPut(uint32_t row, const uint8_t *src, uint32_t bytes = 16u, uint32_t at = 0u)
    {
        if (src)
            std::memcpy(g_shadow + row * 16u + at, src, bytes);
    }
    inline void shadowWords(uint32_t row, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
    {
        const uint32_t w[4] = {a, b, c, d};
        std::memcpy(g_shadow + row * 16u, w, 16);
    }
    // the object's constants: after the setup, the lighting upload or openVU1SetupPktNew ran
    void onDirect(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t pc = ctx->pc;
        const uint32_t a0 = getRegU32(ctx, 4), a1 = getRegU32(ctx, 5), ra = getRegU32(ctx, 31);
        g_original.at(pc)(rdram, ctx, runtime);
        if (ctx->pc != ra)
        {
            // the function left before its end (the dispatcher takes over inside one of its calls and resumes it by its
            // fragments): its results are not there yet
            g_shadowInterrupted.fetch_add(1, std::memory_order_relaxed);
            if (pc == kXdSkinSetup)
                g_shadowAtomic = 0;
            return;
        }
        const Mem m{rdram, g_rt->memory().getScratchpad()};
        if (pc == kOpenVIFPkt)
        {
            // the bridge's own packet (38 qwords for Gem, 18 for the generic one), not those of the texture cache it calls
            if (g_bridgePacket && a0 == 0u && a1 == g_bridgeQwords)
                g_bridgePacket = m.r32(getRegU32(ctx, 28) - kGpPktPtr);
        }
        else if (pc == kSkinMatrixUpdating)
            g_boneMatrices = getRegU32(ctx, 2);
        else if (pc == kXdSkinSetup)
        {
            const uint32_t atomic = m.r32(a0 + 8u), ltm = m.r32(atomic + 4u) + kFrameLtm;
            const uint32_t skin = m.r32(m.r32(atomic + 0x18u) + m.r32(kSkinGeometryOffset));
            g_shadowAtomic = atomic;
            g_shadowBones = std::min(m.r32(skin), (982u - 725u) / 4u);
            shadowPut(724u, m.at(skin + 0x1cu, 16u));
            shadowPut(725u, m.at(g_boneMatrices, 64u * g_shadowBones), 64u * g_shadowBones);
            for (uint32_t r = 0; r < 3u; ++r)
                shadowPut(991u + r, m.at(ltm + 16u * r, 16u));
            shadowPut(994u, m.at(ltm + 0x30u, 12u), 12u);
            std::memset(g_shadow + 994u * 16u + 12u, 0, 4);
        }
        else if (pc == kA4dLightingUpload)
        {
            shadowPut(995u, m.at(a0 + kLightColour, 16u));
            for (uint32_t i = 0; i < 4u; ++i)
            {
                const uint32_t light = m.r32(a1 + 4u * i);
                shadowPut(996u + i, m.at(light + kLightColour, 16u));
                shadowPut(1000u + i, m.at(m.r32(light + 4u) + kFrameLtm + 0x20u, 12u), 12u);
            }
        }
        else if (pc == kOpenVU1SetupPktNew)
        {
            if (a0)
            {
                for (uint32_t r = 0; r < 4u; ++r)
                {
                    shadowPut(1008u + r, m.at(a0 + 16u * r, 12u), 12u);
                    shadowPut(1008u + r, m.at(a0 + 16u * r + 8u, 4u), 4u, 12u);
                }
                std::memset(g_shadow + 1012u * 16u, 0, 32);
            }
            for (uint32_t r = 0; r < 4u; ++r)
                shadowPut(1014u + r, m.at(kXMaxYMax + 16u * r, 16u));
        }
    }
    // the constants of a G3x bridge (after it ran), then the object's rows queued for the marker of mesh; xd false
    // (another bridge that calls marked instance data: its call is a marker too): no rows
    std::vector<uint8_t> g_planned; // EE thread: the packets of the last bridge call, empty if not planned
    void shadowBridge(const Mem &m, uint32_t pc, uint32_t pipeData, uint32_t gp, uint32_t mesh, bool xd)
    {
        g_planned.clear();
        if (!xd && g_direct)
            return;
        if (!xd)
        {
            std::lock_guard<std::mutex> lock(g_shadowMutex);
            g_shadows.push_back(Shadow{mesh, {}});
            return;
        }
        const auto f32 = [&](uint32_t addr)
        {
            const uint32_t bits = m.r32(addr);
            float f;
            std::memcpy(&f, &bits, 4);
            return f;
        };
        const auto bits = [](float f)
        {
            uint32_t b;
            std::memcpy(&b, &f, 4);
            return b;
        };
        const bool gem = pc == kXdBridge;
        const uint32_t k = gp - (gem ? kGpGemScales : kGpScales); // colour scale, textured colour scale, alpha scale, surface scale
        const uint32_t primState = m.r32(gp - kGpPrimState);
        const float colourScale = f32((primState & 0x10u) ? k + 4u : k), alphaScale = f32(k + 8u), surfaceScale = f32(k + 12u);
        shadowPut(1018u, m.at(kGifTag128, 16u));
        shadowWords(1019u, bits(static_cast<float>(m.r8(pipeData + 0x44u)) * colourScale), bits(static_cast<float>(m.r8(pipeData + 0x45u)) * colourScale),
                    bits(static_cast<float>(m.r8(pipeData + 0x46u)) * colourScale), bits(static_cast<float>(m.r8(pipeData + 0x47u)) * alphaScale));
        const uint32_t surface = m.r32(pipeData + 0x3cu);
        shadowWords(1020u, bits(f32(surface) * surfaceScale), bits(f32(surface + 4u) * surfaceScale), bits(f32(surface + 8u) * surfaceScale),
                    m.r32(pipeData + 0x1cu));
        shadowPut(1021u, m.at(kClipVect1, 32u), 32u);
        shadowWords(1023u, m.r8(pipeData + 0x28u) & 7u, 0u, 0u, m.r32(gp - kGpUserSwitch2));
        if (gem)
        {
            const uint32_t material = m.r32(m.r32(pipeData + 0x2cu) + 8u), fx = m.r32(material + m.r32(gp - kGpMatFxOffset));
            const uint32_t texture = m.r32(material), envTexture = m.r32(fx + 4u), rasterExt = m.r32(gp - kGpRasterExt);
            const auto tex0 = [&](uint32_t tex, uint32_t reg, uint32_t row)
            {
                const uint32_t ext = tex ? m.r32(tex) + rasterExt : 0u;
                shadowWords(row, ext ? m.r32(ext + 8u) : 0u, ext ? m.r32(ext + 0xcu) : 0u, reg, 0u);
            };
            uint32_t frame = m.r32(fx);
            if (!frame)
                frame = m.r32(m.r32(kCurrentCamera) + 4u);
            shadowWords(982u, 1u, 0x20000000u, 0xeeu, 0u);
            shadowWords(983u, m.r32(fx + 0x30u), m.r32(fx + 0x34u), 0x3du, 0u);
            tex0(envTexture, 7u, 984u);
            shadowWords(985u, m.r32(gp - kGpFogcol), m.r32(gp - kGpFogcol + 4u), 0x3du, 0u);
            tex0(texture, 6u, 986u);
            shadowWords(987u, 0u, ((((m.r8(pipeData + 0x28u) & 1u) << 5) | m.r8(pipeData + 0x29u) | 0x258u) << 15) | 0x30004000u, 0x412u, 0u);
            shadowPut(988u, m.at(frame + kFrameLtm, 16u));
            shadowPut(989u, m.at(frame + kFrameLtm + 0x10u, 12u), 12u);
            shadowPut(989u, m.at(fx + 8u, 4u), 4u, 12u);
            shadowPut(990u, m.at(kEnvConstants, 16u));
        }
        Shadow shadow{mesh, {}};
        const uint32_t bones = m.r32(pipeData + 8u) == g_shadowAtomic ? g_shadowBones : ~0u; // ~0: no G3x skin setup for this object
        if (!g_direct)
        {
            shadow.rows.resize(16u + (1024u - rwobj::kXdShadowFirst) * 16u);
            std::memcpy(shadow.rows.data(), &bones, 4);
            std::memcpy(shadow.rows.data() + 16u, g_shadow + rwobj::kXdShadowFirst * 16u, shadow.rows.size() - 16u);
        }
        // the batches planned here, from the constants (xdDirectPlan runs the setup on them: q993.w, q994.w, q1004..q1006
        // stay for the object's next meshes)
        g_planned.clear();
        if ((g_direct || g_directPackets) && bones != ~0u && rwobj::g_xdDirectPlan)
        {
            const bool ok = rwobj::g_xdDirectPlan(g_shadow, mesh, gem, g_directState, g_planned);
            (ok ? g_directPlanned : g_directRefused).fetch_add(1, std::memory_order_relaxed);
            if (ok && !g_direct)
                shadow.rows.insert(shadow.rows.end(), g_planned.begin(), g_planned.end());
        }
        if (g_direct)
            return;
        std::lock_guard<std::mutex> lock(g_shadowMutex);
        if (g_shadows.size() >= 4096u)
        {
            g_shadows.pop_front();
            g_shadowDropped.fetch_add(1, std::memory_order_relaxed);
        }
        g_shadows.push_back(std::move(shadow));
    }

    // PS2X_RWDIRECT=1: the packet a G3x bridge just wrote (from packet, after its _rwDMAOpenVIFPkt, to _rwDMAPktPtr)
    // cut down to what the planned packets do not replace: the DMA tag, the A+D registers sent to the GIF (DIRECT), a
    // marker of the slot in place of the call of the instance data, and the Gem bridge's last FOGCOL. Gone: the UNPACKs
    // of its constants, the call that uploads its VU1 program (lastProgram: the guest's record of the program loaded,
    // put back) and the instance data. Layouts (qwords): generic 1 tag + 10 of constants + 5 DIRECT [+ 1 call of the
    // program] + 1 call; Gem 1 + 10 + 7 DIRECT + 10 + 5 DIRECT [+ 1] + 1 + 3. False (nothing changed) if not recognised.
    bool directRewrite(const Mem &m, uint32_t pc, uint32_t gp, uint32_t packet, uint32_t chain, uint32_t lastProgram)
    {
        const bool gem = pc == kXdBridge;
        const uint32_t head = gem ? 33u : 16u, tail = gem ? 3u : 0u, end = m.r32(gp - kGpPktPtr);
        if (end <= packet || ((end - packet) & 15u) != 0u)
            return false;
        const uint32_t n = (end - packet) / 16u, code = n - head - 1u - tail;
        uint8_t *q = n >= head + 1u + tail && code <= 1u ? const_cast<uint8_t *>(m.at(packet, n * 16u)) : nullptr;
        uint8_t *pointer = const_cast<uint8_t *>(m.at(gp - kGpPktPtr, 4u)), *program = const_cast<uint8_t *>(m.at(gp - kGpUploadedCode, 4u));
        if (!q || !pointer || !program)
            return false;
        const auto word = [&](uint32_t qword, uint32_t i)
        {
            uint32_t w;
            std::memcpy(&w, q + qword * 16u + i * 4u, 4);
            return w;
        };
        if (word(0, 0) != (gem ? 0x10000020u : 0x1000000fu) || word(head + code, 0) != 0x50000000u || word(head + code, 1) != chain ||
            (code && word(head, 0) != 0x50000000u))
            return false;
        uint32_t id;
        {
            std::lock_guard<std::mutex> lock(g_slotMutex);
            id = g_nextSlot = (g_nextSlot + 1u) & (rwobj::kDirectMesh - 1u);
            Slot &slot = g_slots[id % kSlots];
            slot.id = id;
            slot.packets.swap(g_planned);
        }
        uint32_t kept = 0;
        if (gem)
        {
            std::memmove(q + 16u, q + 11u * 16u, 7u * 16u);
            std::memmove(q + 8u * 16u, q + 28u * 16u, 5u * 16u);
            kept = 12u;
        }
        else
        {
            std::memmove(q + 16u, q + 11u * 16u, 5u * 16u);
            kept = 5u;
        }
        const uint32_t mesh = rwobj::kDirectMesh | id;
        const uint32_t tag = 0x10000000u | kept, marker[4] = {0x10000000u, 0u, 0x04000000u | (mesh & 0x3FFu), 0x14000000u | rwobj::kTokenMscal | (mesh >> 10)};
        std::memcpy(q, &tag, 4);
        std::memcpy(q + (kept + 1u) * 16u, marker, 16);
        if (tail)
            std::memmove(q + (kept + 2u) * 16u, q + (n - tail) * 16u, tail * 16u);
        const uint32_t newEnd = packet + (kept + 2u + tail) * 16u;
        std::memcpy(pointer, &newEnd, 4);
        std::memcpy(program, &lastProgram, 4);
        return true;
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
        const bool xdMarked = g_xd && (pc == kXdBridge || pc == kXdGenericBridge) && mesh && g_xdMeshes.count(mesh);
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
        uint32_t markerMesh = 0; // the mesh of the marker this call becomes at the DMA
        if (g_directVerify && chain)
        {
            std::shared_lock<std::shared_mutex> lock(g_mutex);
            if (const auto it = g_marked.find(chain); it != g_marked.end())
                markerMesh = it->second;
        }
        const uint32_t ra = getRegU32(ctx, 31), gp = getRegU32(ctx, 28);
        const bool tryDirect = g_direct && xdMarked && markerMesh;
        const uint32_t lastProgram = tryDirect ? m.r32(gp - kGpUploadedCode) : 0u;
        g_bridgePacket = tryDirect ? 1u : 0u;
        g_bridgeQwords = pc == kXdBridge ? 0x26u : 0x12u;
        original(rdram, ctx, runtime);
        const uint32_t packet = g_bridgePacket;
        g_bridgePacket = 0;
        if (markerMesh && ctx->pc != ra) // left before its end (see onDirect): no constants for this marker
        {
            g_shadowInterrupted.fetch_add(1, std::memory_order_relaxed);
            g_shadowAtomic = 0;
            shadowBridge(m, pc, pipeData, gp, markerMesh, false); // its marker still comes
            return;
        }
        if (markerMesh)
            shadowBridge(m, pc, pipeData, gp, markerMesh, xdMarked);
        if (tryDirect && !g_planned.empty() && !(packet > 1u && directRewrite(m, pc, gp, packet, chain, lastProgram)))
        {
            if (g_directLayout.fetch_add(1, std::memory_order_relaxed) < 12u)
            {
                const uint32_t end = m.r32(gp - kGpPktPtr);
                std::fprintf(stderr, "[rwhooks] DIRECT LAYOUT pc %08x packet %08x end %08x (%d qwords) chain %08x:", pc, packet, end,
                             static_cast<int>(end - packet) / 16, chain);
                for (uint32_t a = packet; a < end && a < packet + 44u * 16u && packet > 1u; a += 16u)
                    std::fprintf(stderr, " %08x.%08x", m.r32(a), m.r32(a + 4u));
                std::fprintf(stderr, "\n");
            }
        }
    }
}

namespace buzz::rwhooks
{
    void install(PS2Runtime &runtime)
    {
        const char *env = std::getenv("PS2X_RWGPU");
        if (!env || std::atoi(env) < 2)
            return;
        if (!gameprofile::require("PS2X_RWGPU>=2 (jetons)", {"rw.RpMeshPS2AllBridgeCallBack", "rw.RpPDS_G3_Matfx_PS2AllMatBridgeCallBack",
                                                              "rw.RpPDS_G3_Uva_PS2AllMatBridgeCallBack",
                                                              "rw.RpPDS_G3x_Gem_MeshPS2AllBridgeCallBack"}))
            return;
        using gameprofile::addr;
        kMeshBridge = addr("rw.RpMeshPS2AllBridgeCallBack");
        kMatfxBridge = addr("rw.RpPDS_G3_Matfx_PS2AllMatBridgeCallBack");
        kUvaBridge = addr("rw.RpPDS_G3_Uva_PS2AllMatBridgeCallBack");
        kXdBridge = addr("rw.RpPDS_G3x_Gem_MeshPS2AllBridgeCallBack");
        kXdGenericBridge = addr("rw.G3xGenericBridgeCallBack");
        kShowRaster = addr("rw.RwCameraShowRaster");
        g_rt = &runtime;
        g_stat = std::getenv("PS2X_RWDIRECT_STAT") && std::atoi(std::getenv("PS2X_RWDIRECT_STAT")) != 0;
        const auto timed = [&](uint32_t addr, const char *name)
        {
            if (!g_stat || !addr || !runtime.hasFunction(addr) || g_timed.count(addr))
                return;
            g_timed[addr] = Timed{name, runtime.lookupFunction(addr)};
            runtime.replaceFunction(addr, &onTimed);
        };
        for (const Hook &h : kHooks)
        {
            // Im3D: client vertices of the image, no persistent mesh
            const uint32_t at = addr(std::string("rw.") + h.name);
            if (h.kind != kBridge || std::string_view(h.name) == "RwIm3DPS2AllBridgeCallBack" || !at || !runtime.hasFunction(at))
                continue;
            g_original[at] = runtime.lookupFunction(at); // the trace's entry when it is on: chained
            runtime.replaceFunction(at, &onBridge);
        }
        // PS2X_RWDIRECT=1 implies PS2X_RWXD=2 (and PS2X_RWXDSETUP=2, rw_native)
        const bool directWanted = std::getenv("PS2X_RWDIRECT") && std::atoi(std::getenv("PS2X_RWDIRECT")) != 0;
        if (((std::getenv("PS2X_RWXD") && std::atoi(std::getenv("PS2X_RWXD")) >= 2) || directWanted) &&
            gameprofile::require("PS2X_RWXD=2", {"rw.G3xGenericBridgeCallBack"}) && runtime.hasFunction(kXdGenericBridge))
        {
            g_original[kXdGenericBridge] = runtime.lookupFunction(kXdGenericBridge);
            runtime.replaceFunction(kXdGenericBridge, &onBridge);
        }
        const int directVerify = std::getenv("PS2X_RWDIRECT_VERIFY") ? std::atoi(std::getenv("PS2X_RWDIRECT_VERIFY")) : 0;
        g_direct = directWanted && std::getenv("PS2X_RWXD") && std::atoi(std::getenv("PS2X_RWXD")) != 0 && std::atoi(env) >= 3;
        g_directPackets = !g_direct && directVerify >= 2;
        g_directVerify = g_direct || directVerify != 0;
        if (g_directVerify &&
            !gameprofile::require("PS2X_RWDIRECT(_VERIFY)",
                                  {"game.gp", "rw.G3xSkinAtomicSetup", "rw._rpSkinMatrixUpdating", "rw.RpPDS_G3x_A4D_LightingUpload",
                                   "rw.openVU1SetupPktNew", "rw._rwDMAOpenVIFPkt", "rw.skinGeometryExtOffset", "rw.ourGlobals",
                                   "rw.gifTag128", "rw.skyClipVect1", "rw.xMaxYMax128", "rw.gemEnvConstants", "rw._rwDMAPktPtr",
                                   "rw.g3xGemColourScales", "rw.g3xColourScales", "rw.skyPrim_State", "rw.skyUserSwitch2",
                                   "rw.MatFXMaterialDataOffset", "rw.skyRasterExt", "rw.skyFogcol", "rw.skyUploadedCode"}))
            g_direct = g_directPackets = g_directVerify = false;
        if (g_directVerify)
        {
            using gameprofile::gpOffset;
            kXdSkinSetup = addr("rw.G3xSkinAtomicSetup"), kSkinMatrixUpdating = addr("rw._rpSkinMatrixUpdating");
            kA4dLightingUpload = addr("rw.RpPDS_G3x_A4D_LightingUpload"), kOpenVU1SetupPktNew = addr("rw.openVU1SetupPktNew");
            kOpenVIFPkt = addr("rw._rwDMAOpenVIFPkt"), kSkinGeometryOffset = addr("rw.skinGeometryExtOffset");
            kCurrentCamera = addr("rw.ourGlobals"), kGifTag128 = addr("rw.gifTag128"), kClipVect1 = addr("rw.skyClipVect1");
            kXMaxYMax = addr("rw.xMaxYMax128"), kEnvConstants = addr("rw.gemEnvConstants");
            kGpPktPtr = gpOffset("rw._rwDMAPktPtr"), kGpGemScales = gpOffset("rw.g3xGemColourScales");
            kGpScales = gpOffset("rw.g3xColourScales"), kGpPrimState = gpOffset("rw.skyPrim_State");
            kGpUserSwitch2 = gpOffset("rw.skyUserSwitch2"), kGpMatFxOffset = gpOffset("rw.MatFXMaterialDataOffset");
            kGpRasterExt = gpOffset("rw.skyRasterExt"), kGpFogcol = gpOffset("rw.skyFogcol");
            kGpUploadedCode = gpOffset("rw.skyUploadedCode");
            for (const uint32_t addr : {kXdSkinSetup, kSkinMatrixUpdating, kA4dLightingUpload, kOpenVU1SetupPktNew, kOpenVIFPkt})
                if (runtime.hasFunction(addr) && (g_direct || addr != kOpenVIFPkt))
                {
                    g_original[addr] = runtime.lookupFunction(addr);
                    runtime.replaceFunction(addr, &onDirect);
                }
            if (g_direct)
                rwobj::g_xdDirectFetch = &xdDirectFetch;
            else
                rwobj::g_xdShadow = &xdShadow;
        }
        // after the bridges: a bridge's time is its entry onBridge (mesh registry included)
        for (const Hook &h : kHooks)
            if (h.kind == kBridge || h.kind == kSetup || h.kind == kNode || h.kind == kShow || h.kind == kUpload)
                timed(addr(std::string("rw.") + h.name), h.name);
        timed(kXdGenericBridge, "fn_397460(G3x bridge)");
        timed(addr("rw.RpSkyTexCacheAccessRaster"), "RpSkyTexCacheAccessRaster");
        timed(addr("rw.RpSkyTexCacheAccessSpeculate"), "RpSkyTexCacheAccessSpeculate");
        timed(addr("rw._rwDMAOpenVIFPkt"), "_rwDMAOpenVIFPkt");
        timed(addr("rw.WorldSectorRender"), "WorldSectorRender");
        timed(addr("rw.RpClumpRender"), "RpClumpRender");
        timed(addr("rw.AtomicDefaultRenderCallBack"), "AtomicDefaultRenderCallBack");
        timed(addr("rw.RpWorldRender"), "RpWorldRender");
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
