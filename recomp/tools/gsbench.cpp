// gsbench — replays rasterizer work recorded by the runtime (PS2X_GS_SNAP=<VBlank tick> writes gs_snap.bin: per
// worker segment the VRAM/CLUT state, the queued commands and the VRAM afterwards) through GSCpuBackend's command
// processing, checks the resulting VRAM against the recording and reports the time. Build: tools/build_gsbench.sh
//
// Usage: gsbench [--reps N] [--segments K] [--profile] gs_snap.bin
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

static std::vector<uintptr_t> g_samples;
static void onProf(int, siginfo_t *, void *context)
{
    if (g_samples.size() < g_samples.capacity())
        g_samples.push_back(static_cast<uintptr_t>(static_cast<ucontext_t *>(context)->uc_mcontext.gregs[REG_RIP]));
}

int main(int argc, char **argv)
{
    int reps = 3, maxSegments = 1000;
    bool profile = false;
    const char *path = nullptr;
    for (int i = 1; i < argc; ++i)
    {
        if (!std::strcmp(argv[i], "--reps") && i + 1 < argc)
            reps = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--segments") && i + 1 < argc)
            maxSegments = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--profile"))
            profile = true;
        else
            path = argv[i];
    }
    FILE *f = path ? std::fopen(path, "rb") : nullptr;
    if (!f)
    {
        std::fprintf(stderr, "usage: gsbench [--reps N] [--segments K] [--profile] gs_snap.bin\n");
        return 1;
    }
    std::vector<Segment> segments;
    while (static_cast<int>(segments.size()) < maxSegments)
    {
        Segment seg;
        if (!readSegment(f, seg))
            break;
        segments.push_back(std::move(seg));
    }
    std::fclose(f);
    if (segments.empty())
        return 1;

    std::vector<uint8_t> vram(segments[0].vramBefore.size());
    GSCpuBackend gs;
    gs.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));

    const auto runSegment = [&](const Segment &seg)
    {
        std::memcpy(vram.data(), seg.vramBefore.data(), vram.size());
        gs.m_clut = seg.clut;
        gs.m_clutCbp = seg.clutCbp;
        gs.m_transfer = seg.transfer;
        gs.m_transferState = seg.transferState;
        gs.TextureFlushNow(); // start every replay with empty texture page caches
        std::vector<GSCpuBackend::QueuedCommand> work = seg.commands;
        gs.ProcessCommands(work);
    };

    size_t draws = 0, differing = 0;
    for (size_t i = 0; i < segments.size(); ++i)
    {
        runSegment(segments[i]);
        draws += segments[i].draws;
        size_t diff = 0;
        for (size_t b = 0; b < vram.size(); ++b)
            diff += vram[b] != segments[i].vramAfter[b] ? 1u : 0u;
        if (diff != 0u)
        {
            ++differing;
            std::printf("segment %zu (%zu commands, %zu draws): %zu VRAM bytes differ from the recording\n", i,
                        segments[i].commands.size(), segments[i].draws, diff);
        }
    }

    if (profile)
    {
        g_samples.reserve(1u << 22);
        struct sigaction sa{};
        sa.sa_sigaction = onProf;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigaction(SIGPROF, &sa, nullptr);
        itimerval timer{};
        timer.it_interval.tv_usec = 1000;
        timer.it_value.tv_usec = 1000;
        setitimer(ITIMER_PROF, &timer, nullptr);
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (int rep = 0; rep < reps; ++rep)
        for (const Segment &seg : segments)
            runSegment(seg);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (profile)
    {
        itimerval off{};
        setitimer(ITIMER_PROF, &off, nullptr);
        Dl_info info{};
        dladdr(reinterpret_cast<void *>(&main), &info);
        const uintptr_t base = reinterpret_cast<uintptr_t>(info.dli_fbase);
        std::map<uintptr_t, uint64_t> counts;
        for (uintptr_t pc : g_samples)
            ++counts[pc - base];
        if (FILE *out = std::fopen("gsbench_profile.txt", "w"))
        {
            for (const auto &[pc, n] : counts)
                std::fprintf(out, "%lx %llu\n", static_cast<unsigned long>(pc), static_cast<unsigned long long>(n));
            std::fclose(out);
        }
    }
    // the VRAM copies per segment are part of the measured time; report them separately
    const auto c0 = std::chrono::steady_clock::now();
    for (int rep = 0; rep < reps; ++rep)
        for (const Segment &seg : segments)
            std::memcpy(vram.data(), seg.vramBefore.data(), vram.size());
    const double copySeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - c0).count();
    std::printf("%zu segments (%zu draws), %zu differing; %.1f ms per pass (%.3f ms of VRAM copies), %.2f us/draw\n",
                segments.size(), draws, differing, 1000.0 * seconds / reps, 1000.0 * copySeconds / reps,
                1e6 * (seconds - copySeconds) / reps / static_cast<double>(draws));
    return differing != 0;
}
