// buzz-native: RenderWare call trace and capture (chantier 1, voie V3). Each traced entry point's slot in the
// recompiled function table is replaced by onEntry, which records the call and then runs the recompiled function
// unchanged. Only the entry slot is replaced: code resumed inside the function after a scheduler checkpoint goes
// straight to the original, so each call is recorded once. Lines and checks: rw_trace_format.h.
#include "rw_trace.h"
#include "rw_trace_format.h"
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "../game_profile.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace buzz
{
    void vuCaptureStopAtNextJob(); // ps2_memory.cpp
}

namespace
{
    using namespace rwtrace;

    struct Installed
    {
        Kind kind;
        PS2Runtime::RecompiledFunction original;
    };

    PS2Runtime *g_rt = nullptr;
    std::unordered_map<uint32_t, Installed> g_hooks; // written and read by the EE thread only
    std::unordered_set<uint32_t> g_pipelinesSeen;
    Context g_ctx;
    FILE *g_text = nullptr;
    uint64_t g_frame = 0, g_textFrames = 0, g_textFrameLimit = 600;
    uint32_t g_report = 300, g_counts[kKindCount] = {};
    bool g_showSeen = false;

    // capture: armed by the control socket thread, run by the EE thread
    std::mutex g_capMutex;
    std::string g_capPrefix;
    uint32_t g_capFrames = 1, g_capFrame = 0;
    std::atomic<int> g_capState{0}; // 0 none, 1 armed, 2 recording, 3 written
    FILE *g_cap = nullptr;
    bool g_snapshotPending = false;

    void onEntry(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

    uint32_t g_nodeDefPS2AllMat = 0; // rw.nodePS2AllMatCSL of the game (kNodeDefPS2AllMat in SCES-553.86)

    void hookAddress(uint32_t addr, Kind kind)
    {
        if (!addr || g_hooks.count(addr) || !g_rt->hasFunction(addr))
            return;
        g_hooks[addr] = {kind, g_rt->lookupFunction(addr)};
        g_rt->replaceFunction(addr, &onEntry);
    }

    // PS2AllMat nodes keep their callbacks in their private data (rxNodePS2AllMatPvtData): the PDS pipelines'
    // instance and bridge callbacks that have no name in port/rw_symbols.csv are hooked the first time seen
    void discoverPipeline(const Mem &m, uint32_t pipeline)
    {
        if (!pipeline || !g_pipelinesSeen.insert(pipeline).second)
            return;
        const uint32_t nodes = m.r32(pipeline + 8), count = std::min(m.r32(pipeline + 4), 64u);
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t node = nodes + 40u * i, pvt = m.r32(node + 20);
            if (m.r32(node) != g_nodeDefPS2AllMat || !pvt)
                continue;
            if (const uint32_t cb = m.r32(pvt + 8))
                hookAddress(cb, kInstance);
            if (const uint32_t cb = m.r32(pvt + 12))
                hookAddress(cb, kBridge);
        }
    }

    void put(const void *p, size_t n) { std::fwrite(p, 1, n, g_cap); }
    void putRecord(uint8_t kind, const void *p, uint32_t n)
    {
        put(&kind, 1), put(&n, 4);
        if (n)
            put(p, n);
    }
    void putFrame()
    {
        uint8_t payload[12];
        const uint64_t tick = g_rt->eeScheduler().currentVSyncTick();
        std::memcpy(payload, &g_capFrame, 4), std::memcpy(payload + 4, &tick, 8);
        putRecord(kRecFrame, payload, sizeof(payload));
        g_snapshotPending = true;
    }

    void report()
    {
        std::string checks;
        for (int i = 0; i < kCheckCount; ++i)
            if (g_ctx.total[i])
                checks += " " + std::string(kCheckNames[i]) + "=" + std::to_string(g_ctx.ok[i]) + "/" +
                          std::to_string(g_ctx.total[i]);
        std::fprintf(stderr, "[rwtrace] image %llu : cam %u, pipe %u, setup %u, inst %u, mesh %u, im2d %u, upload %u ;"
                             " %zu points ; contrôles%s\n",
                     static_cast<unsigned long long>(g_frame), g_counts[kCamBegin], g_counts[kPipe],
                     g_counts[kSetup], g_counts[kInstance], g_counts[kBridge],
                     g_counts[kIm2DLine] + g_counts[kIm2DTri] + g_counts[kIm2DPrim] + g_counts[kIm2DIdx],
                     g_counts[kUpload], g_hooks.size(), checks.c_str());
    }

    // a new image begins at the first RwCameraBeginUpdate after RwCameraShowRaster
    void newFrame()
    {
        if (g_report && g_frame % g_report == 0)
            report();
        ++g_frame;
        std::memset(g_counts, 0, sizeof(g_counts));
        if (g_text && g_textFrames < g_textFrameLimit && ++g_textFrames)
            std::fprintf(g_text, "== image %llu\n", static_cast<unsigned long long>(g_frame));
        const int state = g_capState.load(std::memory_order_acquire);
        if (state == 1)
        {
            std::lock_guard<std::mutex> lock(g_capMutex);
            // everything the previous image sent has reached the GS: the VU and GS captures start at this image's
            // first VU worker job, the trace at this call
            g_rt->memory().syncVuWorker();
            g_rt->memory().armVuCapture(g_capPrefix, 0xFFFFFFFFu, 0u);
            if (!(g_cap = std::fopen((g_capPrefix + ".rwt").c_str(), "wb")))
            {
                g_capState.store(0);
                return;
            }
            const uint32_t header[3] = {kMagic, kVersion, g_capFrames};
            put(header, sizeof(header));
            g_capFrame = 0;
            putFrame();
            g_capState.store(2);
            std::fprintf(stderr, "[rwtrace] capture %s : début à l'image %llu\n", g_capPrefix.c_str(),
                         static_cast<unsigned long long>(g_frame));
        }
        else if (state == 2 && ++g_capFrame >= g_capFrames)
        {
            g_rt->memory().syncVuWorker();
            buzz::vuCaptureStopAtNextJob();
            putRecord(kRecEnd, "", 0);
            std::fclose(g_cap);
            g_cap = nullptr;
            g_capState.store(3);
            std::fprintf(stderr, "[rwtrace] capture %s : %u images\n", g_capPrefix.c_str(), g_capFrames);
        }
        else if (state == 2)
            putFrame();
    }

