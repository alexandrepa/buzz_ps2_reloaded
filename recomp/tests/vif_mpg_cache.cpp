// Identical MPG uploads preserve cached code; changed, clipped and truncated
// uploads must retain their actual byte/counter semantics.
#include "runtime/ps2_memory.h"
#include <cstdio>
#include <cstring>
#include <vector>

int main()
{
    PS2Memory memory; if (!memory.initialize()) return 1;
    bool valid = true;
    auto upload = [&](uint32_t address, uint64_t first, uint64_t second, unsigned bytes = 20) {
        std::vector<uint8_t> packet(20);
        const uint32_t command = 0x4a020000u | (address / 8u);
        std::memcpy(packet.data(), &command, 4);
        std::memcpy(packet.data() + 4, &first, 8);
        std::memcpy(packet.data() + 12, &second, 8);
        memory.processVIF1Data(packet.data(), bytes);
    };
    const uint64_t before = memory.getVU1CodeGeneration();
    upload(64, 0x12345678u, 0x87654321u);
    valid &= memory.getVU1CodeGeneration() == before + 1;
    upload(64, 0x12345678u, 0x87654321u);
    valid &= memory.getVU1CodeGeneration() == before + 1;
    upload(64, 0x12345678u, 0x87654322u);
    uint64_t observed = 0; std::memcpy(&observed, memory.getVU1Code() + 72, 8);
    valid &= memory.getVU1CodeGeneration() == before + 2 && observed == 0x87654322u;
    upload(64, 0x12345679u, 0x87654323u, 8);
    valid &= memory.getVU1CodeGeneration() == before + 2;
    const uint32_t end = PS2_VU1_CODE_SIZE - 8;
    upload(end, 0x11223344u, 0x55667788u);
    valid &= memory.getVU1CodeGeneration() == before + 3;
    upload(end, 0x11223344u, 0x55667789u);
    valid &= memory.getVU1CodeGeneration() == before + 4; // an upload past the end wraps to address 0
    std::memcpy(&observed, memory.getVU1Code(), 8);
    valid &= observed == 0x55667789u;
    std::memcpy(&observed, memory.getVU1Code() + end, 8);
    valid &= observed == 0x11223344u;
    std::printf("VIF MPG: identical/changed/truncated/clipped uploads: %s\n", valid ? "ok" : "FAILED");
    return valid ? 0 : 1;
}
