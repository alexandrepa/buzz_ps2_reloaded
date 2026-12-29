// Host -> local image transfers (GSCpuBackend::UploadImageNow): random formats, rectangles and packet sizes; every
// pixel read back where the transfer order puts it (x = dsax + i % rrw, y = dsay + i / rrw).
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

int main()
{
    std::vector<uint8_t> vram(4u * 1024u * 1024u, 0u);
    GSCpuBackend backend;
    backend.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
    std::mt19937 rng(1234u);
    const uint8_t formats[] = {GS_PSM_CT32, GS_PSM_CT24, GS_PSM_CT16, GS_PSM_CT16S, GS_PSM_T8, GS_PSM_T4};
    uint32_t transfers = 0, pixels = 0, bad = 0;
    for (int trial = 0; trial < 600; ++trial)
    {
        const uint8_t psm = formats[rng() % 6u];
        GSTransferCommand command{};
        command.direction = 0u;
        command.bitbltbuf.dpsm = psm;
        command.bitbltbuf.dbw = static_cast<uint8_t>(2u + rng() % 9u); // 128-640 pixels
        command.bitbltbuf.dbp = (rng() % 64u) * 32u;
        const uint32_t width = command.bitbltbuf.dbw * 64u;
        command.trxreg.rrw = static_cast<uint16_t>(1u + rng() % std::min(width, 200u));
        if (psm == GS_PSM_T4 && (command.trxreg.rrw & 1u))
            ++command.trxreg.rrw;
        command.trxreg.rrh = static_cast<uint16_t>(1u + rng() % 40u);
        command.trxpos.dsax = static_cast<uint16_t>(rng() % (width - command.trxreg.rrw + 1u));
        command.trxpos.dsay = static_cast<uint16_t>(rng() % 64u);
        const uint32_t total = command.trxreg.rrw * command.trxreg.rrh;
        const uint32_t bytes = psm == GS_PSM_CT32 ? total * 4u : psm == GS_PSM_CT24 ? total * 3u
                             : psm == GS_PSM_T8 ? total : psm == GS_PSM_T4 ? (total + 1u) / 2u : total * 2u;
        std::vector<uint8_t> data((bytes + 15u) & ~15u);
        for (uint8_t &b : data)
            b = static_cast<uint8_t>(rng());
        const bool wholePackets = std::getenv("WHOLE") != nullptr;
        backend.BeginTransfer(command);
        for (uint32_t at = 0; at < data.size();)
        {
            const uint32_t chunk = std::min<uint32_t>(static_cast<uint32_t>(data.size()) - at, wholePackets ? 0xFFFFFFFFu : 16u * (1u + rng() % 12u));
            backend.UploadImage(data.data() + at, chunk);
            at += chunk;
        }
        backend.Flush();
        for (uint32_t i = 0; i < total; ++i)
        {
            const uint32_t x = command.trxpos.dsax + i % command.trxreg.rrw, y = command.trxpos.dsay + i / command.trxreg.rrw;
            uint32_t expected, mask;
            switch (psm)
            {
            case GS_PSM_CT32: expected = data[i * 4] | data[i * 4 + 1] << 8 | data[i * 4 + 2] << 16 | uint32_t(data[i * 4 + 3]) << 24; mask = ~0u; break;
            case GS_PSM_CT24: expected = data[i * 3] | data[i * 3 + 1] << 8 | data[i * 3 + 2] << 16; mask = 0xFFFFFFu; break;
            case GS_PSM_T8: expected = data[i]; mask = 0xFFu; break;
            case GS_PSM_T4: expected = (data[i / 2] >> ((i & 1u) * 4u)) & 15u; mask = 15u; break;
            default: expected = data[i * 2] | data[i * 2 + 1] << 8; mask = 0xFFFFu; break;
            }
            const uint32_t got = backend.ReadVram(psm, command.bitbltbuf.dbp, command.bitbltbuf.dbw, x, y) & mask;
            if (got != expected && bad++ < 5u)
                std::printf("psm=%u rect %ux%u at (%u,%u) pixel %u: got %x expected %x\n", psm, command.trxreg.rrw,
                            command.trxreg.rrh, command.trxpos.dsax, command.trxpos.dsay, i, got, expected);
        }
        ++transfers;
        pixels += total;
    }
    std::printf("GS host->local uploads: %u transfers, %u pixels, %u wrong: %s\n", transfers, pixels, bad, bad ? "FAIL" : "ok");
    return bad ? 1 : 0;
}
