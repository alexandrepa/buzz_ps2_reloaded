// gsstats — inventory of the GS work recorded in gs_snap.bin (PS2X_GS_SNAP): draw states, transfers, CLUT loads,
// textures read from areas drawn in the same recording. Build: tools/build_gsstats.sh
//
// Usage: gsstats gs_snap.bin
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#define private public // bench only: reach GSCpuBackend's command processing and state
#include "runtime/gs/gs_cpu_backend.h"
#undef private

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <sys/time.h>
#include <ucontext.h>

struct Segment
{
    std::vector<uint8_t> vramBefore, vramAfter;
    std::array<uint16_t, 512> clut{};
    std::array<uint32_t, 2> clutCbp{};
    GSTransferCommand transfer{};
    GSTransferSnapshot transferState{};
    std::vector<GSCpuBackend::QueuedCommand> commands;
    size_t draws = 0;
};

static bool readSegment(FILE *f, Segment &seg)
{
    uint32_t header[8];
    if (std::fread(header, sizeof(header), 1, f) != 1 || header[0] != 0x31535347u)
        return false;
    if (header[3] != sizeof(GSPrimitiveBatch) || header[4] != sizeof(GSTex0Reg) || header[5] != sizeof(GSTexClutReg) ||
        header[6] != sizeof(GSTransferCommand) || header[7] != sizeof(GSTransferSnapshot))
    {
        std::fprintf(stderr, "gs_snap.bin was recorded by a different build\n");
        return false;
    }
    const uint32_t vramSize = header[1];
    seg.vramBefore.resize(vramSize);
    seg.vramAfter.resize(vramSize);
    if (std::fread(seg.vramBefore.data(), 1, vramSize, f) != vramSize ||
        std::fread(seg.clut.data(), sizeof(seg.clut), 1, f) != 1 ||
        std::fread(seg.clutCbp.data(), sizeof(seg.clutCbp), 1, f) != 1 ||
        std::fread(&seg.transfer, sizeof(seg.transfer), 1, f) != 1 ||
        std::fread(&seg.transferState, sizeof(seg.transferState), 1, f) != 1)
        return false;
    seg.commands.resize(header[2]);
    for (GSCpuBackend::QueuedCommand &command : seg.commands)
    {
        uint8_t kind = 0;
        uint32_t size = 0;
        if (std::fread(&kind, 1, 1, f) != 1 || std::fread(&command.batch, sizeof(command.batch), 1, f) != 1 ||
            std::fread(&command.tex0, sizeof(command.tex0), 1, f) != 1 ||
            std::fread(&command.texclut, sizeof(command.texclut), 1, f) != 1 ||
            std::fread(&command.transfer, sizeof(command.transfer), 1, f) != 1 ||
            std::fread(&command.csr, sizeof(command.csr), 1, f) != 1 || std::fread(&size, sizeof(size), 1, f) != 1)
            return false;
        command.kind = static_cast<GSCpuBackend::QueuedCommand::Kind>(kind);
        command.data.resize(size);
        if (size != 0u && std::fread(command.data.data(), 1, size, f) != size)
            return false;
        if (command.kind == GSCpuBackend::QueuedCommand::Kind::Draw)
            ++seg.draws;
    }
    return std::fread(seg.vramAfter.data(), 1, vramSize, f) == vramSize;
}


