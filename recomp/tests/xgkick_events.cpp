// Compare event-driven PATH1 against the retained cycle-by-cycle implementation.
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#define private public
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"
#undef private
#include "runtime/gs/gs_frontend.h"
#include "../ext/PS2Recomp/ps2xRuntime/src/lib/vu/ps2_vu1_jit.h"
#include <cstdio>
#include <cstring>

namespace
{
    struct Packet
    {
        uint64_t cycle;
        std::vector<uint8_t> bytes;
        bool operator==(const Packet &) const = default;
    };
    struct Result
    {
        std::vector<Packet> packets;
        std::vector<uint8_t> data;
        uint64_t cycle;
        bool stopped;
        bool operator==(const Result &) const = default;
    };
    struct Fixture
    {
        PS2Memory memory;
        GS gs;
        VU1Interpreter vu;
        std::vector<Packet> packets;
        Fixture(bool events)
        {
            if (!memory.initialize()) std::abort();
            gs.init(memory.getGSVRAM(), PS2_GS_VRAM_SIZE);
            vu.m_reference = false;
            vu.m_xgkickEvents = events;
            vu.m_activeVuData = memory.getVU1Data();
            vu.m_activeVuDataSize = PS2_VU1_DATA_SIZE;
            vu.m_activeMemory = &memory;
            vu.m_activeGs = &gs;
            memory.setGifPacketCallback([&](const uint8_t *p, uint32_t n) {
                packets.push_back({vu.m_state.cycles, {p, p + n}});
            });
            for (unsigned i = 0; i < PS2_VU1_DATA_SIZE; ++i)
                memory.getVU1Data()[i] = static_cast<uint8_t>(i * 37u + 11u);
        }
        void put(uint32_t offset, const void *bytes, uint32_t size)
        {
            const auto *src = static_cast<const uint8_t *>(bytes);
            for (unsigned i = 0; i < size; ++i)
                memory.getVU1Data()[(offset + i) % PS2_VU1_DATA_SIZE] = src[i];
        }
        void tag(uint32_t offset, unsigned loops, unsigned format, unsigned nreg, bool eop)
        {
            const uint64_t words[] = {uint64_t(loops) | (uint64_t(eop) << 15) |
                (uint64_t(format) << 58) | (uint64_t(nreg) << 60), 0xeeeeeeeeeeeeeeeeull};
            put(offset, words, 16);
        }
        void store(uint32_t offset, uint32_t value, bool queued)
        {
            const uint32_t words[] = {value, value, value, value};
            if (queued)
                vu.queueStore(offset, words, 0xf);
            else
            {
                // Compiled stores become visible to PATH1 on the next tick.
                put(offset, words, 16);
            }
        }
        Result result()
        {
            return {packets, {memory.getVU1Data(), memory.getVU1Data() + PS2_VU1_DATA_SIZE},
                vu.m_cycle, vu.m_stopRequested};
        }
    };
    unsigned checked = 0;
    bool check(const char *name, const std::function<void(Fixture &)> &scenario)
    {
        auto old = std::make_unique<Fixture>(false);
        auto next = std::make_unique<Fixture>(true);
        scenario(*old);
        scenario(*next);
        ++checked;
        const bool ok = old->result() == next->result();
        if (!ok)
            std::fprintf(stderr, "FAILED %s: packets %zu/%zu cycles %llu/%llu\n", name,
                old->packets.size(), next->packets.size(),
                static_cast<unsigned long long>(old->vu.m_cycle),
                static_cast<unsigned long long>(next->vu.m_cycle));
        return ok;
    }
}

