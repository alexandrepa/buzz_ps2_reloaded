// buzz-native: the players' phones as Buzz! buzzers (docs/BUZZERS_TELEPHONE.md).
// - A small HTTP + WebSocket server on the local network (PS2X_PHONE_PORT, default 8282; PS2X_PHONE_BUZZ=0 turns it
//   off), on its own thread: GET / serves the page (phone_page.html.inc, or PS2X_PHONE_DIR/index.html), GET /ws opens
//   the WebSocket. Text protocol, described at the top of the page's script.
// - The buttons go to the game through buzz::phoneButtons() (ps2_pad.cpp ORs it with the keyboard, the script, the
//   Android remote and the control socket), with a minimum press of kMinPressMs so a short tap reaches the poll.
// - The lights the game writes to the buzzers (ps2x::iop::g_buzzerLeds, buzzer.cpp) go back to the phones.
// - The QR code of http://<LAN address>:<port>/ is drawn over the presented frame (buzz::phoneOverlay, called by
//   buzz_present::present in ps2_runtime.cpp), never into the GS image: at start while no phone has joined, and on F9
//   (Android: Menu, Info or Select).
#include "phone_core.h"
#include "raylib.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32) && !defined(PLATFORM_VITA)
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>
#define PS2X_PHONE_SERVER 1
#endif

namespace ps2x::iop
{
    extern std::atomic<uint32_t> g_buzzerLeds; // buzzer.cpp: bit c = player c lit (c = 4 * port + controller)
    int buzzerSets();                          // buzzer.cpp: 1 or 2 Buzz! sets (PS2X_BUZZ_SETS, 2 by default)
}

namespace
{
    constexpr int kSlots = 8; // players 1-8 (5-8 only with the second set, PS2X_BUZZ_SETS=2, the default)
    constexpr int64_t kMinPressMs = 120;   // a tap shorter than this is held until then (the game polls once a frame)
    constexpr int64_t kReserveMs = 60000;  // a buzzer stays its phone's this long after the socket drops
    constexpr int64_t kIdleCloseMs = 8000; // no frame for this long (pings every 2 s): the socket is dead
    constexpr int64_t kPingMs = 2000;

    const char kPage[] =
#include "phone_page.html.inc"
        ;

    int64_t nowNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    int activeSlots() { return std::min(kSlots, 4 * ps2x::iop::buzzerSets()); }

    // ---- buttons, shared with the game (any thread) ----
    std::atomic<uint64_t> g_held{0};
    std::atomic<int64_t> g_pressedAt[5 * kSlots]; // ns of the last press received, 0 never

    // ---- overlay snapshot (server thread -> window thread) ----
    struct SlotView
    {
        bool connected = false, reserved = false;
        std::string ip;
        double rttMs = -1.0;
    };
    struct View
    {
        bool bound = false;
        std::string url;
        std::vector<std::string> others; // other plausible LAN addresses
        SlotView slots[kSlots];
        int everJoined = 0;
        int64_t lastJoinNs = 0;
    };
    std::mutex g_viewMutex;
    View g_view;
    std::atomic<int> g_toggleRequests{0};
    std::atomic<bool> g_enabled{false};

    struct LatencyStats
    {
        std::mutex m;
        uint64_t lastBits = 0;
        uint64_t count = 0;
        double sumMs = 0, maxMs = 0;
    } g_latency;