#include <tuple>
int main(int argc, char **argv)
{
    FILE *f = argc > 1 ? std::fopen(argv[1], "rb") : nullptr;
    if (!f)
        return 1;
    struct Stat { uint64_t prims = 0, bbox = 0; };
    std::map<std::string, Stat> states;
    std::map<std::string, uint64_t> transfers, texSources;
    uint64_t clutLoads = 0, uploads = 0, uploadBytes = 0, flushes = 0, draws = 0, segments = 0;
    std::set<uint32_t> drawnFbp; // frame base pointers drawn so far (in pages of 2048 words)
    Segment seg;
    while (readSegment(f, seg))
    {
        ++segments;
        for (const auto &command : seg.commands)
        {
            using K = GSCpuBackend::QueuedCommand::Kind;
            if (command.kind == K::LoadClut) { ++clutLoads; continue; }
            if (command.kind == K::TextureFlush) { ++flushes; continue; }
            if (command.kind == K::Upload) { ++uploads; uploadBytes += command.data.size(); continue; }
            if (command.kind == K::BeginTransfer)
            {
                const auto &t = command.transfer;
                char key[160];
                std::snprintf(key, sizeof(key), "dir=%u dbp=%u dbw=%u dpsm=%u sbp=%u spsm=%u %ux%u", t.trxpos.dir, t.bitbltbuf.dbp,
                              t.bitbltbuf.dbw, t.bitbltbuf.dpsm, t.bitbltbuf.sbp, t.bitbltbuf.spsm, t.trxreg.rrw, t.trxreg.rrh);
                ++transfers[key];
                continue;
            }
            ++draws;
            const GSDrawState &s = command.batch.state;
            const GSContext &c = s.context;
            const uint64_t a = c.alpha, t = c.test;
            char key[512];
            const int prim = static_cast<int>(s.prim.type);
            std::snprintf(key, sizeof(key),
                          "prim=%d fb=%u/%u/psm%u msk=%08x z=%u/psm%u zmsk=%d ztst=%u zte=%u | tme=%d tex=%u/%u/psm%u %ux%u tfx=%u tcc=%u cpsm=%u csm=%u lin=%d clamp=%llx fst=%d | abe=%d a=%llu,%llu,%llu,%llu fix=%llu pabe=%d fba=%llu | ate=%llu atst=%llu aref=%llu afail=%llu date=%llu | fge=%d iip=%d dthe=%llu colclamp=%llu",
                          prim, c.frame.fbp, c.frame.fbw, c.frame.psm, c.frame.fbmsk, c.zbuf.zbp, c.zbuf.psm, c.zbuf.zmask ? 1 : 0,
                          (unsigned)((t >> 17) & 3u), (unsigned)((t >> 16) & 1u), s.prim.tme ? 1 : 0, s.prim.tme ? c.tex0.tbp0 : 0u,
                          s.prim.tme ? c.tex0.tbw : 0u, s.prim.tme ? c.tex0.psm : 0u, s.prim.tme ? 1u << c.tex0.tw : 0u, s.prim.tme ? 1u << c.tex0.th : 0u,
                          s.prim.tme ? c.tex0.tfx : 0u, s.prim.tme ? c.tex0.tcc : 0u, s.prim.tme ? c.tex0.cpsm : 0u, s.prim.tme ? c.tex0.csm : 0u,
                          s.prim.tme && s.linearFilter ? 1 : 0, (unsigned long long)(s.prim.tme ? c.clamp : 0), s.prim.fst ? 1 : 0,
                          s.prim.abe ? 1 : 0, (unsigned long long)(a & 3), (unsigned long long)((a >> 2) & 3), (unsigned long long)((a >> 4) & 3),
                          (unsigned long long)((a >> 6) & 3), (unsigned long long)((a >> 32) & 0xFF), s.pabe ? 1 : 0, (unsigned long long)(c.fba & 1),
                          (unsigned long long)(t & 1), (unsigned long long)((t >> 1) & 7), (unsigned long long)((t >> 4) & 0xFF),
                          (unsigned long long)((t >> 12) & 3), (unsigned long long)((t >> 14) & 1), s.prim.fge ? 1 : 0, s.prim.iip ? 1 : 0,
                          (unsigned long long)s.dthe, (unsigned long long)s.colclamp);
            Stat &st = states[key];
            ++st.prims;
            float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
            const int nv = command.batch.vertexCount;
            for (int i = 0; i < nv; ++i)
            {
                x0 = std::min(x0, command.batch.vertices[i].x); x1 = std::max(x1, command.batch.vertices[i].x);
                y0 = std::min(y0, command.batch.vertices[i].y); y1 = std::max(y1, command.batch.vertices[i].y);
            }
            st.bbox += static_cast<uint64_t>(std::max(0.0f, x1 - x0) * std::max(0.0f, y1 - y0));
            if (s.prim.tme)
            {
                char tk[96];
                std::snprintf(tk, sizeof(tk), "tbp=%u psm=%u %s", c.tex0.tbp0, c.tex0.psm,
                              drawnFbp.count(c.tex0.tbp0 / 32u) ? "(drawn earlier: render target)" : "");
                ++texSources[tk];
            }
            drawnFbp.insert(c.frame.fbp);
        }
    }
    std::fclose(f);
    std::printf("%llu segments, %llu draws, %llu CLUT loads, %llu texture flushes, %llu uploads (%llu bytes)\n",
                (unsigned long long)segments, (unsigned long long)draws, (unsigned long long)clutLoads, (unsigned long long)flushes,
                (unsigned long long)uploads, (unsigned long long)uploadBytes);
    std::vector<std::pair<uint64_t, std::string>> sorted;
    for (const auto &[k, v] : states) sorted.emplace_back(v.bbox, k);
    std::sort(sorted.rbegin(), sorted.rend());
    std::printf("\n== draw states by bbox area (%zu distinct) ==\n", sorted.size());
    for (const auto &[bbox, k] : sorted) std::printf("%10llu px %7llu prims  %s\n", (unsigned long long)bbox, (unsigned long long)states[k].prims, k.c_str());
    std::printf("\n== transfers ==\n");
    for (const auto &[k, v] : transfers) std::printf("%6llu  %s\n", (unsigned long long)v, k.c_str());
    std::printf("\n== texture sources ==\n");
    for (const auto &[k, v] : texSources) std::printf("%7llu  %s\n", (unsigned long long)v, k.c_str());
    return 0;
}
