// buzz-native: native replacement for BUZZER.IRX ("USB Buzzer Driver", Relentless Software 2005).
//
// The IRX talks to the Buzz! buzzers through USBD (no USB host controller is emulated). This service answers its
// SIF RPC server (SID 0x52533030) directly, with two wired Buzz! sets (USB 054C:0002) on ports 0 and 1 (players 1-4
// and 5-8; PS2X_BUZZ_SETS=1 keeps only port 0) whose 40 buttons come from the host (g_buzzerButtons, set by the
// runtime: keyboard, script, control socket, Android pads, phones).
//
// Protocol, from the IRX (RPC dispatcher at 0x128c, jump table at 0x19a4; one 0x80-byte state per port, 2 ports):
//   1: status  -> [0]=2 ports, [1]=?, [2+p]=device present on port p, u32 [4]=?                       (0x153c)
//   2: info(p) -> [0]=0 ok / 1 no device (p >= 2 or port empty), [8]=u16 idVendor, [10]=u16 idProduct   (0x1580)
//   3: read    -> per port p (0x18 bytes at p*0x18): [0]=0, [1]=n (0..5 queued HID reports), then n words; an
//                 empty port gives a zeroed block (both blocks [0]=1 when no port at all)                   (0xb64)
//                 word = report[2] | report[3] << 8 | report[4] << 16 (20 button bits, 5 per controller:
//                 red, yellow, green, orange, blue; report[4] high nibble = 0xF)
//   4: leds(p, 4 bytes) -> [0]=0: send[0] = port (< 3, ignored when empty), send[1+c] = controller c lit (0x15e0)
//   5: ?       -> [0]=0
#include "module_factories.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sstream>

namespace ps2x::iop
{
    // Returns the 40 button bits (bit 5*c + b, c: player 0..7 = port c / 4, controller c % 4; b: 0 red, 1 yellow,
    // 2 green, 3 orange, 4 blue). Set by the host.
    uint64_t (*g_buzzerButtons)() = nullptr;
    // Last LED state written by the game (bit c = player c lit, c = 4 * port + controller), readable by the host (the
    // phone buzzers, ps2xRuntime/src/lib/phone/phone_server.cpp, light the screen of the matching phone).
    std::atomic<uint32_t> g_buzzerLeds{0};

    // Number of Buzz! sets plugged in (ports 0 and 1): PS2X_BUZZ_SETS, 2 by default (8 players), 1 = players 1-4 only.
    int buzzerSets()
    {
        static const int sets = [] {
            const char *env = std::getenv("PS2X_BUZZ_SETS");
            return (env && env[0] == '1') ? 1 : 2;
        }();
        return sets;
    }
}

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kBuzzerSid = 0x52533030u;

        class BuzzerService final : public IopService
        {
        public:
            explicit BuzzerService(IopHost &host) : m_host(host) {}

            [[nodiscard]] std::string_view name() const override { return "buzzer"; }
            [[nodiscard]] std::span<const uint32_t> sids() const override { return kSids; }
            [[nodiscard]] std::span<const std::string_view> moduleAliases() const override { return kModuleAliases; }
            [[nodiscard]] bool replacesPhysicalModule() const override { return true; }

            void reset() override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_lastReported[0] = m_lastReported[1] = ~0u;
                m_calls = 0;
            }

            [[nodiscard]] RpcResult handleRpc(const RpcRequest &request) override
            {
                RpcResult result;
                if (request.sid != kBuzzerSid)
                    return result;
                result.handled = true;
                result.resultAddress = request.receive.address;

                uint8_t send[8]{};
                if (request.send.address != 0u && request.send.size != 0u)
                    (void)m_host.readGuest(request.send.address, send, std::min<uint32_t>(request.send.size, sizeof(send)));

                std::array<uint8_t, 0x30> reply{};
                const int sets = buzzerSets();
                std::lock_guard<std::mutex> lock(m_mutex);
                ++m_calls;
                switch (request.function)
                {
                case 1:
                    reply[0] = 2u;
                    reply[2] = 1u;                         // port 0: a wired Buzz! set
                    reply[3] = sets > 1 ? 1u : 0u;         // port 1: the second set (players 5-8)
                    reply[4] = 1u;
                    break;
                case 2:
                    if (send[0] < static_cast<uint32_t>(sets))
                    {
                        reply[0] = 0u;
                        const uint16_t vid = 0x054Cu, pid = 0x0002u;
                        std::memcpy(&reply[8], &vid, 2);
                        std::memcpy(&reply[10], &pid, 2);
                    }
                    else
                        reply[0] = 1u;
                    break;
                case 3:
                {
                    const uint64_t all = g_buzzerButtons ? g_buzzerButtons() : 0u;
                    for (int p = 0; p < sets; ++p)
                    {
                        const uint32_t buttons = static_cast<uint32_t>(all >> (20 * p)) & 0xFFFFFu;
                        if (buttons == m_lastReported[p]) // the IRX queues a HID report only when the state changes
                            continue;
                        m_lastReported[p] = buttons;
                        const uint32_t word = (buttons & 0xFFFFu) | ((0xF0u | (buttons >> 16)) << 16);
                        reply[0x18 * p + 1] = 1u;
                        std::memcpy(&reply[0x18 * p + 4], &word, 4);
                    }
                    break;
                }
                case 4:
                    if (send[0] < static_cast<uint32_t>(sets))
                    {
                        const int shift = 4 * send[0];
                        uint32_t leds = 0;
                        for (int c = 0; c < 4; ++c)
                            leds |= (send[1 + c] ? 1u : 0u) << (shift + c);
                        uint32_t old = g_buzzerLeds.load(std::memory_order_relaxed);
                        while (!g_buzzerLeds.compare_exchange_weak(old, (old & ~(0xFu << shift)) | leds,
                                                                   std::memory_order_relaxed))
                        {
                        }
                    }
                    reply[0] = 0u;
                    break;
                default:
                    reply[0] = 0u;
                    break;
                }
                if (request.receive.address != 0u && request.receive.size != 0u)
                    (void)m_host.writeGuest(request.receive.address, reply.data(),
                                            std::min<uint32_t>(request.receive.size, static_cast<uint32_t>(reply.size())));
                if (m_calls == 1u)
                    m_host.log(LogLevel::Info, sets > 1 ? "[BUZZER:HLE] native Buzz! buzzers on USB ports 0 and 1 (054C:0002, 8 players)"
                                                        : "[BUZZER:HLE] native Buzz! buzzers on USB port 0 (054C:0002, 4 players)");
                return result;
            }

            void appendDebugMetrics(std::vector<DebugMetric> &metrics) const override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                metrics.push_back({"calls", m_calls, false});
                metrics.push_back({"buttons", m_lastReported[0] == ~0u ? 0u : m_lastReported[0], true});
                metrics.push_back({"buttons2", m_lastReported[1] == ~0u ? 0u : m_lastReported[1], true});
                metrics.push_back({"leds", g_buzzerLeds.load(std::memory_order_relaxed), true});
            }

        private:
            inline static constexpr std::array<uint32_t, 1> kSids{kBuzzerSid};
            inline static constexpr std::array<std::string_view, 1> kModuleAliases{"buzzer"};

            IopHost &m_host;
            mutable std::mutex m_mutex;
            uint32_t m_lastReported[2] = {~0u, ~0u};
            uint64_t m_calls = 0;
        };
    }

    std::unique_ptr<IopService> createBuzzerService(IopHost &host)
    {
        return std::make_unique<BuzzerService>(host);
    }
}
