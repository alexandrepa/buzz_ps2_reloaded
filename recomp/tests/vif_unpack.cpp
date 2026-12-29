// VIF1 UNPACK: the per-format fast path (no mask, CL >= WL) against the general loop, on random VIF streams mixing
// STCYCL, STMOD, STROW, STCOL, STMASK and UNPACK of every format, masked or not, with and without TOPS and sign
// extension. ROW written back in difference mode carries over from one UNPACK to the next.
#include "runtime/ps2_memory.h"
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

extern bool g_buzzVifFastUnpack;

namespace
{
    uint32_t g_seed = 0x55386u;
    uint32_t next()
    {
        g_seed = g_seed * 1664525u + 1013904223u;
        return g_seed >> 3;
    }
    void put(std::vector<uint8_t> &stream, uint32_t word)
    {
        const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&word);
        stream.insert(stream.end(), bytes, bytes + 4);
    }
    std::vector<uint8_t> randomStream(uint64_t &fastCandidates)
    {
        std::vector<uint8_t> stream;
        for (int n = 0; n < 24; ++n)
        {
            const uint32_t cl = next() % 4u + 1u, wl = next() % 4u + 1u;
            if (next() % 3u == 0u)
                put(stream, (0x01u << 24) | cl | (wl << 8)); // STCYCL
            if (next() % 3u == 0u)
                put(stream, (0x05u << 24) | (next() % 4u)); // STMOD
            if (next() % 4u == 0u)
            {
                put(stream, 0x30u << 24); // STROW
                for (int i = 0; i < 4; ++i)
                    put(stream, next());
            }
            if (next() % 4u == 0u)
            {
                put(stream, 0x31u << 24); // STCOL
                for (int i = 0; i < 4; ++i)
                    put(stream, next());
            }
            if (next() % 4u == 0u)
            {
                put(stream, 0x20u << 24); // STMASK
                put(stream, next() * 2654435761u);
            }
            const uint32_t vn = next() % 4u, vl = next() % 3u;
            const bool masked = next() % 4u == 0u;
            const uint32_t num = next() % 40u + 1u;
            const uint32_t imm = (next() & 0x3FFu) | ((next() & 1u) << 14) | ((next() & 1u) << 15);
            put(stream, ((0x60u | (masked ? 0x10u : 0u) | (vn << 2) | vl) << 24) | (num << 16) | imm);
            const uint32_t bytes = ((vn + 1u) * (32u >> vl) / 8u) * num; // enough source for any CL/WL
            for (uint32_t i = 0; i < (bytes + 3u) / 4u; ++i)
                put(stream, next() * 2246822519u);
            fastCandidates += !masked;
        }
        return stream;
    }
}

int main()
{
    auto fast = std::make_unique<PS2Memory>();
    auto general = std::make_unique<PS2Memory>();
    if (!fast->initialize() || !general->initialize())
        return 1;
    uint64_t streams = 0, candidates = 0;
    for (int round = 0; round < 3000; ++round)
    {
        std::vector<uint8_t> initial(PS2_VU1_DATA_SIZE);
        for (auto &byte : initial)
            byte = static_cast<uint8_t>(next());
        std::memcpy(fast->getVU1Data(), initial.data(), initial.size());
        std::memcpy(general->getVU1Data(), initial.data(), initial.size());
        const std::vector<uint8_t> stream = randomStream(candidates);
        g_buzzVifFastUnpack = true;
        fast->processVIF1Data(stream.data(), static_cast<uint32_t>(stream.size()));
        g_buzzVifFastUnpack = false;
        general->processVIF1Data(stream.data(), static_cast<uint32_t>(stream.size()));
        ++streams;
        if (std::memcmp(fast->getVU1Data(), general->getVU1Data(), PS2_VU1_DATA_SIZE) != 0)
        {
            std::fprintf(stderr, "VIF UNPACK: VU1 data differs after stream %d\n", round);
            return 1;
        }
    }
    std::printf("VIF UNPACK fast path: %llu random streams (%llu unmasked UNPACKs) identical to the general loop\n",
                (unsigned long long)streams, (unsigned long long)candidates);
    return 0;
}
