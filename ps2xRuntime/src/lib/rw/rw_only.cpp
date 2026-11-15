// buzz-native: native-only mode (chantier 1, voie V19), see rw_only.h.
#include "rw_only.h"
#include "runtime/gs/gs_rw_object.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <sys/mman.h>
#include <unistd.h>
#include <climits>
#include <memory>
#include <unordered_map>
#include <vector>

#if !defined(__GLIBC__)
// Bionic (Android): no arena count nor malloc_trim; M_PURGE gives the free pages back instead
#define malloc_trim(pad) mallopt(M_PURGE, (pad))
#define mallinfo2 mallinfo
#endif

namespace buzz::rwonly
{
    Stats g_stats;

    bool statsWanted()
    {
        static const bool wanted = std::getenv("PS2X_RWONLY_STAT") && std::atoi(std::getenv("PS2X_RWONLY_STAT")) != 0;
        return wanted;
    }

    bool enabled()
    {
        static const bool wanted = std::getenv("PS2X_RWONLY") && std::atoi(std::getenv("PS2X_RWONLY")) != 0;
        return wanted;
    }

    namespace
    {
        // two malloc arenas instead of eight per core: the threads' arenas each kept their own free pages (-43 MiB)
        const bool g_arenas = []
        {
#if defined(__GLIBC__)
            if (enabled())
                mallopt(M_ARENA_MAX, 2);
#endif
            return true;
        }();

        // the executable's pages go back to the page cache: the recompiled game is
        // 106 MiB resident after the boot and the menus, the round uses a fraction (the next use is a minor fault)
        void pageOutExecutable()
        {
            char self[PATH_MAX];
            const ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
            if (n <= 0)
                return;
            self[n] = 0;
            FILE *maps = std::fopen("/proc/self/maps", "r");
            if (!maps)
                return;
            char line[PATH_MAX + 128];
            while (std::fgets(line, sizeof(line), maps))
            {
                unsigned long lo, hi;
                char perms[8];
                int path = 0;
                if (std::sscanf(line, "%lx-%lx %7s %*s %*s %*s %n", &lo, &hi, perms, &path) < 3 || path == 0)
                    continue;
                char *name = line + path;
                name[std::strcspn(name, "\n")] = 0;
                if (perms[1] == '-' && std::strcmp(name, self) == 0) // read-only (code, constants), never .data
                    madvise(reinterpret_cast<void *>(lo), hi - lo, 21 /* MADV_PAGEOUT, Linux 5.4 */);
            }
            std::fclose(maps);
        }
    }

