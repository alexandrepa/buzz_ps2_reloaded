// Offline reader of a RenderWare trace capture (PREFIX.rwt, control socket `rwcap`).
// Reprints every call by reading the structures in the image's RDRAM snapshot, with the same code as the game
// (rw_trace_format.h), and compares each line with the one the game printed at the call.
//   rwtrace PREFIX.rwt [--list] [--game] [--diffs N]
// Output: per image the number of calls and of equal lines, the structure checks, and a hash of the reprinted
// listing (equal on two readings of the same capture).
#include "rw/rw_trace_format.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace rwtrace;

namespace
{
    struct Frame
    {
        uint32_t index = 0;
        uint64_t tick = 0;
        std::vector<uint8_t> snapshot;
        std::vector<Call> calls;
        std::vector<std::string> gameLines;
    };
}

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        std::fprintf(stderr, "usage : rwtrace PREFIX.rwt [--list] [--game] [--diffs N]\n");
        return 2;
    }
    bool list = false, game = false;
    int maxDiffs = 5;
    for (int i = 2; i < argc; ++i)
    {
        if (!std::strcmp(argv[i], "--list"))
            list = true;
        else if (!std::strcmp(argv[i], "--game"))
            game = true;
        else if (!std::strcmp(argv[i], "--diffs") && i + 1 < argc)
            maxDiffs = std::atoi(argv[++i]);
    }
    FILE *f = std::fopen(argv[1], "rb");
    if (!f)
    {
        std::fprintf(stderr, "rwtrace: cannot read %s\n", argv[1]);
        return 1;
    }
    uint32_t header[3] = {};
    if (std::fread(header, sizeof(header), 1, f) != 1 || header[0] != kMagic || header[1] != kVersion)
    {
        std::fprintf(stderr, "rwtrace: %s is not an RWT1 v%u capture\n", argv[1], kVersion);
        return 1;
    }

    std::vector<Frame> frames;
    std::vector<uint8_t> payload;
    bool ended = false;
    for (;;)
    {
        uint8_t kind = 0;
        uint32_t n = 0;
        if (std::fread(&kind, 1, 1, f) != 1 || std::fread(&n, 4, 1, f) != 1)
            break;
        payload.resize(n);
        if (n && std::fread(payload.data(), 1, n, f) != n)
            break;
        if (kind == kRecEnd)
        {
            ended = true;
            break;
        }
        if (kind == kRecFrame && n >= 12)
        {
            frames.emplace_back();
            std::memcpy(&frames.back().index, payload.data(), 4);
            std::memcpy(&frames.back().tick, payload.data() + 4, 8);
        }
        else if (frames.empty())
            continue;
        else if (kind == kRecSnapshot && n == Mem::kRamSize + Mem::kSprSize)
            frames.back().snapshot.swap(payload);
        else if (kind == kRecCall)
        {
            const uint8_t *p = payload.data(), *end = p + n;
            Call c;
            uint16_t len = 0;
            if (!c.parse(p, end) || end - p < 2)
                break;
            std::memcpy(&len, p, 2);
            p += 2;
            frames.back().gameLines.emplace_back(reinterpret_cast<const char *>(p), std::min<size_t>(len, end - p));
            frames.back().calls.push_back(std::move(c));
        }
    }
    std::fclose(f);
    if (!ended)
        std::fprintf(stderr, "rwtrace: truncated capture\n");

    uint32_t listingHash = 2166136261u, totalCalls = 0, totalEqual = 0;
    Context ctx;
    for (const Frame &fr : frames)
    {
        if (fr.snapshot.empty())
        {
            std::printf("frame %u: no snapshot (%zu calls)\n", fr.index, fr.calls.size());
            continue;
        }
        const Mem m{fr.snapshot.data(), fr.snapshot.data() + Mem::kRamSize};
        uint32_t equal = 0, counts[kKindCount] = {};
        int diffs = 0;
        for (size_t i = 0; i < fr.calls.size(); ++i)
        {
            const std::string line = format(m, fr.calls[i], ctx);
            ++counts[fr.calls[i].kind];
            listingHash = Mem::hashBytes(reinterpret_cast<const uint8_t *>(line.data()), line.size()) ^ (listingHash * 16777619u);
            if (line == fr.gameLines[i])
                ++equal;
            else if (diffs++ < maxDiffs)
                std::printf("  diff %zu\n    game  : %s\n    reread: %s\n", i, fr.gameLines[i].c_str(), line.c_str());
            if (list)
                std::printf("%s\n", line.c_str());
            if (game)
                std::printf("game %s\n", fr.gameLines[i].c_str());
        }
        totalCalls += static_cast<uint32_t>(fr.calls.size());
        totalEqual += equal;
        std::printf("frame %u (VBlank %llu): %zu calls, %u lines equal to the game; cam %u, pipe %u, setup %u,"
                    " inst %u, mesh %u, im2d %u, upload %u\n",
                    fr.index, static_cast<unsigned long long>(fr.tick), fr.calls.size(), equal, counts[kCamBegin],
                    counts[kPipe], counts[kSetup], counts[kInstance], counts[kBridge],
                    counts[kIm2DLine] + counts[kIm2DTri] + counts[kIm2DPrim] + counts[kIm2DIdx], counts[kUpload]);
    }
    std::string checks;
    for (int i = 0; i < kCheckCount; ++i)
        if (ctx.total[i])
            checks += " " + std::string(kCheckNames[i]) + "=" + std::to_string(ctx.ok[i]) + "/" + std::to_string(ctx.total[i]);
    std::printf("checks%s\n", checks.c_str());
    std::printf("%zu frames, %u/%u lines equal to the game, listing %08x\n", frames.size(), totalEqual, totalCalls, listingHash);
    return totalEqual == totalCalls && ended ? 0 : 1;
}
