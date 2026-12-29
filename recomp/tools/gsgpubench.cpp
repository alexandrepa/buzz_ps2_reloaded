// gsgpubench — replays gs_snap.bin (PS2X_GS_SNAP) through the OpenGL GS backend in a hidden window and compares, at
// the end of every recorded segment, the render targets with the VRAM the software rasterizer produced.
// Build: tools/build_gsgpubench.sh
//
// Usage: gsgpubench gs_snap.bin [outdir]   (PNG of GPU, software and difference for the last segment in outdir)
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
#define private public // bench only: reach GSCpuBackend's command processing and state
#include "runtime/gs/gs_cpu_backend.h"
#undef private
#include "runtime/gs/gs_gpu_backend.h"
#include "raylib.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <sys/time.h>
#include <ucontext.h>

struct Segment
{
    std::vector<uint8_t> vramBefore, vramAfter;
    std::array<uint16_t, 512> clut{};
    std::array<uint32_t, 2> clutCbp{};
    GSTransferCommand transfer{};
    GSTransferSnapshot transferState{};
    std::vector<GSCpuBackend::QueuedCommand> commands;
    size_t draws = 0;
};

static bool readSegment(FILE *f, Segment &seg)
{
    uint32_t header[8];
    if (std::fread(header, sizeof(header), 1, f) != 1 || header[0] != 0x31535347u)
        return false;
    if (header[3] != sizeof(GSPrimitiveBatch) || header[4] != sizeof(GSTex0Reg) || header[5] != sizeof(GSTexClutReg) ||
        header[6] != sizeof(GSTransferCommand) || header[7] != sizeof(GSTransferSnapshot))
    {
        std::fprintf(stderr, "gs_snap.bin was recorded by a different build\n");
        return false;
    }
    const uint32_t vramSize = header[1];
    seg.vramBefore.resize(vramSize);
    seg.vramAfter.resize(vramSize);
    if (std::fread(seg.vramBefore.data(), 1, vramSize, f) != vramSize ||
        std::fread(seg.clut.data(), sizeof(seg.clut), 1, f) != 1 ||
        std::fread(seg.clutCbp.data(), sizeof(seg.clutCbp), 1, f) != 1 ||
        std::fread(&seg.transfer, sizeof(seg.transfer), 1, f) != 1 ||
        std::fread(&seg.transferState, sizeof(seg.transferState), 1, f) != 1)
        return false;
    seg.commands.resize(header[2]);
    for (GSCpuBackend::QueuedCommand &command : seg.commands)
    {
        uint8_t kind = 0;
        uint32_t size = 0;
        if (std::fread(&kind, 1, 1, f) != 1 || std::fread(&command.batch, sizeof(command.batch), 1, f) != 1 ||
            std::fread(&command.tex0, sizeof(command.tex0), 1, f) != 1 ||
            std::fread(&command.texclut, sizeof(command.texclut), 1, f) != 1 ||
            std::fread(&command.transfer, sizeof(command.transfer), 1, f) != 1 ||
            std::fread(&command.csr, sizeof(command.csr), 1, f) != 1 || std::fread(&size, sizeof(size), 1, f) != 1)
            return false;
        command.kind = static_cast<GSCpuBackend::QueuedCommand::Kind>(kind);
        command.data.resize(size);
        if (size != 0u && std::fread(command.data.data(), 1, size, f) != size)
            return false;
        if (command.kind == GSCpuBackend::QueuedCommand::Kind::Draw)
            ++seg.draws;
    }
    return std::fread(seg.vramAfter.data(), 1, vramSize, f) == vramSize;
}


#include <cmath>
namespace
{
    struct Region { const char *name; uint32_t fbp, fbw, height; };
    void readCt32(const std::vector<uint8_t> &vram, const Region &r, std::vector<uint32_t> &out)
    {
        static std::vector<uint8_t> scratch;
        scratch = vram;
        GSCpuBackend reader;
        reader.Initialize(scratch.data(), static_cast<uint32_t>(scratch.size()));
        out.resize(static_cast<size_t>(r.fbw) * 64u * r.height);
        reader.ReadRect(GS_PSM_CT32, r.fbp << 5u, r.fbw, 0, 0, r.fbw * 64u, r.height, out.data());
    }
    void savePpm(const std::string &path, const std::vector<uint32_t> &px, uint32_t w, uint32_t h)
    {
        FILE *f = std::fopen(path.c_str(), "wb");
        if (!f) return;
        std::fprintf(f, "P6\n%u %u\n255\n", w, h);
        for (uint32_t p : px) { const uint8_t rgb[3] = {uint8_t(p), uint8_t(p >> 8), uint8_t(p >> 16)}; std::fwrite(rgb, 3, 1, f); }
        std::fclose(f);
    }
}

