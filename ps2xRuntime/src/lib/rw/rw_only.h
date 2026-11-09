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

    // PS2X_RWMPG=1 (voie V22): a VIF1 chain's microcode (a DMA tag whose second VIFcode is an MPG and whose data holds
    // only MPG instructions, NOP and FLUSH codes: RenderWare's pipeline code, RET of 677 qwords) is not copied into the
    // chain: the game thread keeps an immutable copy per (source, MPG code) and version, the chain carries MPG with
    // imm 0x8000 | id and no data, and the VU worker loads the kept uploads (same compare as an MPG)
    bool mpgWanted();
    // game thread: the MPG code of the tag and the tag's data in RDRAM; true and the marker code when the data stays out
    bool mpgMarker(uint32_t srcAddr, uint32_t mpgCode, const uint8_t *data, uint32_t bytes, uint32_t &marker);
    struct MpgUpload
    {
        uint32_t dest, bytes; // in the VU1 micro memory
        const uint8_t *code;
    };
    // VU worker: the kept uploads of a marker's id, null if unknown
    const MpgUpload *mpgUploads(uint32_t id, uint32_t &count);
}
