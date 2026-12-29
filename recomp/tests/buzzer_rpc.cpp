// native BUZZER.IRX (ps2xIOP/src/modules/buzzer.cpp), RPC replies for one and two Buzz! sets
// (players 1-4 on port 0, 5-8 on port 1): status, info, read (one HID report per changed port), lights per port.
#include "module_factories.h"

#include <atomic>
#include <cstdio>
#include <initializer_list>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace ps2x::iop
{
    extern uint64_t (*g_buzzerButtons)();
    extern std::atomic<uint32_t> g_buzzerLeds;
}
using namespace ps2x::iop;
using ps2x::iop::detail::IopService;

namespace
{
    std::vector<uint8_t> g_ram(0x1000);
    uint64_t g_buttons = 0;
    int g_fail = 0;

    struct FakeHost final : IopHost
    {
        bool readGuest(uint32_t a, void *d, size_t n) const override { std::memcpy(d, &g_ram[a], n); return true; }
        bool writeGuest(uint32_t a, const void *s, size_t n) override { std::memcpy(&g_ram[a], s, n); return true; }
        bool zeroGuest(uint32_t a, size_t n) override { std::memset(&g_ram[a], 0, n); return true; }
        bool normalizeGuestAddress(uint32_t a, uint32_t &o) const override { o = a; return true; }
        uint32_t allocateIopHandle(IopHandleKind) override { return 1; }
        uint32_t allocateGuest(uint32_t, uint32_t) override { return 0; }
        void freeGuest(uint32_t) override {}
        void audioCommand(uint32_t, uint32_t, GuestBuffer, GuestBuffer) override {}
        std::string hostPath(HostPathKind) const override { return {}; }
        std::string translateGuestPath(std::string_view) const override { return {}; }
        uint64_t openHostFile(std::string_view) override { return 0; }
        bool hostFileSize(uint64_t, uint64_t &) const override { return false; }
        bool readHostFile(uint64_t, uint64_t, void *, size_t, size_t &) override { return false; }
        void closeHostFile(uint64_t) override {}
        int32_t memoryCard(const MemoryCardRequest &) override { return -1; }
        bool hasGuestFunction(uint32_t) const override { return false; }
        bool invokeGuestFunction(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *) override { return false; }
        void log(LogLevel, std::string_view) override {}
    };

    // send at 0x100 (8 bytes), reply at 0x200 (0x30 bytes)
    const uint8_t *rpc(IopService &s, uint32_t fn, std::initializer_list<uint8_t> send = {})
    {
        std::memset(&g_ram[0x100], 0, 0x200);
        size_t i = 0;
        for (uint8_t b : send)
            g_ram[0x100 + i++] = b;
        RpcRequest r;
        r.sid = 0x52533030u;
        r.function = fn;
        r.send = {0x100, 8};
        r.receive = {0x200, 0x30};
        (void)s.handleRpc(r);
        return &g_ram[0x200];
    }

    void expect(bool ok, const char *what)
    {
        if (!ok)
        {
            std::printf("FAIL %s\n", what);
            ++g_fail;
        }
    }
    uint32_t word(const uint8_t *p) { uint32_t w; std::memcpy(&w, p, 4); return w; }
}

int main(int argc, char **argv)
{
    const int sets = argc > 1 ? std::atoi(argv[1]) : 2;
    g_buzzerButtons = [] { return g_buttons; };
    FakeHost host;
    auto svc = detail::createBuzzerService(host);
    svc->reset();
    const uint8_t *r = rpc(*svc, 1);
    expect(r[0] == 2 && r[2] == 1 && r[3] == (sets > 1 ? 1 : 0), "status: ports present");
    r = rpc(*svc, 2, {0});
    expect(r[0] == 0 && r[8] == 0x4C && r[9] == 0x05 && r[10] == 0x02, "info port 0");
    r = rpc(*svc, 2, {1});
    expect(sets > 1 ? (r[0] == 0 && r[10] == 0x02) : r[0] == 1, "info port 1");
    r = rpc(*svc, 2, {2});
    expect(r[0] == 1, "info port 2: no device");
    // first read: one report per present port (initial state), then nothing until a change
    r = rpc(*svc, 3);
    expect(r[1] == 1 && word(r + 4) == 0xF00000u, "read: initial report port 0");
    expect(r[0x19] == (sets > 1 ? 1 : 0), "read: initial report port 1");
    r = rpc(*svc, 3);
    expect(r[1] == 0 && r[0x19] == 0, "read: no change, no report");
    // player 6 red (bit 25) and player 2 blue (bit 9)
    g_buttons = (uint64_t{1} << 25) | (uint64_t{1} << 9);
    r = rpc(*svc, 3);
    expect(r[1] == 1 && word(r + 4) == (0xF00000u | (1u << 9)), "read: p2.blue on port 0");
    if (sets > 1)
        expect(r[0x19] == 1 && word(r + 0x1c) == (0xF00000u | (1u << 5)), "read: p6.red on port 1, controller 1");
    else
        expect(r[0x19] == 0, "read: p6 ignored with one set");
    // player 8 blue = bit 39: port 1 controller 3 blue = report bit 19 (report[4] low nibble)
    g_buttons = uint64_t{1} << 39;
    r = rpc(*svc, 3);
    if (sets > 1)
        expect(r[0x19] == 1 && word(r + 0x1c) == (0xF00000u | (1u << 19)), "read: p8.blue on port 1");
    // lights: port 0 controller 1, port 1 controller 2 -> players 2 and 7
    g_buzzerLeds = 0;
    rpc(*svc, 4, {0, 0, 1, 0, 0});
    rpc(*svc, 4, {1, 0, 0, 1, 0});
    expect(g_buzzerLeds.load() == (sets > 1 ? 0x42u : 0x02u), "leds per port");
    rpc(*svc, 4, {0, 0, 0, 0, 0});
    expect(g_buzzerLeds.load() == (sets > 1 ? 0x40u : 0x00u), "leds: port 0 off keeps port 1");
    std::printf("buzzer_rpc (%d set%s): %s\n", sets, sets > 1 ? "s" : "", g_fail ? "FAIL" : "OK");
    return g_fail ? 1 : 0;
}
