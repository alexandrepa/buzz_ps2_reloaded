// buzz-native: blocking waits in place of RenderWare's busy-wait on its DMA queue (chantier 1, voie V17).
#pragma once

class PS2Runtime;

namespace buzz::rwwait
{
    // _rwDMAForceBufferSwap waits for the sky DMA queue to empty, which happens in its interrupt handlers (DMA end,
    // VBlank: the queue holds a flip until the next one). Its loop, while (rwDMADispatchPtr != rwDMADispatchEnd ||
    // rwDMADispatching) { if (rwDMAHYieldFunc) rwDMAHYieldFunc(); }, spun in the generated code until an event made
    // a checkpoint hand control back; the EE scheduler then recognised it at its head and skipped EE time (IDLE_SKIP).
    // PS2X_WAIT_BLOCK=1: the hook arms the loop's first back edge (EeScheduler::armGuestSpin) and the scheduler sleeps
    // there until the next event or deadline (blockGuestSpin; rw-sleep in PS2X_VSYNC_LOG). Otherwise nothing changes.
    void install(PS2Runtime &runtime);
}
