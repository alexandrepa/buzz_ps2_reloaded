// vu1bench — replays VU1 programs recorded by the runtime (PS2X_VU1_SNAP=M writes vu1_snap_NNN.bin: code, data
// and VU1State before and after one program) through VU1Interpreter, checks the final state and data against the
// recording and reports the interpreter speed. Build: tools/build_vu1bench.sh
//
// Usage: vu1bench [--reps N] [--verify] vu1_snap_*.bin
//   --verify also sets PS2X_VU1_VERIFY=1 (every program is checked against the reference interpreter as well)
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
#define private public // bench only: reach VU1Interpreter state and PS2Memory::markVU1CodeModified
#include "runtime/ps2_memory.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_vu1.h"
#undef private

#include <chrono>
#include <csignal>
#include <cstdio>
#include <sys/time.h>
#include <ucontext.h>
#include <dlfcn.h>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace buzz { extern std::atomic<uint64_t> g_vu1Pairs; }

// --profile: SIGPROF samples of the instruction pointer, written as "offset count" to vu1bench_profile.txt
static std::vector<uintptr_t> g_samples;
static void onProf(int, siginfo_t *, void *context)
{
    if (g_samples.size() < g_samples.capacity())
        g_samples.push_back(static_cast<uintptr_t>(static_cast<ucontext_t *>(context)->uc_mcontext.gregs[REG_RIP]));
}

struct Snapshot
{
    std::string name;
    uint32_t codeSize = 0, dataSize = 0, startPc = 0, top = 0, itop = 0, maxCycles = 0;
    std::vector<uint8_t> code, dataBefore, dataAfter;
    VU1State before{}, after{};
    uint64_t cycleBefore = 0, cycleAfter = 0;
};

static bool load(const char *path, Snapshot &snap)
{
    FILE *f = std::fopen(path, "rb");
    if (!f)
        return false;
    uint32_t header[8];
    bool ok = std::fread(header, sizeof(header), 1, f) == 1 && header[0] == 0x31555653u && header[7] == sizeof(VU1State);
    if (ok)
    {
        snap.name = path;
        snap.codeSize = header[1];
        snap.dataSize = header[2];
        snap.startPc = header[3] & 0x7FFFFFFFu; // bit 31: an MSCNT continuation (replayed from that address)
        snap.top = header[4];
        snap.itop = header[5];
        snap.maxCycles = header[6];
        snap.code.resize(snap.codeSize);
        snap.dataBefore.resize(snap.dataSize);
        snap.dataAfter.resize(snap.dataSize);
        ok = std::fread(snap.code.data(), 1, snap.codeSize, f) == snap.codeSize &&
             std::fread(snap.dataBefore.data(), 1, snap.dataSize, f) == snap.dataSize &&
             std::fread(&snap.before, sizeof(VU1State), 1, f) == 1 &&
             std::fread(&snap.cycleBefore, sizeof(uint64_t), 1, f) == 1 &&
             std::fread(snap.dataAfter.data(), 1, snap.dataSize, f) == snap.dataSize &&
             std::fread(&snap.after, sizeof(VU1State), 1, f) == 1 &&
             std::fread(&snap.cycleAfter, sizeof(uint64_t), 1, f) == 1;
    }
    std::fclose(f);
    return ok;
}

