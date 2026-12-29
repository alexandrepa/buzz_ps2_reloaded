// Exercise real VSync waits: PAL needs 20 ms and the matching EE cycles,
// while selecting NTSC again must restore the previous cadence.
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "Syscalls/System.h"
#include <chrono>
#include <cstdio>
#include <vector>

extern const uint32_t g_ps2RecompiledFunctionTableBase = 0x1000;
extern const uint32_t g_ps2RecompiledFunctionTableEnd = 0x1004;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount = 1;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[1] = {};

namespace {
constexpr uint32_t kMain = 0x1000;
constexpr uint64_t kFields = 12;
uint64_t lastCycle;

void mainThread(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &ee = runtime->eeScheduler();
    if (ee.currentVSyncTick() == kFields) {
        ee.publishSnapshot();
        lastCycle = ee.snapshot().eeCycle;
        runtime->requestStop();
        return;
    }
    ctx->pc = kMain;
    ee.waitVSync(ee.currentVSyncTick());
}
}

int main()
{
    bool valid = true;
    for (unsigned mode : {3u, 2u, 3u}) {
        PS2Runtime runtime;
        std::vector<uint8_t> ram(PS2_RAM_SIZE);
        R5900Context ctx{}; ctx.pc = kMain;
        SET_GPR_U32(&ctx, 4, 1u);
        SET_GPR_U32(&ctx, 5, mode);
        SET_GPR_U32(&ctx, 6, 1u);
        const uint64_t periodUs = mode == 3u ? 20000u : 16667u;
        const uint64_t periodCycles = (periodUs * EeScheduler::kEeClockHz + 999999u) / 1000000u;
        const uint64_t firstCycles = (16667u * EeScheduler::kEeClockHz + 999999u) / 1000000u;
        runtime.registerFunction(kMain, mainThread);
        auto &ee = runtime.eeScheduler(); ee.reset(ram.data(), ctx);
        ps2_syscalls::SetGsCrt(ram.data(), &ctx, &runtime); // as a game does, once the EE runs: the VBlank already scheduled keeps 60 Hz
        valid &= ps2_syscalls::getCrtRefreshRate() == (mode == 3u ? 50u : 60u);
        valid &= runtime.memory().gs().smode2 == 3u;

        const auto start = std::chrono::steady_clock::now();
        ee.run();
        const double elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        // The resumed guest function is entered after one dispatcher step.
        const uint64_t expectedCycles = firstCycles + (kFields - 1) * periodCycles + EeScheduler::kGuestDispatchCycles;
        const double expectedMs = (16667u + (kFields - 1) * periodUs) / 1000.0;
        // Wall-clock upper slack permits a loaded host; cycle spacing is exact.
        const bool ok = lastCycle == expectedCycles && elapsedMs >= expectedMs - 2.0 && elapsedMs < expectedMs + 200.0;
        valid &= ok;
        std::printf("CRT mode %u: %llu EE cycles, %.2f ms for %llu fields (expected %llu, %.2f): %s\n",
                    mode, (unsigned long long)lastCycle, elapsedMs, (unsigned long long)kFields,
                    (unsigned long long)expectedCycles, expectedMs, ok ? "ok" : "FAILED");
    }
    return valid ? 0 : 1;
}