int main()
{
    bool ok = true;
    // Payload sizes differ for PACKED, REGLIST (odd counts), IMAGE and IMAGE2.
    for (unsigned format = 0; format < 4; ++format)
        for (unsigned loops : {0u, 1u, 3u, 17u})
            for (unsigned nreg : {0u, 1u, 3u})
                for (unsigned source : {0u, PS2_VU1_DATA_SIZE - 16u})
                    ok &= check("formats/wrap/drain", [=](Fixture &f) {
                        f.tag(source, loops, format, nreg, true);
                        f.vu.startXgkick(source / 16u);
                        f.vu.advanceTo(2);
                        f.vu.flushPipelines();
                        const unsigned regs = nreg ? nreg : 16u;
                        const unsigned payload = format == 0 ? loops * regs :
                            format == 1 ? (loops * regs + 1u) / 2u : loops;
                        if (f.packets.size() != 1 || f.packets[0].bytes.size() != (payload + 1u) * 16u ||
                            f.packets[0].cycle != (payload + 1u) * 2u - 1u)
                        {
                            std::fprintf(stderr, "wrong independent packet length/completion cycle\n");
                            std::abort();
                        }
                    });

    for (bool queued : {false, true})
        for (unsigned when = 1; when < 40; ++when)
            for (unsigned address : {16u, 32u, 240u})
                ok &= check("overwrite payload before/after its read", [=](Fixture &f) {
                    f.tag(0, 20, 2, 0, true);
                    f.vu.startXgkick(0);
                    f.vu.advanceTo(when);
                    f.store(address, 0x12340000u + when, queued);
                    f.vu.flushPipelines();
                });

    for (unsigned when : {1u, 2u, 32u, 33u, 34u, 35u, 36u})
        ok &= check("rewrite unread/already-read next GIF tag", [=](Fixture &f) {
            f.tag(0, 16, 2, 0, false);
            f.tag(272, 1, 3, 0, true);
            f.vu.startXgkick(0);
            f.vu.advanceTo(when);
            f.tag(272, 3, 2, 0, true);
            f.vu.flushPipelines();
        });

    ok &= check("empty tags/odd credits/second kick", [](Fixture &f) {
        f.tag(0, 0, 0, 0, false);
        f.tag(16, 0, 1, 3, false);
        f.tag(32, 0, 3, 0, true);
        f.vu.startXgkick(0);
        f.vu.advanceTo(2);
        f.vu.flushPipelines();
        f.tag(64, 3, 2, 0, true);
        f.vu.startXgkick(4);
        f.vu.flushPipelines();
    });

    ok &= check("64 KiB packet, repeated memory wrap", [](Fixture &f) {
        f.tag(0, 4095, 2, 0, true);
        f.vu.startXgkick(0);
        f.vu.flushPipelines();
    });
    ok &= check("oversized tag reports same error cycle", [](Fixture &f) {
        f.tag(0, 4096, 2, 0, true);
        f.vu.startXgkick(0);
        f.vu.flushPipelines();
    });
    ok &= check("unterminated full buffer reports same error cycle", [](Fixture &f) {
        f.tag(0, 4095, 2, 0, false);
        f.vu.startXgkick(0);
        f.vu.flushPipelines();
    });

    ok &= check("execute/resume hand-back before external writes", [](Fixture &f) {
        auto *code = f.memory.getVU1Code();
        for (unsigned pc = 0; pc < 256; pc += 8)
        {
            const uint32_t pair[] = {pc == 0 ? 0x80000efcu : 0u,
                0x000002ffu | (pc == 128 ? 0x40000000u : 0u)};
            std::memcpy(code + pc, pair, 8);
        }
        f.memory.markVU1CodeModified();
        f.tag(0, 4, 2, 0, true);
        f.vu.state().vi[1] = 0;
        f.vu.execute(code, PS2_VU1_CODE_SIZE, f.memory.getVU1Data(), PS2_VU1_DATA_SIZE,
            f.gs, &f.memory, 0, 0, 0, 4);
        // The qword read at cycle 3 must already have been captured; qword 2
        // is read at cycle 5 and must see this external write.
        const uint32_t changed[8] = {0x11223344u, 1, 2, 3, 0x55667788u, 4, 5, 6};
        f.put(16, changed, sizeof(changed));
        f.vu.resume(code, PS2_VU1_CODE_SIZE, f.memory.getVU1Data(), PS2_VU1_DATA_SIZE,
            f.gs, &f.memory, 0, 0, 100);
    });

    // advanceTo is also used for register waits without PATH1, including VU0.
    for (bool vu0 : {false, true})
        ok &= check("idle register writebacks without XGKICK (VU0/VU1)", [=](Fixture &f) {
            f.vu.m_unit = vu0 ? VU1Interpreter::Unit::VU0 : VU1Interpreter::Unit::VU1;
            const float values[] = {1, 2, 3, 4};
            const uint32_t words[] = {11, 22, 33, 44};
            f.vu.queueVfWrite(2, 0xf, values, 4);
            f.vu.queueViWrite(3, 321, 1);
            f.vu.queueAccWrite(0xf, values, 1);
            f.vu.queueQ(2, 7, 0);
            f.vu.queueP(3, 54);
            f.vu.queueStore(256, words, 0xf);
            f.vu.advanceTo(53);
            if (f.vu.state().q != 2 || f.vu.state().p != 0 || f.vu.state().vi[3] != 321 ||
                std::memcmp(f.vu.state().vf[2], values, sizeof(values)) != 0 ||
                std::memcmp(f.vu.state().acc, values, sizeof(values)) != 0 ||
                std::memcmp(f.memory.getVU1Data() + 256, words, sizeof(words)) != 0)
                std::abort();
            f.vu.advanceTo(54);
            if (f.vu.state().p != 3 || f.vu.state().cycles != 54)
                std::abort();
        });

    // Exercise compiled-block ticks and resource wait; normalize legacy's
    // stale callback clock, since its ticks intentionally keep time in locals.
    ok &= check("compiled ticks/stores/XGKICK resource wait", [](Fixture &f) {
        f.tag(0, 20, 2, 0, true);
        f.tag(512, 1, 2, 0, true);
        f.vu.startXgkick(0);
        int64_t offset = 0;
        for (int64_t next : {1, 3, 5, 12, 17})
        {
            Vu1Jit::ticks(f.vu, next, next - offset);
            offset = next;
        }
        f.vu.m_cycle = f.vu.m_state.cycles = offset;
        f.store(240, 0xabcdef01u, false);
        Vu1Jit::waitXgkick(f.vu, 0, offset);
        f.vu.m_cycle = f.vu.m_state.cycles = offset;
        f.vu.startXgkick(32);
        f.vu.flushPipelines();
        for (auto &packet : f.packets) packet.cycle = 0;
    });
    std::printf("XGKICK events: %u comparisons against per-cycle PATH1: %s\n", checked, ok ? "ok" : "FAILED");
    return ok ? 0 : 1;
}
