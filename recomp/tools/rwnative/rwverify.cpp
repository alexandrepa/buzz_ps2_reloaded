// rwverify — replays VU1 snapshots (vu1_snap_*.bin) with PS2X_RWNATIVE=2: G3_GenericPER batches run natively and on
// the VU1, and every packet is compared (counts and mismatches are printed by the runtime). Build: tools/rwnative/build.sh
#define private public
#include "runtime/ps2_vu1.h"
#include "runtime/ps2_memory.h"
#include "runtime/gs/gs_frontend.h"
#undef private
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

int main(int argc, char **argv)
{
    setenv("PS2X_RWNATIVE", "2", 0);
    PS2Memory memory;
    memory.initialize();
    std::vector<uint8_t> vram(4u << 20);
    GS gs;
    gs.init(vram.data(), static_cast<uint32_t>(vram.size()));
    VU1Interpreter vu(VU1Interpreter::Unit::VU1);
    int runs = 0;
    for (int i = 1; i < argc; ++i)
    {
        FILE *f = std::fopen(argv[i], "rb");
        if (!f)
            continue;
        uint32_t h[8];
        std::vector<uint8_t> code, data;
        VU1State before{};
        uint64_t cycle = 0;
        bool ok = std::fread(h, sizeof(h), 1, f) == 1 && h[0] == 0x31555653u && h[7] == sizeof(VU1State);
        if (ok)
        {
            code.resize(h[1]);
            data.resize(h[2]);
            ok = std::fread(code.data(), 1, code.size(), f) == code.size() && std::fread(data.data(), 1, data.size(), f) == data.size() &&
                 std::fread(&before, sizeof(before), 1, f) == 1 && std::fread(&cycle, sizeof(cycle), 1, f) == 1;
        }
        std::fclose(f);
        if (!ok)
            continue;
        std::memcpy(memory.getVU1Code(), code.data(), code.size());
        memory.markVU1CodeModified();
        std::memcpy(memory.getVU1Data(), data.data(), data.size());
        vu.m_state = before;
        vu.m_cycle = cycle;
        std::vector<uint8_t> sink;
        // RWVERIFY_COMPARE=1: no capture here, so that runGemNative compares its packets with the VU1's
        static const bool s_compare = std::getenv("RWVERIFY_COMPARE") && std::atoi(std::getenv("RWVERIFY_COMPARE")) != 0;
        vu.m_gifCapture = s_compare ? nullptr : &sink;
        vu.m_gifCaptureOnly = !s_compare;
        if (h[3] & 0x80000000u) // MSCNT continuation
            vu.resume(memory.getVU1Code(), h[1], memory.getVU1Data(), h[2], gs, &memory, h[4], h[5], 1u << 30);
        else
            vu.execute(memory.getVU1Code(), h[1], memory.getVU1Data(), h[2], gs, &memory, h[3], h[4], h[5], 1u << 30);
        ++runs;
    }
    std::printf("%d snapshots replayed\n", runs);
    return 0;
}