int main(int argc, char **argv)
{
    FILE *f = argc > 1 ? std::fopen(argv[1], "rb") : nullptr;
    if (!f)
    {
        std::fprintf(stderr, "usage: gsgpubench gs_snap.bin [outdir]\n");
        return 1;
    }
    const std::string outdir = argc > 2 ? argv[2] : ".";
    SetConfigFlags(FLAG_WINDOW_HIDDEN);
    SetTraceLogLevel(LOG_WARNING);
    InitWindow(64, 64, "gsgpubench");
    GSGpuBackend::PrepareContext();

    std::vector<uint8_t> vram(4u << 20);
    {
        // the table-driven CT32 rectangles must address like the generic per-pixel functions
        std::vector<uint8_t> test(4u << 20);
        for (size_t i = 0; i < test.size(); ++i)
            test[i] = static_cast<uint8_t>(i * 2654435761u >> 13);
        GSCpuBackend check;
        check.Initialize(test.data(), static_cast<uint32_t>(test.size()));
        std::vector<uint32_t> rect(640u * 448u);
        check.ReadRect(GS_PSM_CT32, 80u << 5, 10u, 0, 0, 640u, 448u, rect.data());
        size_t bad = 0;
        for (uint32_t y = 0; y < 448u; ++y)
            for (uint32_t x = 0; x < 640u; ++x)
                bad += rect[y * 640u + x] != check.ReadVram(GS_PSM_CT32, 80u << 5, 10u, x, y) ? 1u : 0u;
        std::printf("CT32 table check: %zu mismatches\n", bad);
    }
    GSGpuBackend gpu;
    Segment seg;
    bool first = true;
    const Region regions[] = {{"fb80", 80, 10, 448}, {"fb0", 0, 10, 256}};
    int index = 0;
    std::vector<uint32_t> a, b;
    const auto t0 = std::chrono::steady_clock::now();
    while (readSegment(f, seg))
    {
        if (first)
        {
            std::memcpy(vram.data(), seg.vramBefore.data(), vram.size());
            gpu.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
            first = false;
        }
        for (auto &command : seg.commands)
        {
            using K = GSCpuBackend::QueuedCommand::Kind;
            switch (command.kind)
            {
            case K::Draw: gpu.Submit(command.batch); break;
            case K::LoadClut: gpu.LoadClut(command.tex0, command.texclut); break;
            case K::BeginTransfer: gpu.BeginTransfer(command.transfer); break;
            case K::Upload: gpu.UploadImage(command.data.data(), static_cast<uint32_t>(command.data.size())); break;
            case K::TextureFlush: gpu.TextureFlush(); break;
            }
        }
        gpu.WriteBackAll();
        for (const Region &r : regions)
        {
            readCt32(vram, r, a);
            readCt32(seg.vramAfter, r, b);
            double sum = 0, sq = 0;
            size_t big = 0;
            for (size_t i = 0; i < a.size(); ++i)
                for (int c = 0; c < 3; ++c)
                {
                    const int d = int((a[i] >> (8 * c)) & 0xFF) - int((b[i] >> (8 * c)) & 0xFF);
                    sum += std::abs(d);
                    sq += double(d) * d;
                    if (std::abs(d) > 16) ++big;
                }
            const double n = 3.0 * a.size();
            const double psnr = sq > 0 ? 10.0 * std::log10(255.0 * 255.0 / (sq / n)) : 99.0;
            std::printf("segment %2d %-5s mean |d| %.2f  >16: %.2f%%  PSNR %.1f dB\n", index, r.name, sum / n, 100.0 * big / n, psnr);
            const uint32_t w = r.fbw * 64u;
            savePpm(outdir + "/gpu_" + r.name + ".ppm", a, w, r.height);
            savePpm(outdir + "/sw_" + r.name + ".ppm", b, w, r.height);
            std::vector<uint32_t> diff(a.size());
            for (size_t i = 0; i < a.size(); ++i)
            {
                uint32_t p = 0;
                for (int c = 0; c < 3; ++c)
                    p |= uint32_t(std::min(255, 4 * std::abs(int((a[i] >> (8 * c)) & 0xFF) - int((b[i] >> (8 * c)) & 0xFF)))) << (8 * c);
                diff[i] = p;
            }
            savePpm(outdir + "/diff_" + r.name + ".ppm", diff, w, r.height);
        }
        ++index;
        // next segment starts from the recorded state (texture uploads are the same; render targets differ only by the diff)
    }
    std::printf("%d segments in %.2f s\n", index, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    std::fclose(f);
    CloseWindow();
    return 0;
}
