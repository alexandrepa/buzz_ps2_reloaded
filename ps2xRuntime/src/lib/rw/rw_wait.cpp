// buzz-native: blocking waits in place of RenderWare's busy-wait on its DMA queue, see rw_wait.h.
#include "rw_wait.h"
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"

#include <cstdio>
#include <cstdlib>

namespace
{
    constexpr uint32_t kForceBufferSwap = 0x0033a900u; // _rwDMAForceBufferSwap
    constexpr uint32_t kWaitLoop = 0x0033a9d8u;        // its loop's head, the target of its back edge (bnez at 0x33aa10)

    PS2Runtime::RecompiledFunction g_swap = nullptr;

    void onSwap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kForceBufferSwap)
            runtime->eeScheduler().armGuestSpin(ctx, kWaitLoop);
        g_swap(rdram, ctx, runtime);
    }
}

namespace buzz::rwwait
{
    void install(PS2Runtime &runtime)
    {
        const char *env = std::getenv("PS2X_WAIT_BLOCK");
        if (!env || std::atoi(env) == 0 || !runtime.hasFunction(kForceBufferSwap))
            return;
        g_swap = runtime.lookupFunction(kForceBufferSwap);
        runtime.replaceFunction(kForceBufferSwap, &onSwap);
        std::fprintf(stderr, "[rwwait] attentes bloquantes (file DMA de RenderWare, VuWorker, GsFeeder)\n");
    }
}