    const char *kColour[5] = {"red", "yellow", "green", "orange", "blue"};

#if PS2X_PHONE_SERVER
    // LAN addresses, best first (quizzy's interface_picker.gd: by interface name, wireless first; never loopback,
    // containers, hypervisors, tunnels, link-local or carrier-grade NAT)
    std::vector<std::string> lanAddresses()
    {
        static const char *kVirtual[] = {"lo", "docker", "br-", "veth", "virbr", "vmnet", "vboxnet", "tun", "tap", "wg",
                                         "utun", "ppp", "tailscale", "zt", "cloudflarewarp", "rmnet", "dummy", "p2p"};
        std::vector<std::string> wireless, wired, other;
        ifaddrs *list = nullptr;
        if (getifaddrs(&list) != 0)
            return {};
        for (ifaddrs *i = list; i; i = i->ifa_next)
        {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK))
                continue;
            std::string name(i->ifa_name ? i->ifa_name : "");
            std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
            bool skip = false;
            for (const char *v : kVirtual)
                skip |= name.rfind(v, 0) == 0;
            if (skip)
                continue;
            const uint32_t a = ntohl(reinterpret_cast<sockaddr_in *>(i->ifa_addr)->sin_addr.s_addr);
            if ((a >> 24) == 127 || (a >> 16) == 0xA9FE || (a >> 22) == (100u << 2 | 1u)) // 127/8, 169.254/16, 100.64/10
                continue;
            char text[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in *>(i->ifa_addr)->sin_addr, text, sizeof(text));
            if (name.rfind("wl", 0) == 0 || name.find("wifi") != std::string::npos || name.find("wlan") != std::string::npos)
                wireless.push_back(text);
            else if (name.rfind("en", 0) == 0 || name.rfind("eth", 0) == 0)
                wired.push_back(text);
            else
                other.push_back(text);
        }
        freeifaddrs(list);
        wireless.insert(wireless.end(), wired.begin(), wired.end());
        wireless.insert(wireless.end(), other.begin(), other.end());
        return wireless;
    }

    struct Conn
    {
        uint64_t id = 0;
        int fd = -1;
        bool ws = false, closing = false;
        std::string in, out, ip, token;
        int slot = -1;            // 0..3 when this socket holds a buzzer
        int64_t lastRxNs = 0, lastPingNs = 0;
        std::vector<double> rtt;  // last samples, ms
        uint32_t sentState = ~0u;
    };
    struct Slot
    {
        std::string token;        // empty: free
        uint64_t conn = 0;        // 0: no live socket
        int64_t lastSeenNs = 0;
    };

    class Server
    {
    public:
        explicit Server(int listenFd, int port) : m_listen(listenFd), m_port(port) {}

        void run()
        {
            pthread_setname_np(pthread_self(), "PhoneBuzz");
            uint32_t lastLeds = ~0u;
            for (;;)
            {
                std::vector<pollfd> fds;
                fds.push_back({m_listen, POLLIN, 0});
                for (const Conn &c : m_conns)
                    fds.push_back({c.fd, static_cast<short>(POLLIN | (c.out.empty() ? 0 : POLLOUT)), 0});
                ::poll(fds.data(), fds.size(), 15); // also the period of the lights' check
                const int64_t now = nowNs();
                if (fds[0].revents & POLLIN)
                    acceptOne(now);
                for (size_t i = 1; i < fds.size() && i - 1 < m_conns.size(); ++i)
                {
                    Conn &c = m_conns[i - 1];
                    if (c.fd != fds[i].fd)
                        continue;
                    if (fds[i].revents & (POLLIN | POLLHUP | POLLERR))
                        readFrom(c, now);
                    if (!c.out.empty() && !c.closing)
                        flush(c);
                }
                const uint32_t leds = ps2x::iop::g_buzzerLeds.load(std::memory_order_relaxed);
                const bool ledsChanged = leds != lastLeds;
                lastLeds = leds;
                for (Conn &c : m_conns)
                {
                    if (c.ws && !c.closing)
                    {
                        if (now - c.lastRxNs > kIdleCloseMs * 1000000)
                        {
                            std::fprintf(stderr, "[phone] %s silencieux depuis %lld ms : fermé\n", c.ip.c_str(),
                                         static_cast<long long>((now - c.lastRxNs) / 1000000));
                            c.closing = true;
                        }
                        else if (now - c.lastPingNs > kPingMs * 1000000)
                        {
                            c.lastPingNs = now;
                            sendText(c, "ping " + std::to_string(now));
                        }
                    }
                }
                if (ledsChanged || m_dirty)
                    broadcastState(leds);
                expireSlots(now);
                reap(now);
                if (m_viewDirty)
                    publishView();
            }
        }

    private:
        void acceptOne(int64_t now)
        {
            sockaddr_in peer{};
            socklen_t len = sizeof(peer);
            const int fd = ::accept(m_listen, reinterpret_cast<sockaddr *>(&peer), &len);
            if (fd < 0)
                return;
            if (m_conns.size() >= 32)
            {
                ::close(fd);
                return;
            }
            ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
            const int one = 1;
            ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)); // a press is a few bytes: no Nagle delay
            Conn c;
            c.id = ++m_nextId;
            c.fd = fd;
            c.lastRxNs = now;
            char text[INET_ADDRSTRLEN] = "?";
            inet_ntop(AF_INET, &peer.sin_addr, text, sizeof(text));
            c.ip = text;
            m_conns.push_back(std::move(c));
        }

        void readFrom(Conn &c, int64_t now)
        {
            char buf[4096];
            for (;;)
            {
                const ssize_t n = ::recv(c.fd, buf, sizeof(buf), 0);
                if (n > 0)
                {
                    c.in.append(buf, static_cast<size_t>(n));
                    if (n < static_cast<ssize_t>(sizeof(buf)))
                        break;
                    continue;
                }
                if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                    c.closing = true;
                break;
            }
            if (c.in.size() > 65536)
                c.closing = true;
            if (!c.ws)
                handleHttp(c);
            else
            {
                buzz_phone::WsFrame f;
                int r;
                while (!c.closing && (r = buzz_phone::wsParse(c.in, f)) != 0)
                {
                    if (r < 0)
                    {
                        c.closing = true;
                        break;
                    }
                    c.lastRxNs = now;
                    if (f.opcode == 8)
                    {
                        c.out += buzz_phone::wsFrame(8, "");
                        flush(c);
                        c.closing = true;
                    }
                    else if (f.opcode == 9)
                        c.out += buzz_phone::wsFrame(10, f.payload);
                    else if (f.opcode == 1)
                        handleMessage(c, f.payload, now);
                }
            }
        }

        static std::string header(const std::string &req, const char *name)
        {
            const size_t n = std::strlen(name);
            size_t pos = 0;
            while ((pos = req.find("\r\n", pos)) != std::string::npos)
            {
                pos += 2;
                if (req.size() >= pos + n + 1 && strncasecmp(req.c_str() + pos, name, n) == 0 && req[pos + n] == ':')
                {
                    size_t b = pos + n + 1, e = req.find("\r\n", b);
                    while (b < e && req[b] == ' ')
                        ++b;
                    return req.substr(b, e - b);
                }
            }
            return {};
        }

        void handleHttp(Conn &c)
        {
            const size_t end = c.in.find("\r\n\r\n");
            if (end == std::string::npos)
                return;
            const std::string req = c.in.substr(0, end + 2);
            c.in.erase(0, end + 4);
            std::istringstream line(req);
            std::string method, path;
            line >> method >> path;
            const std::string key = header(req, "Sec-WebSocket-Key");
            if (path.rfind("/ws", 0) == 0 && !key.empty())
            {
                c.out += "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Accept: " + buzz_phone::wsAccept(key) + "\r\n\r\n";
                c.ws = true;
                flush(c);
                return;
            }
            std::string status = "200 OK", type = "text/html; charset=utf-8", body;
            const std::string base = path.substr(0, path.find('?'));
            if (method != "GET" && method != "HEAD")
                status = "405 Method Not Allowed", body = "";
            else if (base == "/" || base == "/index.html")
            {
                body = kPage;
                if (const char *dir = std::getenv("PS2X_PHONE_DIR"))
                {
                    std::ifstream f(std::string(dir) + "/index.html", std::ios::binary);
                    if (f)
                        body.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
                }
            }
            else if (base == "/favicon.ico")
                status = "204 No Content";
            else
                status = "404 Not Found", type = "text/plain", body = "404\n";
            c.out += "HTTP/1.1 " + status + "\r\nContent-Type: " + type + "\r\nContent-Length: " + std::to_string(body.size()) +
                     "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
            if (method != "HEAD")
                c.out += body;
            flush(c);
            c.closing = true; // reaped once the reply is out
        }

        void flush(Conn &c)
        {
            while (!c.out.empty())
            {
                const ssize_t n = ::send(c.fd, c.out.data(), c.out.size(), MSG_NOSIGNAL);
                if (n > 0)
                {
                    c.out.erase(0, static_cast<size_t>(n));
                    continue;
                }
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
                    return;
                c.out.clear();
                c.closing = true;
                return;
            }
        }

        void sendText(Conn &c, const std::string &text)
        {
            c.out += buzz_phone::wsFrame(1, text);
            flush(c);
        }

        Conn *connById(uint64_t id)
        {
            for (Conn &c : m_conns)
                if (c.id == id && !c.closing)
                    return &c;
            return nullptr;
        }

        void releaseSlotButtons(int slot)
        {
            g_held.fetch_and(~(uint64_t{0x1F} << (5 * slot)), std::memory_order_relaxed);
        }

        void detach(Conn &c, int64_t now, bool forget)
        {
            if (c.slot < 0)
                return;
            Slot &s = m_slots[c.slot];
            releaseSlotButtons(c.slot);
            if (s.conn == c.id)
            {
                s.conn = 0;
                s.lastSeenNs = now;
                if (forget)
                    s.token.clear();
            }
            std::fprintf(stderr, "[phone] p%d %s %s\n", c.slot + 1, c.ip.c_str(), forget ? "libéré" : "déconnecté (réservé 60 s)");
            c.slot = -1;
            m_dirty = m_viewDirty = true;
        }

        void attach(Conn &c, int slot, int64_t now)
        {
            Slot &s = m_slots[slot];
            if (s.conn && s.conn != c.id)
                if (Conn *old = connById(s.conn)) // the same phone again (an iOS socket that never noticed it died)
                {
                    old->slot = -1;
                    old->closing = true;
                }
            if (c.slot >= 0 && c.slot != slot)
                detach(c, now, true);
            s.token = c.token;
            s.conn = c.id;
            s.lastSeenNs = now;
            c.slot = slot;
            std::lock_guard<std::mutex> lock(g_viewMutex);
            ++g_view.everJoined;
            g_view.lastJoinNs = now;
            std::fprintf(stderr, "[phone] p%d %s connecté\n", slot + 1, c.ip.c_str());
            m_dirty = m_viewDirty = true;
        }

        bool slotFree(int slot, const Conn &c, int64_t now) const
        {
            const Slot &s = m_slots[slot];
            return s.token.empty() || s.token == c.token || (s.conn == 0 && now - s.lastSeenNs > kReserveMs * 1000000);
        }

        void handleMessage(Conn &c, const std::string &text, int64_t now)
        {
            std::istringstream in(text);
            std::string cmd, arg;
            in >> cmd >> arg;
            if (cmd == "d" || cmd == "u")
            {
                const int b = std::atoi(arg.c_str());
                if (c.slot < 0 || b < 0 || b > 4 || arg.empty())
                    return;
                const int bit = 5 * c.slot + b;
                if (cmd == "d")
                {
                    g_pressedAt[bit].store(now, std::memory_order_relaxed);
                    g_held.fetch_or(uint64_t{1} << bit, std::memory_order_relaxed);
                }
                else
                    g_held.fetch_and(~(uint64_t{1} << bit), std::memory_order_relaxed);
            }
            else if (cmd == "pong")
            {
                const int64_t sent = std::atoll(arg.c_str());
                if (sent > 0 && sent <= now)
                {
                    c.rtt.push_back((now - sent) / 1e6);
                    if (c.rtt.size() > 15)
                        c.rtt.erase(c.rtt.begin());
                    if (c.slot >= 0)
                        m_viewDirty = true;
                    if (++m_pongs % 30 == 0 && c.slot >= 0) // about once a minute per phone
                        std::fprintf(stderr, "[phone] p%d %s aller-retour médian %.1f ms\n", c.slot + 1, c.ip.c_str(), median(c.rtt));
                }
            }
            else if (cmd == "ping")
                sendText(c, "pong " + arg);
            else if (cmd == "hello" && !arg.empty() && arg.size() <= 64)
            {
                c.token = arg;
                for (int s = 0; s < activeSlots(); ++s)
                    if (m_slots[s].token == c.token && slotFree(s, c, now))
                    {
                        attach(c, s, now);
                        break;
                    }
                m_dirty = true;
                c.sentState = ~0u;
            }
            else if (cmd == "join" && !c.token.empty())
            {
                const int s = std::atoi(arg.c_str()) - 1;
                if (s >= 0 && s < activeSlots() && slotFree(s, c, now))
                    attach(c, s, now);
                m_dirty = true;
                c.sentState = ~0u;
            }
            else if (cmd == "leave")
                detach(c, now, true);
        }

        static double median(std::vector<double> v)
        {
            if (v.empty())
                return -1.0;
            std::sort(v.begin(), v.end());
            return v[v.size() / 2];
        }

        uint32_t takenMask(int64_t now) const
        {
            uint32_t m = 0;
            for (int s = 0; s < kSlots; ++s)
                if (!m_slots[s].token.empty() && (m_slots[s].conn || now - m_slots[s].lastSeenNs <= kReserveMs * 1000000))
                    m |= 1u << s;
            return m;
        }

        void broadcastState(uint32_t leds)
        {
            m_dirty = false;
            const uint32_t taken = takenMask(nowNs());
            for (Conn &c : m_conns)
            {
                if (!c.ws || c.closing || c.token.empty())
                    continue;
                const uint32_t lit = c.slot >= 0 ? (leds >> c.slot) & 1u : 0u;
                const uint32_t key = taken | (uint32_t(c.slot + 1) << 8) | (lit << 12);
                if (key == c.sentState)
                    continue;
                c.sentState = key;
                sendText(c, "state " + std::to_string(taken) + " " + std::to_string(c.slot + 1) + " " + std::to_string(lit) +
                                " " + std::to_string(activeSlots()));
            }
        }

        void expireSlots(int64_t now)
        {
            for (Slot &s : m_slots)
                if (!s.token.empty() && s.conn == 0 && now - s.lastSeenNs > kReserveMs * 1000000)
                {
                    s.token.clear();
                    m_dirty = m_viewDirty = true;
                }
        }

        void reap(int64_t now)
        {
            for (size_t i = 0; i < m_conns.size();)
            {
                Conn &c = m_conns[i];
                if (c.closing && (c.out.empty() || !c.ws))
                {
                    detach(c, now, false);
                    ::close(c.fd);
                    m_conns.erase(m_conns.begin() + static_cast<long>(i));
                    m_dirty = true;
                }
                else if (!c.ws && now - c.lastRxNs > 10000000000LL) // an HTTP request never finished
                    c.closing = true, ++i;
                else
                    ++i;
            }
        }

        void publishView()
        {
            m_viewDirty = false;
            const int64_t now = nowNs();
            std::lock_guard<std::mutex> lock(g_viewMutex);
            for (int s = 0; s < kSlots; ++s)
            {
                SlotView v;
                if (const Conn *c = m_slots[s].conn ? connById(m_slots[s].conn) : nullptr)
                {
                    v.connected = true;
                    v.ip = c->ip;
                    v.rttMs = median(c->rtt);
                }
                else
                    v.reserved = !m_slots[s].token.empty() && now - m_slots[s].lastSeenNs <= kReserveMs * 1000000;
                g_view.slots[s] = v;
            }
        }

        int m_listen;
        int m_port;
        std::vector<Conn> m_conns;
        Slot m_slots[kSlots];
        uint64_t m_nextId = 0, m_pongs = 0;
        bool m_dirty = false, m_viewDirty = false;
    };