int main(int argc, char **argv)
{
    int reps = 20;
    bool profile = false;
    std::vector<Snapshot> snaps;
    for (int i = 1; i < argc; ++i)
    {
        if (!std::strcmp(argv[i], "--reps") && i + 1 < argc)
            reps = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--profile"))
            profile = true;
        else if (!std::strcmp(argv[i], "--verify"))
            setenv("PS2X_VU1_VERIFY", "1", 1);
        else
        {
            Snapshot snap;
            if (load(argv[i], snap))
                snaps.push_back(std::move(snap));
            else
                std::fprintf(stderr, "skipping %s\n", argv[i]);
        }
    }
    if (snaps.empty())
    {
        std::fprintf(stderr, "usage: vu1bench [--reps N] [--verify] vu1_snap_*.bin\n");
        return 1;
    }

    PS2Memory memory;
    memory.initialize();
    std::vector<uint8_t> vram(4u << 20);
    GS gs;
    gs.init(vram.data(), static_cast<uint32_t>(vram.size()));
    VU1Interpreter vu(VU1Interpreter::Unit::VU1);

    // correctness: each program from its recorded state must end in its recorded state
    int bad = 0;
    for (const Snapshot &snap : snaps)
    {
        std::memcpy(memory.getVU1Code(), snap.code.data(), snap.codeSize);
        memory.markVU1CodeModified();
        std::memcpy(memory.getVU1Data(), snap.dataBefore.data(), snap.dataSize);
        vu.m_state = snap.before;
        vu.m_cycle = snap.cycleBefore;
        vu.execute(memory.getVU1Code(), snap.codeSize, memory.getVU1Data(), snap.dataSize, gs, &memory, snap.startPc,
                   snap.top, snap.itop, snap.maxCycles);
        std::string diff;
        if (vu.m_cycle != snap.cycleAfter)
            diff += " cycle";
        if (std::memcmp(memory.getVU1Data(), snap.dataAfter.data(), snap.dataSize) != 0)
            diff += " data";
        if (std::memcmp(vu.m_state.vf, snap.after.vf, sizeof(snap.after.vf)) != 0)
            diff += " vf";
        if (std::memcmp(vu.m_state.vi, snap.after.vi, sizeof(snap.after.vi)) != 0)
            diff += " vi";
        if (std::memcmp(vu.m_state.acc, snap.after.acc, sizeof(snap.after.acc)) != 0)
            diff += " acc";
        if (vu.m_state.mac != snap.after.mac || vu.m_state.clip != snap.after.clip)
            diff += " flags";
        if (!vu.m_loose && vu.m_state.status != snap.after.status) // the loose mode does not keep the status
            diff += " status";
        if (vu.m_state.pc != snap.after.pc)
            diff += " pc";
        if (!diff.empty())
        {
            ++bad;
            std::printf("MISMATCH %s:%s\n", snap.name.c_str(), diff.c_str());
        }
    }

    // speed
    const uint64_t pairs0 = buzz::g_vu1Pairs.load();
    uint64_t cycles = 0;
    if (profile)
    {
        g_samples.reserve(1u << 20);
        struct sigaction sa{};
        sa.sa_sigaction = onProf;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigaction(SIGPROF, &sa, nullptr);
        itimerval timer{};
        timer.it_interval.tv_usec = 200;
        timer.it_value.tv_usec = 200;
        setitimer(ITIMER_PROF, &timer, nullptr);
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (int rep = 0; rep < reps; ++rep)
        for (const Snapshot &snap : snaps)
        {
            if (snap.codeSize != 0u && std::memcmp(memory.getVU1Code(), snap.code.data(), snap.codeSize) != 0)
            {
                std::memcpy(memory.getVU1Code(), snap.code.data(), snap.codeSize);
                memory.markVU1CodeModified();
            }
            std::memcpy(memory.getVU1Data(), snap.dataBefore.data(), snap.dataSize);
            vu.m_state = snap.before;
            vu.m_cycle = snap.cycleBefore;
            vu.execute(memory.getVU1Code(), snap.codeSize, memory.getVU1Data(), snap.dataSize, gs, &memory,
                       snap.startPc, snap.top, snap.itop, snap.maxCycles);
            cycles += vu.m_cycle - snap.cycleBefore;
        }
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
        if (FILE *f = std::fopen("vu1bench_profile.txt", "w"))
        {
            for (const auto &[pc, n] : counts)
                std::fprintf(f, "%lx %llu\n", static_cast<unsigned long>(pc), static_cast<unsigned long long>(n));
            std::fclose(f);
        }
        std::printf("%zu samples -> vu1bench_profile.txt\n", g_samples.size());
    }
    const uint64_t pairs = buzz::g_vu1Pairs.load() - pairs0;
    std::printf("%zu programs, %d mismatching; %llu pairs, %llu cycles in %.3f s: %.1f ns/pair\n", snaps.size(), bad,
                static_cast<unsigned long long>(pairs), static_cast<unsigned long long>(cycles), seconds,
                pairs ? seconds * 1e9 / static_cast<double>(pairs) : 0.0);
    return bad != 0;
}