    void record(uint8_t *rdram, R5900Context *ctx, uint32_t pc, Kind kind)
    {
        const Mem m{rdram, g_rt->memory().getScratchpad()};
        if (kind == kCamBegin && g_showSeen)
            newFrame(), g_showSeen = false;
        else if (kind == kShow)
            g_showSeen = true;
        Call c;
        c.addr = pc;
        c.kind = kind;
        for (int i = 0; i < 5; ++i)
            c.a[i] = getRegU32(ctx, 4 + i);
        if (kind == kPipe)
        {
            discoverPipeline(m, c.a[0]);
            if (isAtomic(m, c.a[1]))
            {
                const uint32_t list = m.r32(m.r32(c.a[1] + 0x18) + 0x20);
                const uint32_t n = std::min(m.r32(m.r32(c.a[1] + 0x18) + 0x24), 256u);
                for (uint32_t i = 0; i < n; ++i)
                    discoverPipeline(m, m.r32(m.r32(list + 4 * i) + 8));
            }
        }
        captureExtra(m, c);
        const std::string line = format(m, c, g_ctx);
        ++g_counts[kind];
        if (g_text && g_textFrames <= g_textFrameLimit)
            std::fprintf(g_text, "%s\n", line.c_str());
        if (g_capState.load(std::memory_order_relaxed) != 2)
            return;
        if (g_snapshotPending && kind != kCamBegin && kind != kCamEnd && kind != kShow)
        {
            const uint32_t n = Mem::kRamSize + Mem::kSprSize;
            uint8_t kindByte = kRecSnapshot;
            put(&kindByte, 1), put(&n, 4), put(rdram, Mem::kRamSize), put(m.spr, Mem::kSprSize);
            g_snapshotPending = false;
        }
        std::vector<uint8_t> payload;
        c.serialize(payload);
        const uint16_t len = static_cast<uint16_t>(std::min<size_t>(line.size(), 0xFFFFu));
        payload.insert(payload.end(), reinterpret_cast<const uint8_t *>(&len), reinterpret_cast<const uint8_t *>(&len) + 2);
        payload.insert(payload.end(), line.begin(), line.begin() + len);
        putRecord(kRecCall, payload.data(), static_cast<uint32_t>(payload.size()));
    }

    void onEntry(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t pc = ctx->pc;
        const auto it = g_hooks.find(pc);
        if (it == g_hooks.end())
        {
            std::fprintf(stderr, "[rwtrace] entrée inconnue %08x\n", pc);
            std::abort();
        }
        const Installed h = it->second; // the map may grow during the call (new pipelines)
        record(rdram, ctx, pc, h.kind);
        h.original(rdram, ctx, runtime);
    }
}

namespace buzz::rwtrace
{
    void install(PS2Runtime &runtime)
    {
        const char *env = std::getenv("PS2X_RWTRACE");
        const int mode = env ? std::atoi(env) : 0;
        if (mode <= 0)
            return;
        g_rt = &runtime;
        if (const char *r = std::getenv("PS2X_RWTRACE_REPORT"))
            g_report = static_cast<uint32_t>(std::atoi(r));
        if (mode >= 2)
        {
            const char *path = std::getenv("PS2X_RWTRACE_FILE");
            g_text = std::fopen(path && *path ? path : "rwtrace.txt", "w");
            if (const char *f = std::getenv("PS2X_RWTRACE_FRAMES"))
                g_textFrameLimit = std::strtoull(f, nullptr, 10);
        }
        // kHooks: the reference game's addresses (offline readers); the game's own come from its profile, by name
        g_nodeDefPS2AllMat = gameprofile::addr("rw.nodePS2AllMatCSL");
        for (const Hook &h : kHooks)
            if (gameprofile::require("PS2X_RWTRACE (en partie)", {std::string("rw.") + h.name}))
                hookAddress(gameprofile::addr(std::string("rw.") + h.name), h.kind);
        std::fprintf(stderr, "[rwtrace] %zu points d'entrée RenderWare tracés%s\n", g_hooks.size(),
                     g_text ? " (liste des appels écrite)" : "");
    }

    bool armCapture(const std::string &prefix, uint32_t frames)
    {
        if (!g_rt || g_capState.load() == 1 || g_capState.load() == 2)
            return false;
        std::lock_guard<std::mutex> lock(g_capMutex);
        g_capPrefix = prefix;
        g_capFrames = std::max(1u, frames);
        g_capState.store(1, std::memory_order_release);
        return true;
    }

    int captureStatus()
    {
        if (!g_rt)
            return -1;
        const int s = g_capState.load();
        return s == 3 ? 2 : s ? 1 : 0;
    }
}