    void jobDone()
    {
        static std::chrono::steady_clock::time_point s_last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - s_last < std::chrono::seconds(10))
            return;
        s_last = now;
        malloc_trim(0); // 1 to 6 ms: the arenas of the worker threads keep 50 to 110 MiB free after the menus
        // the code paged out is read back at its next use: a frame of up to 60 ms then, so once the boot and menus are
        // past (120 s) and every 10 minutes after; PS2X_RWONLY_PAGEOUT=0 keeps it resident
        static const bool s_pageOut = !(std::getenv("PS2X_RWONLY_PAGEOUT") && std::atoi(std::getenv("PS2X_RWONLY_PAGEOUT")) == 0);
        static const auto s_start = now;
        static auto s_nextPageOut = s_start + std::chrono::seconds(120);
        if (s_pageOut && now >= s_nextPageOut)
        {
            s_nextPageOut = now + std::chrono::minutes(10);
            pageOutExecutable();
        }
    }

    namespace
    {
        // the counters at the last report: the next one prints the difference, per frame (60 Hz)
        struct Snapshot
        {
            uint64_t v[sizeof(Stats) / sizeof(uint64_t)];
        };
        Snapshot g_last{};
        std::chrono::steady_clock::time_point g_lastTime;
        bool g_started = false;

        void report(double seconds)
        {
            Snapshot now;
            const auto *a = reinterpret_cast<const std::atomic<uint64_t> *>(&g_stats);
            for (size_t i = 0; i < sizeof(now.v) / sizeof(now.v[0]); ++i)
                now.v[i] = a[i].load(std::memory_order_relaxed);
            Snapshot d;
            for (size_t i = 0; i < sizeof(now.v) / sizeof(now.v[0]); ++i)
                d.v[i] = now.v[i] - g_last.v[i];
            g_last = now;
            const Stats &s = *reinterpret_cast<const Stats *>(&d); // plain values in atomics of the same layout
            const double f = 1.0 / (seconds * 60.0);
            auto pf = [&](const std::atomic<uint64_t> &x) { return static_cast<double>(x.load()) * f; };
            std::fprintf(stderr, "[rwonly] per frame over %.0f s: chains vif1 %.1f (%.1f KiB, %.0f us) gif %.1f (%.1f KiB, %.0f us)"
                                 " vif0 %.1f | token calls %.1f (kept %.1f) | feeder %.1f packets %.1f KiB: objects %.1f (%.1f KiB) groups %.1f"
                                 " (%.1f KiB) A+D only %.1f (%.1f KiB)\n",
                         seconds, pf(s.chains[1]), pf(s.chainBytes[1]) / 1024.0, pf(s.chainNs[1]) / 1000.0, pf(s.chains[2]),
                         pf(s.chainBytes[2]) / 1024.0, pf(s.chainNs[2]) / 1000.0, pf(s.chains[0]), pf(s.tokenCalls), pf(s.keptCalls),
                         pf(s.packets), pf(s.packetBytes) / 1024.0, pf(s.objects), pf(s.objectBytes) / 1024.0, pf(s.groups),
                         pf(s.groupBytes) / 1024.0, pf(s.adOnly), pf(s.adOnlyBytes) / 1024.0);
            static const char *const kFlg[4] = {"packed", "reglist", "image", "image3"};
            static const char *const kPrim[8] = {"point", "line", "lstrip", "tri", "tstrip", "tfan", "sprite", "prim7"};
            char line[1024];
            int n = std::snprintf(line, sizeof(line), "[rwonly] GIF tags per frame:");
            for (int i = 0; i < 4; ++i)
                if (s.tags[i].load())
                    n += std::snprintf(line + n, sizeof(line) - n, " %s %.1f (%.1f KiB)", kFlg[i], pf(s.tags[i]), pf(s.tagBytes[i]) / 1024.0);
            n += std::snprintf(line + n, sizeof(line) - n, " | primitives (PRE):");
            for (int i = 0; i < 8; ++i)
                if (s.prims[i].load())
                    n += std::snprintf(line + n, sizeof(line) - n, " %s %.1f (%.1f KiB)", kPrim[i], pf(s.prims[i]), pf(s.primQw[i]) * 16.0 / 1024.0);
            std::fprintf(stderr, "%s\n", line);
            n = std::snprintf(line, sizeof(line), "[rwonly] VIF1 codes per frame:");
            for (int op = 0; op < 128; ++op)
                if (s.vifCodes[op].load() * f >= 0.5)
                    n += std::snprintf(line + n, sizeof(line) - n, " %02x %.1f (%.1f KiB)", op, pf(s.vifCodes[op]), pf(s.vifBytes[op]) / 1024.0);
            std::fprintf(stderr, "%s\n", line);
            // the heap: in use against what the arenas hold; PS2X_RWONLY_TRIM=1 then gives the free pages back
            static const bool trim = std::getenv("PS2X_RWONLY_TRIM") && std::atoi(std::getenv("PS2X_RWONLY_TRIM")) != 0;
            const struct mallinfo2 m = mallinfo2();
            std::fprintf(stderr, "[rwonly] heap: arenas %.1f MiB, mmapped %.1f MiB, in use %.1f MiB, free %.1f MiB",
                         m.arena / 1048576.0, m.hblkhd / 1048576.0, m.uordblks / 1048576.0, m.fordblks / 1048576.0);
            if (trim)
            {
                const auto t0 = std::chrono::steady_clock::now();
                malloc_trim(0);
                std::fprintf(stderr, " | trimmed in %.2f ms", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            }
            std::fprintf(stderr, "\n");
        }
    }

    bool mpgWanted()
    {
        static const bool wanted = std::getenv("PS2X_RWMPG") && std::atoi(std::getenv("PS2X_RWMPG")) != 0;
        return wanted;
    }

    namespace
    {
        struct MpgCopy
        {
            uint32_t bytes;
            std::unique_ptr<uint8_t[]> data;
            std::vector<MpgUpload> uploads; // into data
        };
        constexpr uint32_t kMpgIds = 0x8000u;
        // never freed: a chain still queued may name any of them; a new version of a source takes a new id
        std::atomic<MpgCopy *> g_mpgCopies[kMpgIds];
        uint32_t g_mpgNext = 0u;                          // game thread
        std::unordered_map<uint64_t, uint32_t> g_mpgIds; // (source, MPG code) -> latest id, game thread

        // the MPG of the tag, then the data's codes: only MPG (with their instructions), NOP and FLUSH, to its end
        bool parseMpgs(uint32_t mpgCode, const uint8_t *data, uint32_t bytes, std::vector<MpgUpload> &out)
        {
            uint32_t code = mpgCode, pos = 0u;
            for (;;)
            {
                const uint32_t op = (code >> 24) & 0x7Fu;
                if (op == 0x4Au)
                {
                    const uint32_t n = (((code >> 16) & 0xFFu) ? ((code >> 16) & 0xFFu) : 256u) * 8u;
                    if ((code & 0x8000u) || pos + n > bytes)
                        return false;
                    out.push_back({(code & 0x7FFu) * 8u, n, data + pos});
                    pos += n;
                }
                else if (op != 0x00u && op != 0x10u && op != 0x11u && op != 0x13u)
                    return false;
                if (pos == bytes)
                    return true;
                if (pos + 4u > bytes)
                    return false;
                std::memcpy(&code, data + pos, 4u);
                pos += 4u;
            }
        }
    }

    bool mpgMarker(uint32_t srcAddr, uint32_t mpgCode, const uint8_t *data, uint32_t bytes, uint32_t &marker)
    {
        const uint64_t key = (static_cast<uint64_t>(srcAddr) << 32) | mpgCode;
        const auto it = g_mpgIds.find(key);
        if (it != g_mpgIds.end())
        {
            const MpgCopy *c = g_mpgCopies[it->second].load(std::memory_order_relaxed);
            if (!c)
                return false; // refused: not microcode alone
            if (c->bytes == bytes && std::memcmp(c->data.get(), data, bytes) == 0)
            {
                marker = (mpgCode & 0x80000000u) | (0x4Au << 24) | 0x8000u | it->second;
                return true;
            }
        }
        if (g_mpgNext >= kMpgIds)
            return false; // microcode rewritten too often: copied as before
        const uint32_t id = g_mpgNext++;
        g_mpgIds[key] = id;
        std::vector<MpgUpload> uploads;
        if (!parseMpgs(mpgCode, data, bytes, uploads))
            return false; // the id stays empty: this source is copied from now on
        auto *c = new MpgCopy{bytes, std::make_unique<uint8_t[]>(bytes), std::move(uploads)};
        std::memcpy(c->data.get(), data, bytes);
        for (MpgUpload &u : c->uploads)
            u.code = c->data.get() + (u.code - data);
        g_mpgCopies[id].store(c, std::memory_order_release); // the chain's hand-over to the VU worker also orders it
        marker = (mpgCode & 0x80000000u) | (0x4Au << 24) | 0x8000u | id;
        return true;
    }

    const MpgUpload *mpgUploads(uint32_t id, uint32_t &count)
    {
        const MpgCopy *c = id < kMpgIds ? g_mpgCopies[id].load(std::memory_order_acquire) : nullptr;
        if (!c)
            return nullptr;
        count = static_cast<uint32_t>(c->uploads.size());
        return c->uploads.data();
    }

    void notePacket(const uint8_t *data, uint32_t size)
    {
        g_stats.packets.fetch_add(1u, std::memory_order_relaxed);
        g_stats.packetBytes.fetch_add(size, std::memory_order_relaxed);
        if (rwobj::match(data, size))
        {
            g_stats.objects.fetch_add(1u, std::memory_order_relaxed);
            g_stats.objectBytes.fetch_add(size, std::memory_order_relaxed);
        }
        else if (rwobj::isGroup(data, size))
        {
            g_stats.groups.fetch_add(1u, std::memory_order_relaxed);
            g_stats.groupBytes.fetch_add(size, std::memory_order_relaxed);
        }
        else
        {
            bool adOnly = true;
            uint32_t at = 0;
            while (at + 16u <= size)
            {
                uint64_t lo, hi;
                std::memcpy(&lo, data + at, 8);
                std::memcpy(&hi, data + at + 8, 8);
                const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu), flg = static_cast<uint32_t>((lo >> 58) & 3u);
                const uint32_t nreg = ((lo >> 60) & 0xFu) ? static_cast<uint32_t>((lo >> 60) & 0xFu) : 16u;
                const uint32_t qw = flg == 0u ? nloop * nreg : flg == 1u ? (nloop * nreg + 1u) / 2u : nloop;
                g_stats.tags[flg].fetch_add(1u, std::memory_order_relaxed);
                g_stats.tagBytes[flg].fetch_add(16u + qw * 16u, std::memory_order_relaxed);
                if (flg != 0u || nreg != 1u || (hi & 0xFu) != 0xEu)
                    adOnly = false;
                if ((lo >> 46) & 1u) // PRE
                {
                    const uint32_t prim = static_cast<uint32_t>((lo >> 47) & 7u);
                    g_stats.prims[prim].fetch_add(1u, std::memory_order_relaxed);
                    g_stats.primQw[prim].fetch_add(qw, std::memory_order_relaxed);
                }
                at += 16u + qw * 16u;
                if ((lo >> 15) & 1u)
                    break;
            }
            if (adOnly)
            {
                g_stats.adOnly.fetch_add(1u, std::memory_order_relaxed);
                g_stats.adOnlyBytes.fetch_add(size, std::memory_order_relaxed);
            }
        }
        if ((g_stats.packets.load(std::memory_order_relaxed) & 1023u) == 0u)
        {
            const auto now = std::chrono::steady_clock::now();
            if (!g_started)
                g_started = true, g_lastTime = now;
            const double seconds = std::chrono::duration<double>(now - g_lastTime).count();
            if (seconds >= 10.0)
            {
                report(seconds);
                g_lastTime = now;
            }
        }
    }
}
