// buzz-native: blocking waits in place of RenderWare's busy-wait on its DMA queue, see rw_wait.h.
#include "rw_wait.h"
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "../game_profile.h"

#include <cstdio>
#include <cstdlib>

namespace
{
    uint32_t kForceBufferSwap = 0; // rw._rwDMAForceBufferSwap
    uint32_t kWaitLoop = 0;        // rw._rwDMAForceBufferSwap.loop: its loop's head, the target of its back edge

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
        if (!env || std::atoi(env) == 0 || !gameprofile::require("PS2X_WAIT_BLOCK", {"rw._rwDMAForceBufferSwap", "rw._rwDMAForceBufferSwap.loop"}))
            return;
        kForceBufferSwap = gameprofile::addr("rw._rwDMAForceBufferSwap");
        kWaitLoop = gameprofile::addr("rw._rwDMAForceBufferSwap.loop");
        if (!runtime.hasFunction(kForceBufferSwap))
            return;
        g_swap = runtime.lookupFunction(kForceBufferSwap);
        runtime.replaceFunction(kForceBufferSwap, &onSwap);
        std::fprintf(stderr, "[rwwait] attentes bloquantes (file DMA de RenderWare, VuWorker, GsFeeder)\n");
    }
}
