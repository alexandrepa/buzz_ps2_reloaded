// buzz-native: native-only mode, what the PS2 transport still carries around the tokens (chantier 1, voie V19).
#pragma once

#include <atomic>
#include <cstdint>

namespace buzz::rwonly
{
    // PS2X_RWONLY_STAT=1: counts of the transport (DMA chains copied by the game thread, VIF1 codes run by the VU
    // worker, GIF packets queued for the GS feeder, by kind), reported at exit as [rwonly]
    bool statsWanted();
    // PS2X_RWONLY=1 (supposes the reference setting and PS2X_RWXD=1): the transport hands its work over in batches
    // (the GS feeder is woken every PS2X_FEEDER_BATCH packets, 32, or at the end of a VU worker job), and the memory
    // nothing uses any more goes back to the system (malloc_trim every 10 s, GPU backend queues shrunk after a peak)
    bool enabled();
    // the VU worker finished a job: gives the heap's free pages back every 10 s (PS2X_RWONLY=1)
    void jobDone();

    struct Stats
    {
        std::atomic<uint64_t> chains[3]{}, chainBytes[3]{}, chainNs[3]{}; // VIF0, VIF1, GIF (path 3)
        std::atomic<uint64_t> tokenCalls{0}, keptCalls{0};               // VIF1 CALLs replaced by a token marker
        std::atomic<uint64_t> vifCodes[128]{}, vifBytes[128]{};          // VIF1 codes by opcode, with their data
        // GIF packets to the GS feeder: objects (tokens, B1), groups, others by GIF tag (format, primitive)
        std::atomic<uint64_t> packets{0}, packetBytes{0}, objects{0}, objectBytes{0}, groups{0}, groupBytes{0};
        std::atomic<uint64_t> tags[4]{}, tagBytes[4]{}, prims[8]{}, primQw[8]{}, adOnly{0}, adOnlyBytes{0};
    };
    extern Stats g_stats;

    // the GS feeder's packet (VU worker thread); every 10 s, prints the rates of the interval
    void notePacket(const uint8_t *data, uint32_t size);
    // a VIF1 code and the bytes it took, data included
    inline void noteVifCode(uint8_t opcode, uint32_t bytes)
    {
        g_stats.vifCodes[opcode & 0x7Fu].fetch_add(1u, std::memory_order_relaxed);
        g_stats.vifBytes[opcode & 0x7Fu].fetch_add(bytes, std::memory_order_relaxed);
    }
}
