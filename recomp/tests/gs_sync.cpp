// A display/readback fence must finish while producers continue submitting work.
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "raylib.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <thread>
#include <vector>

static bool check(GSRasterBackend &backend, const char *name)
{
    GSPrimitiveBatch b{};
    b.vertexCount = 2;
    b.state.prim.type = GS_PRIM_SPRITE;
    b.state.colclamp = 1;
    b.state.context.frame = {0, 1, GS_PSM_CT32, 0};
    b.state.context.zbuf = {400, GS_PSM_Z32, true};
    b.state.context.scissor = {0, 15, 0, 15};
    b.state.context.test = (1ull << 16) | (1ull << 17);
    b.vertices[1].x = 16;
    b.vertices[1].y = 16;
    for (auto &v : b.vertices)
    {
        v.r = 255;
        v.a = 128;
    }
    std::atomic<bool> stop{false};
    std::atomic<unsigned> submitted{0};
    std::thread producer([&]
    {
        while (!stop.load())
        {
            backend.Submit(b);
            ++submitted;
        }
    });
    while (submitted.load() < 40000)
        std::this_thread::yield();
    const auto start = std::chrono::steady_clock::now();
    auto waiter = std::async(std::launch::async, [&] { backend.Sync(GSSyncReason::Presentation); });
    const bool ready = waiter.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    stop = true;
    producer.join();
    waiter.get();
    std::vector<uint8_t> drained;
    backend.SnapshotVram(drained);
    std::printf("%s: fence %s while producer active, %.3f s, submitted=%u\n", name,
                ready ? "completed" : "STARVED", elapsed, submitted.load());
    const bool red = drained.size() >= 4 && drained[0] == 255;
    if (!red)
        std::fprintf(stderr, "%s: submitted draw was not visible after readback\n", name);
    return ready && red;
}
int main(int argc, char **)
{
    std::vector<uint8_t> vram(4u << 20);
    bool ok;
    if (argc > 1)
    {
        SetConfigFlags(FLAG_WINDOW_HIDDEN);
        SetTraceLogLevel(LOG_WARNING);
        InitWindow(64, 64, "GPU sync regression");
        GSGpuBackend::PrepareContext();
        {
            GSGpuBackend backend;
            backend.Initialize(vram.data(), vram.size());
            ok = check(backend, "GPU");
        }
        CloseWindow();
    }
    else
    {
        GSCpuBackend backend;
        backend.Initialize(vram.data(), vram.size());
        backend.SetAsync(true);
        ok = check(backend, "CPU");
    }
    return ok ? 0 : 1;
}
