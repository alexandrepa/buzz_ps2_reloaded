// vu1kick — replays one VU1 snapshot (vu1_snap_*.bin) and writes the GIF packets its XGKICKs send to OUT, as reference
// output for the native RenderWare pipelines (tools/rwnative). Build: tools/rwnative/build.sh
// Usage: vu1kick SNAPSHOT OUT   (PS2X_RWNATIVE=1: the native pipeline's packets instead, clipped ones included)
#define private public
#include "runtime/ps2_vu1.h"
#include "runtime/ps2_memory.h"
#include "runtime/gs/gs_frontend.h"
#undef private
#include <cstdio>
#include <cstring>
#include <vector>

int main(int argc, char **argv)
{
    if (argc != 3)
    {
        std::fprintf(stderr, "usage: vu1kick SNAPSHOT OUT\n");
        return 1;
    }
    FILE *f = std::fopen(argv[1], "rb");
    if (!f)
        return 1;
    uint32_t h[8];
    if (std::fread(h, sizeof(h), 1, f) != 1 || h[0] != 0x31555653u || h[7] != sizeof(VU1State))
        return 1;
    std::vector<uint8_t> code(h[1]), data(h[2]);
    VU1State before{};
    uint64_t cycle = 0;
    if (std::fread(code.data(), 1, code.size(), f) != code.size() || std::fread(data.data(), 1, data.size(), f) != data.size() ||
        std::fread(&before, sizeof(before), 1, f) != 1 || std::fread(&cycle, sizeof(cycle), 1, f) != 1)
        return 1;
    std::fclose(f);
    PS2Memory memory;
    memory.initialize();
    std::vector<uint8_t> vram(4u << 20);
    GS gs;
    gs.init(vram.data(), static_cast<uint32_t>(vram.size()));
    VU1Interpreter vu(VU1Interpreter::Unit::VU1);
    std::memcpy(memory.getVU1Code(), code.data(), code.size());
    memory.markVU1CodeModified();
    std::memcpy(memory.getVU1Data(), data.data(), data.size());
    vu.m_state = before;
    vu.m_cycle = cycle;
    std::vector<uint8_t> kicks;
    vu.m_gifCapture = &kicks;
    vu.m_gifCaptureOnly = true;
    memory.setGifPacketCallback([&](const uint8_t *d, uint32_t n) { kicks.insert(kicks.end(), d, d + n); }); // native clipped
    const bool kickPending = vu.m_xgkick.active; // a packet of the previous program still in flight is not ours
    // run the program to its end, not the recorded slice; bit 31 of the start address: an MSCNT continuation
    if (h[3] & 0x80000000u)
        vu.resume(memory.getVU1Code(), h[1], memory.getVU1Data(), h[2], gs, &memory, h[4], h[5], 1u << 30);
    else
        vu.execute(memory.getVU1Code(), h[1], memory.getVU1Data(), h[2], gs, &memory, h[3], h[4], h[5], 1u << 30);
    // PATH1 may still be sending this program's last packet: finish it from the final data memory
    if (vu.m_xgkick.active)
    {
        vu.m_activeVuData = memory.getVU1Data();
        vu.m_activeVuDataSize = h[2];
        vu.advanceXgkickTo(vu.m_cycle + (1u << 20));
    }
    if (kickPending)
        std::fprintf(stderr, "note: a previous packet was in flight at the start\n");
    FILE *o = std::fopen(argv[2], "wb");
    if (!o)
        return 1;
    std::fwrite(kicks.data(), 1, kicks.size(), o);
    std::fclose(o);
    std::printf("%zu bytes kicked\n", kicks.size());
    return 0;
}