#endif // PS2X_PHONE_SERVER

    // ---- QR overlay (window thread) ----
    struct Overlay
    {
        bool init = false;
        Texture2D qr{};
        std::string qrUrl;
        int mode = 0; // 0 automatic, 1 shown, 2 hidden
        bool autoQr = true;
        bool lastVisible = false;
    };
    Overlay &overlay()
    {
        static Overlay o;
        return o;
    }

    void drawTextFit(const char *text, float x, float y, float size, Color c)
    {
        DrawTextEx(GetFontDefault(), text, Vector2{x, y}, size, size / 10.0f, c);
    }
}

namespace buzz
{
    // ps2_pad.cpp, at each buzzer poll of the game: the phones' buttons, a press lasting at least kMinPressMs
    uint64_t phoneButtons()
    {
        if (!g_enabled.load(std::memory_order_relaxed))
            return 0;
        uint64_t bits = g_held.load(std::memory_order_relaxed);
        const int64_t now = nowNs();
        int64_t pressed[5 * kSlots];
        for (int b = 0; b < 5 * kSlots; ++b)
        {
            pressed[b] = g_pressedAt[b].load(std::memory_order_relaxed);
            if (pressed[b] != 0 && now - pressed[b] < kMinPressMs * 1000000)
                bits |= uint64_t{1} << b;
        }
        // latency of the runner's own part: press received on the socket -> first poll of the game that sees it
        std::lock_guard<std::mutex> lock(g_latency.m);
        const uint64_t fresh = bits & ~g_latency.lastBits;
        g_latency.lastBits = bits;
        for (int b = 0; b < 5 * kSlots; ++b)
            if (((fresh >> b) & 1u) && pressed[b] != 0)
            {
                const double ms = (now - pressed[b]) / 1e6;
                ++g_latency.count;
                g_latency.sumMs += ms;
                g_latency.maxMs = std::max(g_latency.maxMs, ms);
                if (g_latency.count <= 20 || g_latency.count % 100 == 0)
                    std::fprintf(stderr, "[phone] p%d.%s vu par le jeu %.1f ms après réception (moyenne %.1f, max %.1f sur %llu)\n",
                                 b / 5 + 1, kColour[b % 5], ms, g_latency.sumMs / g_latency.count, g_latency.maxMs,
                                 static_cast<unsigned long long>(g_latency.count));
            }
        return bits;
    }

