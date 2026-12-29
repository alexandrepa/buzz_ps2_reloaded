// gsreplay — replays a GS frame capture (gs_capture.bin, PS2X_GS_CAPTURE) through the GS frontend and one backend,
// then compares the displayed frame with the one the game produced. One summary line; images on request.
// Build: tools/rwcap/build.sh   (same runtime build as the captured runner: the state is raw structure bytes)
//
// Usage: gsreplay CAPTURE [--vu VUCAPTURE] [--gpu] [--repeat N] [--out DIR]
//   --vu       also replays the VU worker's jobs (prefix.vu of a `vucap`): VIF1, VU1 and the native RenderWare
//              pipelines in a standalone runtime; their GIF packets must equal the captured ones and replace them
//   --gpu      OpenGL backend in a hidden window (default: the software rasterizer, synchronous)
//              (PS2X_GL_ES=1: in a GLES 3 context of its own, Mesa through EGL; PS2X_GL_ES_DUAL=0 forces the fallback
//              without dual-source blending)
//   --repeat   replays N times from the initial state and reports the best time
//   --out DIR  writes ref.ppm, replay.ppm and diff.ppm of the displayed frame
#define private public // the VU replay drives PS2Memory's transfer execution
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"
#undef private
#include "replay.h"

namespace buzz
{
    // gs_gpu_backend.cpp (V12); weak: a runtime without them still links, and the GPU time is not given
    extern std::atomic<bool> g_gsGpuTimer __attribute__((weak));
    extern std::atomic<uint64_t> g_gsGpuTimeNs __attribute__((weak)), g_gsGpuTimeStretches __attribute__((weak));
}

using namespace replay;

int main(int argc, char **argv)
{
    const char *path = nullptr, *outDir = nullptr, *vuPath = nullptr;
    bool gpu = false;
    int repeat = 1;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        if (a == "--gpu")
            gpu = true;
        else if (a == "--repeat" && i + 1 < argc)
            repeat = std::max(1, std::atoi(argv[++i]));
        else if (a == "--vu" && i + 1 < argc)
            vuPath = argv[++i];
        else if (a == "--out" && i + 1 < argc)
            outDir = argv[++i];
        else
            path = argv[i];
    }
    Capture cap;
    if (!loadCapture(path, cap))
    {
        std::fprintf(stderr, "usage: gsreplay gs_capture.bin [--vu capture.vu] [--gpu] [--repeat N] [--out DIR]\n");
        return 1;
    }

    std::string vuLine;
    if (vuPath)
    {
        vuLine = substituteVu(vuPath, repeat, cap.events);
        if (vuLine.empty())
        {
            std::fprintf(stderr, "cannot replay %s\n", vuPath);
            return 1;
        }
    }

    if (gpu)
        openGpu();
    else
        setenv("PS2X_GS_GPU", "0", 1);

    std::vector<uint8_t> vram(4u << 20), replayed;
    GSRegisters priv{};
    auto gsOwner = std::make_unique<GS>(); // destroyed before the window: its GPU worker uses the shared context
    GS &gs = *gsOwner;
    gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &priv);
    double best = 1e30, bestEvents = 0;
    std::vector<uint8_t> scratch(1u << 20);
    for (int r = 0; r < repeat; ++r)
    {
        if (!gs.loadCaptureState(cap.initial.data(), cap.initial.size()))
        {
            std::fprintf(stderr, "state does not match this runtime build\n");
            return 1;
        }
        const auto t0 = std::chrono::steady_clock::now();
        play(gs, priv, cap.events, scratch);
        const auto t1 = std::chrono::steady_clock::now();
        gs.saveCaptureState(replayed); // drains the backend (and writes the GPU targets back)
        const auto t2 = std::chrono::steady_clock::now();
        const double total = std::chrono::duration<double, std::milli>(t2 - t0).count();
        if (total < best)
            best = total, bestEvents = std::chrono::duration<double, std::milli>(t1 - t0).count();
    }

    // --gpu: one more pass with the backend's timer queries (GL_TIME_ELAPSED per stretch of work, absent in GLES)
    double gpuMs = -1.0;
    if (gpu && &buzz::g_gsGpuTimer && gs.loadCaptureState(cap.initial.data(), cap.initial.size()))
    {
        buzz::g_gsGpuTimeNs = 0;
        buzz::g_gsGpuTimeStretches = 0;
        buzz::g_gsGpuTimer = true;
        play(gs, priv, cap.events, scratch);
        gs.saveCaptureState(replayed);
        buzz::g_gsGpuTimer = false;
        if (buzz::g_gsGpuTimeStretches)
            gpuMs = buzz::g_gsGpuTimeNs / 1e6 / std::max(1, static_cast<int>(cap.counts[0]));
    }

    const Frame ref = displayed(cap.final), got = displayed(replayed);
    const Diff d = compare(ref, got);
    std::fputs(vuLine.c_str(), stdout);
    std::printf("%s %ux%u PSNR %.1f dB, %.2f%% px differ | %d VBlanks %zu GIF %zu images %zu regs %.1f MB | %s %.2f ms (events %.2f)\n",
                gpu ? "gpu" : "cpu", got.width, got.height, d.psnr, d.differing, static_cast<int>(cap.counts[0]),
                cap.counts[1] + cap.counts[2], cap.counts[3], cap.counts[4], cap.bytes / 1048576.0, repeat > 1 ? "best" : "time", best, bestEvents);
    if (gpuMs >= 0.0)
        std::printf("GPU %.2f ms per VBlank (draws, %llu batches)\n", gpuMs, (unsigned long long)buzz::g_gsGpuTimeStretches.load());
    if (outDir)
        writeImages(outDir, ref, got, d);
    std::fflush(stdout);
    gsOwner.reset();
    if (gpu)
        CloseWindow();
    return 0;
}
