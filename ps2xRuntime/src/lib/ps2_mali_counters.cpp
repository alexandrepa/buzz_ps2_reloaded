// buzz-native: Mali hardware counters (libGPUCounters, ex-HWCPipe), Android only, PS2X_MALI_COUNTERS=1.
// Built only when CMake gets PS2X_MALI_COUNTERS_DIR (tools/android/build.sh fetches the library at a fixed commit).
// A thread samples every second: one "[mali]" line (per second, then per game frame) on stderr (logcat), and every
// counter the GPU supports, one row per second, in <files>/mali.csv (descriptions and units in the header).
// The counters are global to the GPU (other processes count too); values are deltas since the previous sample.
// The CSV also carries the A/B states in use (spec, fps30) and the CPU of the main runtime threads (% of one core).
#include <hwcpipe/counter_database.hpp>
#include <hwcpipe/gpu.hpp>
#include <hwcpipe/sampler.hpp>

#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace buzz
{
    extern std::atomic<uint64_t> g_gsFinishCount;
    extern std::atomic<int> g_gsSpecActive;        // gs_gpu_backend.cpp, PS2X_GS_SPEC(_AB)
    extern std::atomic<int> g_fps30Active;         // ps2_runtime.cpp, PS2X_FPS30(_AB)
    extern const std::atomic<uint64_t> *g_gsVsyncTick; // gs_cpu_backend.cpp

    namespace
    {
        struct LineCounter
        {
            hwcpipe_counter id;
            const char *key;
        };

        // the "[mali]" line: cycles, passes and tiles, memory traffic, shader issue, quads killed, fragment queue waits
        const LineCounter kLine[] = {
            {MaliGPUActiveCy, "gpu-cy"},
            {MaliFragQueueActiveCy, "fragq-cy"},
            {MaliNonFragQueueActiveCy, "nonfragq-cy"},
            {MaliTilerActiveCy, "tiler-cy"},
            {MaliFragActiveCy, "core-frag-cy"},
            {MaliNonFragActiveCy, "core-nonfrag-cy"},
            {MaliFragQueueJob, "passes"},
            {MaliFragTile, "tiles"},
            {MaliFragTileKill, "tiles-killed"},
            {MaliSCBusTileWrBy, "tile-wr-B"},
            {MaliSCBusFFEExtRdBy, "ffe-ext-rd-B"},
            {MaliSCBusTexExtRdBy, "tex-ext-rd-B"},
            {MaliExtBusRdBy, "ext-rd-B"},
            {MaliExtBusWrBy, "ext-wr-B"},
            {MaliExtBusRdStallCy, "ext-rd-stall-cy"},
            {MaliExtBusWrStallCy, "ext-wr-stall-cy"},
            {MaliGPUPix, "pixels"},
            {MaliFragRastQd, "quads-rast"},
            {MaliFragThread, "frag-threads"},
            {MaliFragWarp, "frag-warps"},
            {MaliALUIssueCy, "alu-cy"},
            {MaliTexIssueCy, "tex-cy"},
            {MaliLSIssueCy, "ls-cy"},
            {MaliVarIssueCy, "var-cy"},
            {MaliFragEZSTestQd, "ezs-test-qd"},
            {MaliFragEZSKillQd, "ezs-kill-qd"},
            {MaliFragLZSTestQd, "lzs-test-qd"},
            {MaliFragLZSKillQd, "lzs-kill-qd"},
            {MaliFragFPKKillQd, "fpk-kill-qd"},
            {MaliFragOpaqueQd, "opaque-qd"},
            {MaliFragTransparentQd, "transp-qd"},
            {MaliFragQueueWaitDepCy, "fragq-wait-dep-cy"},
            {MaliFragQueueWaitFinishCy, "fragq-wait-finish-cy"},
            {MaliFragQueueWaitFlushCy, "fragq-wait-flush-cy"},
            {MaliFragQueueWaitIssueCy, "fragq-wait-issue-cy"},
            {MaliFragQueueWaitRdCy, "fragq-wait-rd-cy"},
        };

        // CPU ticks (utime + stime) of these threads, summed by name, from /proc/self/task
        const char *const kThreads[] = {"GsGpu", "VuWorker", "GameThread", "GsFeeder"};

        void threadTicks(uint64_t (&ticks)[std::size(kThreads)])
        {
            std::fill(std::begin(ticks), std::end(ticks), 0ull);
            for (const auto &task : std::filesystem::directory_iterator("/proc/self/task"))
            {
                FILE *f = std::fopen((task.path() / "stat").c_str(), "r");
                if (!f)
                    continue;
                char buf[512];
                const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
                std::fclose(f);
                buf[n] = 0;
                const char *open = std::strchr(buf, '('), *close = std::strrchr(buf, ')');
                if (!open || !close)
                    continue;
                const std::string name(open + 1, close);
                unsigned long long utime = 0, stime = 0;
                if (std::sscanf(close + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &utime, &stime) != 2)
                    continue;
                for (size_t i = 0; i < std::size(kThreads); ++i)
                    if (name == kThreads[i])
                        ticks[i] += utime + stime;
            }
        }

        double value(const hwcpipe::sampler<> &sampler, hwcpipe_counter id, bool &ok)
        {
            hwcpipe::counter_sample sample;
            ok = !sampler.get_counter_value(id, sample);
            if (!ok)
                return 0.0;
            return sample.type == hwcpipe::counter_sample::type::uint64 ? static_cast<double>(sample.value.uint64)
                                                                         : sample.value.float64;
        }

        void run(std::filesystem::path csvPath)
        {
            pthread_setname_np(pthread_self(), "MaliCounters");
            auto gpu = hwcpipe::gpu(0);
            if (!gpu)
            {
                std::fprintf(stderr, "[mali] no Mali GPU (device 0)\n");
                return;
            }
            hwcpipe::counter_database db;
            hwcpipe::sampler_config config(gpu);
            std::vector<hwcpipe_counter> all;
            std::string header = "t_s,game_frames,vblanks,spec,fps30";
            for (const char *t : kThreads)
                header += std::string(",cpu_") + t;
            for (hwcpipe_counter c : db.counters_for_gpu(gpu))
            {
                hwcpipe::counter_metadata meta{};
                if (db.describe_counter(c, meta) || config.add_counter(c))
                    continue;
                all.push_back(c);
                header += ",\"" + std::string(meta.name) + " (" + (meta.units ? meta.units : "") + ")\"";
            }
            std::string missing;
            std::vector<LineCounter> line;
            for (const LineCounter &l : kLine)
            {
                bool supported = false;
                for (hwcpipe_counter c : all)
                    supported |= c == l.id;
                if (supported)
                    line.push_back(l);
                else
                    missing += std::string(" ") + l.key;
            }
            std::fprintf(stderr, "[mali] %u shader core(s), bus %u bits, %zu counters%s%s\n",
                         static_cast<unsigned>(gpu.num_shader_cores()), static_cast<unsigned>(gpu.bus_width()), all.size(),
                         missing.empty() ? "" : ", missing:", missing.c_str());
            hwcpipe::sampler<> sampler(config);
            if (std::error_code ec = sampler.start_sampling())
            {
                std::fprintf(stderr, "[mali] start_sampling: %s\n", ec.message().c_str());
                return;
            }
            FILE *csv = std::fopen(csvPath.c_str(), "w");
            if (csv)
                std::fprintf(csv, "%s\n", header.c_str());
            const auto t0 = std::chrono::steady_clock::now();
            auto last = t0;
            uint64_t lastFrames = g_gsFinishCount.load(std::memory_order_relaxed);
            const auto vblanks = [] { return g_gsVsyncTick ? g_gsVsyncTick->load(std::memory_order_relaxed) : 0ull; };
            uint64_t lastVblanks = vblanks();
            const double tickHz = static_cast<double>(sysconf(_SC_CLK_TCK));
            uint64_t lastTicks[std::size(kThreads)], ticks[std::size(kThreads)];
            threadTicks(lastTicks);
            for (;;)
            {
                std::this_thread::sleep_until(last + std::chrono::seconds(1));
                if (sampler.sample_now())
                    continue; // stretched or failed sample: next second
                const auto now = std::chrono::steady_clock::now();
                const double seconds = std::chrono::duration<double>(now - last).count();
                last = now;
                const uint64_t frames = g_gsFinishCount.load(std::memory_order_relaxed);
                const uint64_t vbl = vblanks();
                const int spec = g_gsSpecActive.load(std::memory_order_relaxed);
                const double perFrame = frames != lastFrames ? 1.0 / static_cast<double>(frames - lastFrames) : 0.0;
                std::string out = "[mali] frames/s=" + std::to_string(static_cast<int>((frames - lastFrames) / seconds + 0.5)) +
                                  " vblank/s=" + std::to_string(static_cast<int>((vbl - lastVblanks) / seconds + 0.5));
                if (spec >= 0)
                    out += " spec=" + std::to_string(spec);
                std::string outFrame = "[mali] per-frame:";
                char buf[96];
                for (const LineCounter &l : line)
                {
                    bool ok = false;
                    const double v = value(sampler, l.id, ok);
                    std::snprintf(buf, sizeof(buf), " %s=%.4g", l.key, v / seconds);
                    out += buf;
                    std::snprintf(buf, sizeof(buf), " %s=%.4g", l.key, v * perFrame);
                    outFrame += buf;
                }
                std::fprintf(stderr, "%s\n%s\n", out.c_str(), outFrame.c_str());
                if (csv)
                {
                    std::fprintf(csv, "%.2f,%llu,%llu,%d,%d", std::chrono::duration<double>(now - t0).count(),
                                 static_cast<unsigned long long>(frames - lastFrames), static_cast<unsigned long long>(vbl - lastVblanks), spec,
                                 g_fps30Active.load(std::memory_order_relaxed));
                    threadTicks(ticks);
                    for (size_t i = 0; i < std::size(kThreads); ++i)
                        std::fprintf(csv, ",%.1f", 100.0 * static_cast<double>(ticks[i] - lastTicks[i]) / tickHz / seconds);
                    std::copy(std::begin(ticks), std::end(ticks), std::begin(lastTicks));
                    for (hwcpipe_counter c : all)
                    {
                        bool ok = false;
                        std::fprintf(csv, ",%.6g", value(sampler, c, ok));
                    }
                    std::fprintf(csv, "\n");
                    std::fflush(csv);
                }
                lastFrames = frames;
                lastVblanks = vbl;
            }
        }
    }

    // ps2_android_runtime.cpp, after <files>/env
    void maliCountersStart(const std::filesystem::path &filesDir)
    {
        const char *env = std::getenv("PS2X_MALI_COUNTERS");
        if (!env || std::atoi(env) == 0)
            return;
        std::thread(run, filesDir / "mali.csv").detach();
    }
}