    void phoneToggleOverlay() { g_toggleRequests.fetch_add(1, std::memory_order_relaxed); }

    // ps2_runtime.cpp, PS2Runtime::initialize: PS2X_PHONE_BUZZ=0 turns the server off, PS2X_PHONE_PORT (8282) moves it,
    // PS2X_PHONE_HOST forces the advertised address, PS2X_PHONE_QR=0 keeps the QR code hidden until F9
    void phoneStart()
    {
#if PS2X_PHONE_SERVER
        static bool started = false;
        if (started)
            return;
        started = true;
        if (const char *on = std::getenv("PS2X_PHONE_BUZZ"); on && on[0] == '0')
            return;
        if (const char *qr = std::getenv("PS2X_PHONE_QR"); qr && qr[0] == '0')
            overlay().autoQr = false;
        int port = 8282;
        if (const char *p = std::getenv("PS2X_PHONE_PORT"); p && std::atoi(p) > 0 && std::atoi(p) < 65536)
            port = std::atoi(p);
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        const int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        int bound = -1;
        for (int tryPort = port; tryPort < port + 10 && fd >= 0; ++tryPort) // a port already taken: the next ones
        {
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
            addr.sin_port = htons(static_cast<uint16_t>(tryPort));
            if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0 && ::listen(fd, 16) == 0)
            {
                bound = tryPort;
                break;
            }
        }
        if (bound < 0)
        {
            std::fprintf(stderr, "[phone] impossible d'écouter sur les ports %d à %d : buzzers téléphone coupés\n", port, port + 9);
            if (fd >= 0)
                ::close(fd);
            return;
        }
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
        std::vector<std::string> ips = lanAddresses();
        if (const char *host = std::getenv("PS2X_PHONE_HOST"); host && host[0])
            ips.insert(ips.begin(), host);
        {
            std::lock_guard<std::mutex> lock(g_viewMutex);
            g_view.bound = true;
            for (size_t i = 0; i < ips.size(); ++i)
            {
                const std::string url = "http://" + ips[i] + ":" + std::to_string(bound) + "/";
                if (i == 0)
                    g_view.url = url;
                else if (ips[i] != ips[0])
                    g_view.others.push_back(url);
            }
            std::fprintf(stderr, "[phone] buzzers téléphone : %s%s\n", g_view.url.empty() ? "(aucune adresse locale) port " : g_view.url.c_str(),
                         g_view.url.empty() ? std::to_string(bound).c_str() : "");
            for (const std::string &u : g_view.others)
                std::fprintf(stderr, "[phone]   aussi %s\n", u.c_str());
        }
        g_enabled.store(true);
        std::thread([fd, bound] { Server(fd, bound).run(); }).detach();
#endif
    }

    // buzz_present::present (window thread, inside the frame being composed, w x h pixels): the QR code panel
    void phoneOverlay(float w, float h)
    {
        Overlay &o = overlay();
        if (IsKeyPressed(KEY_F9))
            phoneToggleOverlay();
        if (!g_enabled.load(std::memory_order_relaxed))
            return;
        View v;
        {
            std::lock_guard<std::mutex> lock(g_viewMutex);
            v = g_view;
        }
        for (int t = g_toggleRequests.exchange(0); t > 0; --t)
            o.mode = o.lastVisible ? 2 : 1, o.lastVisible = !o.lastVisible;
        bool visible = o.mode == 1;
        if (o.mode == 0) // automatic: at start until a phone joins (then 6 s more, to show it in the list)
            visible = o.autoQr && (v.everJoined == 0 || nowNs() - v.lastJoinNs < 6000000000LL);
        o.lastVisible = visible;
        if (!visible || v.url.empty())
            return;
        if (o.qrUrl != v.url)
        {
            const auto m = buzz_phone::qrEncode(v.url);
            if (m.empty())
                return;
            const int quiet = 3, n = static_cast<int>(m.size()) + 2 * quiet;
            Image img = GenImageColor(n, n, WHITE);
            for (size_t y = 0; y < m.size(); ++y)
                for (size_t x = 0; x < m.size(); ++x)
                    if (m[y][x])
                        ImageDrawPixel(&img, static_cast<int>(x) + quiet, static_cast<int>(y) + quiet, BLACK);
            if (o.init)
                UnloadTexture(o.qr);
            o.qr = LoadTextureFromImage(img);
            SetTextureFilter(o.qr, TEXTURE_FILTER_POINT);
            UnloadImage(img);
            o.qrUrl = v.url;
            o.init = true;
        }
        // panel at the top right: title, QR code, address, the buzzers (one column of 4, or two of 4 with 8 players)
        const int n = activeSlots(), cols = n > 4 ? 2 : 1, rows = (n + cols - 1) / cols;
        const float unit = h / 100.0f;
        const float pw = std::min(w * 0.42f, 44.0f * unit), pad = 2.0f * unit;
        const float qrSide = std::floor((pw - 2 * pad) / o.qr.width) * o.qr.width; // whole pixels per module
        const float title = 3.2f * unit, small = 2.4f * unit, line = 3.6f * unit;
        const float ph = pad + title + pad * 0.6f + qrSide + pad * 0.6f + small + pad * 0.6f + rows * line + small + pad;
        const float px = w - pw - 2.0f * unit, py = 2.0f * unit;
        DrawRectangleRounded(Rectangle{px, py, pw, ph}, 0.06f, 8, Color{12, 12, 24, 225});
        float y = py + pad;
        drawTextFit("Buzzers sur téléphone", px + pad, y, title, RAYWHITE);
        y += title + pad * 0.6f;
        const float qx = px + (pw - qrSide) * 0.5f;
        DrawTexturePro(o.qr, Rectangle{0, 0, static_cast<float>(o.qr.width), static_cast<float>(o.qr.height)},
                       Rectangle{qx, y, qrSide, qrSide}, Vector2{0, 0}, 0.0f, WHITE);
        y += qrSide + pad * 0.6f;
        drawTextFit(v.url.c_str(), px + pad, y, small, Color{255, 214, 0, 255});
        y += small + pad * 0.6f;
        static const Color kOn{61, 220, 132, 255}, kOff{150, 150, 165, 255}, kAway{255, 160, 0, 255};
        const float colW = (pw - 2 * pad) / cols;
        for (int s = 0; s < n; ++s)
        {
            char text[96];
            const SlotView &sv = v.slots[s];
            if (cols == 1) // 4 players: one line each, in full
            {
                if (sv.connected && sv.rttMs >= 0)
                    std::snprintf(text, sizeof(text), "Joueur %d : téléphone (%.0f ms)", s + 1, sv.rttMs);
                else if (sv.connected)
                    std::snprintf(text, sizeof(text), "Joueur %d : téléphone", s + 1);
                else if (sv.reserved)
                    std::snprintf(text, sizeof(text), "Joueur %d : en veille", s + 1);
                else
                    std::snprintf(text, sizeof(text), "Joueur %d : libre", s + 1);
            }
            else // 8 players: players 1-4 on the left, 5-8 (second set) on the right, short state
            {
                if (sv.connected && sv.rttMs >= 0)
                    std::snprintf(text, sizeof(text), "J%d : %.0f ms", s + 1, sv.rttMs);
                else if (sv.connected)
                    std::snprintf(text, sizeof(text), "J%d : tél.", s + 1);
                else if (sv.reserved)
                    std::snprintf(text, sizeof(text), "J%d : veille", s + 1);
                else
                    std::snprintf(text, sizeof(text), "J%d : libre", s + 1);
            }
            const float cx = px + pad + (s / rows) * colW, cy = y + (s % rows) * line;
            DrawCircle(static_cast<int>(cx + 0.8f * unit), static_cast<int>(cy + 1.4f * unit), 0.8f * unit,
                       sv.connected ? kOn : (sv.reserved ? kAway : kOff));
            drawTextFit(text, cx + 2.6f * unit, cy, small, sv.connected ? RAYWHITE : kOff);
        }
        y += rows * line;
#if defined(__ANDROID__)
        drawTextFit("Menu : afficher / masquer", px + pad, y, small * 0.85f, kOff);
#else
        drawTextFit("F9 : afficher / masquer", px + pad, y, small * 0.85f, kOff);
#endif
    }
}
