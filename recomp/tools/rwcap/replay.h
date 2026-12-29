// Shared by the capture replays of tools/rwcap (gsreplay, rwrender): capture files, VU replay, displayed frame,
// comparison with the game's frame. Included after the runtime headers (with private access, see gsreplay.cpp).
#pragma once
#include "raylib.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace buzz { extern bool g_gsAsyncAllowed; }

namespace replay
{
    struct Event
    {
        GSCaptureEvent kind;
        std::vector<uint8_t> head, data;
    };

    inline bool readBlock(FILE *f, std::vector<uint8_t> &out)
    {
        uint32_t size = 0;
        if (std::fread(&size, 4, 1, f) != 1)
            return false;
        out.resize(size);
        return std::fread(out.data(), 1, size, f) == size;
    }

    inline uint64_t u64(const std::vector<uint8_t> &v, size_t at)
    {
        uint64_t x;
        std::memcpy(&x, v.data() + at, 8);
        return x;
    }

    struct Frame
    {
        uint32_t width = 0, height = 0;
        std::vector<uint32_t> rgb;
    };

    // the displayed circuit (read circuit 2 if enabled, else 1) of a state block, decoded as RGB
    inline Frame displayed(const std::vector<uint8_t> &state)
    {
        uint32_t header[3];
        std::memcpy(header, state.data(), 12);
        GSRegisters priv;
        std::memcpy(static_cast<void *>(&priv), state.data() + 12 + header[0], sizeof(GSRegisters));
        std::vector<uint8_t> vram(state.begin() + 12 + header[0] + header[1], state.begin() + 12 + header[0] + header[1] + (4u << 20));
        const bool use2 = (priv.pmode & 2u) != 0u || (priv.pmode & 1u) == 0u;
        const uint64_t dispfb = use2 ? priv.dispfb2 : priv.dispfb1, display = use2 ? priv.display2 : priv.display1;
        const uint32_t fbp = dispfb & 0x1FFu, fbw = (dispfb >> 9) & 0x3Fu, psm = (dispfb >> 15) & 0x1Fu;
        const uint32_t magh = ((display >> 23) & 0xFu) + 1u, dw = ((display >> 32) & 0xFFFu) + 1u, dh = ((display >> 44) & 0x7FFu) + 1u;
        Frame frame;
        frame.width = std::min<uint32_t>(dw / magh, fbw * 64u);
        frame.height = dh;
        GSCpuBackend reader;
        reader.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
        frame.rgb.resize(static_cast<size_t>(frame.width) * frame.height);
        for (uint32_t y = 0; y < frame.height; ++y)
            for (uint32_t x = 0; x < frame.width; ++x)
            {
                uint32_t c = reader.ReadVram(psm, fbp * 32u, fbw, x, y);
                if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S)
                    c = ((c & 0x1Fu) << 3) | ((c >> 5 & 0x1Fu) << 11) | ((c >> 10 & 0x1Fu) << 19);
                frame.rgb[y * frame.width + x] = c & 0xFFFFFFu;
            }
        return frame;
    }

    inline void writePpm(const std::string &path, const Frame &frame, const std::vector<uint32_t> &rgb)
    {
        if (FILE *f = std::fopen(path.c_str(), "wb"))
        {
            std::fprintf(f, "P6\n%u %u\n255\n", frame.width, frame.height);
            for (uint32_t c : rgb)
            {
                const uint8_t px[3] = {static_cast<uint8_t>(c), static_cast<uint8_t>(c >> 8), static_cast<uint8_t>(c >> 16)};
                std::fwrite(px, 3, 1, f);
            }
            std::fclose(f);
        }
    }

    // the VU worker's jobs of a VU capture through a standalone PS2Memory + VU1: the GIF packets they release, in order
    struct VuReplay
    {
        std::vector<std::vector<uint8_t>> packets;
        double ms = 1e30;
        size_t jobs = 0, vblanks = 0, sources = 0;
        bool ok = false;
    };

    inline VuReplay replayVu(const char *path, int repeat)
    {
        VuReplay result;
        FILE *f = std::fopen(path, "rb");
        uint32_t header[2];
        std::vector<uint8_t> state;
        if (!f || std::fread(header, sizeof(header), 1, f) != 1 || header[0] != 0x50414356u || !readBlock(f, state))
            return result;
        std::vector<std::vector<uint8_t>> jobs;
        for (;;)
        {
            uint8_t kind;
            std::vector<uint8_t> payload;
            if (std::fread(&kind, 1, 1, f) != 1 || !readBlock(f, payload) || kind == 0xFFu)
                break;
            if (kind == 1u)
                jobs.push_back(std::move(payload));
            else
                ++result.vblanks;
        }
        std::fclose(f);
        result.jobs = jobs.size();
        PS2Memory memory;
        memory.initialize();
        VU1Interpreter vu(VU1Interpreter::Unit::VU1);
        memory.setVu1ForCapture(&vu);
        std::vector<uint8_t> vram(4u << 20);
        GS gs; // VU1::execute's GS: the packets go through the arbiter below
        gs.init(vram.data(), static_cast<uint32_t>(vram.size()));
        GifArbiter arbiter;
        std::vector<std::vector<uint8_t>> *sink = &result.packets;
        arbiter.setProcessPacketFn([&](const uint8_t *d, uint32_t n) { sink->emplace_back(d, d + n); });
        memory.setGifArbiter(&arbiter);
        memory.setVu1MscalCallback([&](uint32_t startPC, uint32_t top, uint32_t itop)
                                   { vu.execute(memory.getVU1Code(), PS2_VU1_CODE_SIZE, memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                gs, &memory, startPC, top, itop, 65536); });
        memory.setVu1MscntCallback([&](uint32_t top, uint32_t itop)
                                   { vu.resume(memory.getVU1Code(), PS2_VU1_CODE_SIZE, memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                               gs, &memory, top, itop, 65536); });
        // decoded once: the timed loop only executes
        std::vector<std::pair<std::vector<PS2Memory::PendingTransfer>, std::vector<PS2Memory::PendingTransfer>>> decoded;
        for (const auto &payload : jobs)
        {
            const uint8_t *p = payload.data();
            decoded.emplace_back();
            for (auto *list : {&decoded.back().first, &decoded.back().second})
            {
                uint32_t count;
                std::memcpy(&count, p, 4), p += 4;
                for (uint32_t i = 0; i < count; ++i)
                {
                    PS2Memory::PendingTransfer t;
                    uint32_t size;
                    t.fromScratchpad = *p++ != 0u;
                    std::memcpy(&t.srcAddr, p, 4), std::memcpy(&t.qwc, p + 4, 4), std::memcpy(&size, p + 8, 4), p += 12;
                    t.chainData.assign(p, p + size), p += size;
                    if (header[1] >= 2u)
                    { // version 2: (offset, EE address) of each chunk
                        uint32_t sources;
                        std::memcpy(&sources, p, 4), p += 4;
                        t.sources.resize(sources);
                        std::memcpy(t.sources.data(), p, sources * 8u), p += sources * 8u;
                        result.sources += sources;
                    }
                    list->push_back(std::move(t));
                }
            }
        }
        std::vector<std::vector<uint8_t>> scratch;
        for (int r = 0; r < repeat; ++r)
        {
            if (!memory.loadVuCaptureState(state.data(), state.size()))
                return result;
            sink = r == 0 ? &result.packets : &scratch;
            scratch.clear();
            auto work = decoded; // executeTransfers may move chain buffers away
            const auto t0 = std::chrono::steady_clock::now();
            for (auto &job : work)
            {
                std::vector<PS2Memory::PendingTransfer> none;
                memory.executeTransfers(job.first, none, job.second);
            }
            result.ms = std::min(result.ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
        result.ok = true;
        return result;
    }
}


namespace replay
{
    // a GS capture (PS2X_GS_CAPTURE, vucap): initial state, events, final state (the game's)
    struct Capture
    {
        std::vector<uint8_t> initial, final;
        std::vector<Event> events;
        size_t bytes = 0, counts[8] = {};
    };

    inline bool loadCapture(const char *path, Capture &c)
    {
        FILE *f = path ? std::fopen(path, "rb") : nullptr;
        uint32_t header[2];
        if (!f || std::fread(header, sizeof(header), 1, f) != 1 || header[0] != 0x50414347u || (header[1] != 1u && header[1] != 2u))
            return false;
        if (!readBlock(f, c.initial))
            return false;
        for (;;)
        {
            uint8_t kind;
            uint32_t hs, ds;
            if (std::fread(&kind, 1, 1, f) != 1 || std::fread(&hs, 4, 1, f) != 1 || std::fread(&ds, 4, 1, f) != 1)
            {
                std::fprintf(stderr, "truncated capture\n");
                return false;
            }
            if (kind == static_cast<uint8_t>(GSCaptureEvent::End))
                break;
            Event e{static_cast<GSCaptureEvent>(kind), std::vector<uint8_t>(hs), std::vector<uint8_t>(ds)};
            if ((hs && std::fread(e.head.data(), 1, hs, f) != hs) || (ds && std::fread(e.data.data(), 1, ds, f) != ds))
                return false;
            c.bytes += ds;
            ++c.counts[kind & 7u];
            c.events.push_back(std::move(e));
        }
        const bool ok = readBlock(f, c.final);
        std::fclose(f);
        return ok;
    }

    // replays the VU jobs and puts their GIF packets in place of the captured ones; the summary line, or "" on error
    inline std::string substituteVu(const char *vuPath, int repeat, std::vector<Event> &events)
    {
        VuReplay vu = replayVu(vuPath, repeat);
        if (!vu.ok)
            return "";
        size_t captured = 0, same = 0, firstDiff = SIZE_MAX;
        for (Event &e : events)
            if (e.kind == GSCaptureEvent::Gif && !e.head.empty() && e.head[0] == 1u)
            {
                if (captured < vu.packets.size())
                {
                    if (vu.packets[captured] == e.data)
                        ++same;
                    else if (firstDiff == SIZE_MAX)
                        firstDiff = captured;
                    e.data = vu.packets[captured];
                }
                ++captured;
            }
        char text[256];
        std::snprintf(text, sizeof(text), "VU %zu jobs %zu VBlanks %zu sources: %zu/%zu packets identical (replayed %zu)%s, %s %.2f ms\n",
                      vu.jobs, vu.vblanks, vu.sources, same, captured, vu.packets.size(),
                      firstDiff == SIZE_MAX ? "" : (" first diff #" + std::to_string(firstDiff)).c_str(),
                      repeat > 1 ? "best" : "time", vu.ms);
        return text;
    }

    // the hidden window whose OpenGL context the GPU backend shares (--gpu)
    inline void openGpu()
    {
        setenv("PS2X_GS_GPU", "1", 1);
        buzz::g_gsAsyncAllowed = true;
        SetConfigFlags(FLAG_WINDOW_HIDDEN);
        SetTraceLogLevel(LOG_WARNING);
        InitWindow(64, 64, "gsreplay");
        GSGpuBackend::PrepareContext();
    }

    // the events through the frontend, as the GsFeeder processed them
    inline void play(GS &gs, GSRegisters &priv, const std::vector<Event> &events, std::vector<uint8_t> &scratch)
    {
        for (const Event &e : events)
            switch (e.kind)
            {
            case GSCaptureEvent::VBlank:
                std::memcpy(static_cast<void *>(&priv), e.head.data() + 8, sizeof(GSRegisters));
                priv.vsyncTick.store(u64(e.head, 0), std::memory_order_relaxed);
                break;
            case GSCaptureEvent::Gif:
                gs.processGIFPacket(e.data.data(), static_cast<uint32_t>(e.data.size()));
                break;
            case GSCaptureEvent::NativePacked:
                gs.processNativePackedGIFPacket(e.data.data(), static_cast<uint32_t>(e.data.size()));
                break;
            case GSCaptureEvent::ImageUpload:
                gs.uploadImageNative(u64(e.head, 0), u64(e.head, 8), u64(e.head, 16), u64(e.head, 24), e.data.data(),
                                     static_cast<uint32_t>(e.data.size()));
                break;
            case GSCaptureEvent::Register:
                gs.writeRegister(static_cast<uint8_t>(u64(e.head, 0)), u64(e.head, 8));
                break;
            case GSCaptureEvent::Clear:
            {
                uint32_t h[2];
                std::memcpy(h, e.head.data(), 8);
                gs.clearFramebufferContext(h[0], h[1]);
                break;
            }
            case GSCaptureEvent::ConsumeLocal:
            {
                uint32_t n;
                std::memcpy(&n, e.head.data(), 4);
                scratch.resize(std::max<size_t>(scratch.size(), n));
                gs.consumeLocalToHostBytes(scratch.data(), n);
                break;
            }
            case GSCaptureEvent::Present:
                gs.latchHostPresentationFrame();
                break;
            default:
                break;
            }
    }

    // the replayed frame against the game's: PSNR, pixels whose worst channel differs by more than 8 and 32
    struct Diff
    {
        bool sameSize = false;
        double psnr = 0, differing = 100.0; // percent
        size_t over8 = 0, over32 = 0;
        int maxDiff = 0;
        std::vector<uint32_t> image;
    };

    inline Diff compare(const Frame &ref, const Frame &got)
    {
        Diff r;
        double se = 0;
        size_t differing = 0;
        r.image.resize(ref.rgb.size());
        r.sameSize = ref.width == got.width && ref.height == got.height;
        for (size_t i = 0; r.sameSize && i < ref.rgb.size(); ++i)
        {
            uint32_t d = 0;
            int worst = 0;
            for (int c = 0; c < 24; c += 8)
            {
                const int x = static_cast<int>(ref.rgb[i] >> c & 0xFFu) - static_cast<int>(got.rgb[i] >> c & 0xFFu);
                se += x * x;
                d |= static_cast<uint32_t>(std::min(255, std::abs(x) * 8)) << c;
                worst = std::max(worst, std::abs(x));
            }
            differing += d != 0u;
            r.maxDiff = std::max(r.maxDiff, worst);
            r.over8 += worst > 8;
            r.over32 += worst > 32;
            r.image[i] = worst > 32 ? 0x0000FFu // red (R in the low byte)
                       : static_cast<uint32_t>(std::min(255, 4 * worst)) * 0x010101u; // grey, amplified x4
        }
        const double mse = r.sameSize && !ref.rgb.empty() ? se / (ref.rgb.size() * 3.0) : 0;
        r.psnr = !r.sameSize ? 0.0 : mse == 0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
        r.differing = r.sameSize && !ref.rgb.empty() ? 100.0 * differing / ref.rgb.size() : 100.0;
        return r;
    }

    inline void writeImages(const char *outDir, const Frame &ref, const Frame &got, const Diff &d)
    {
        writePpm(std::string(outDir) + "/ref.ppm", ref, ref.rgb);
        writePpm(std::string(outDir) + "/replay.ppm", got, got.rgb);
        if (d.sameSize)
        {
            writePpm(std::string(outDir) + "/diff.ppm", ref, d.image);
            std::printf("diff: %zu px > 8, %zu px > 32, max %d\n", d.over8, d.over32, d.maxDiff);
        }
    }
}
