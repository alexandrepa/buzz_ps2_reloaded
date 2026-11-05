// buzz-native: texture uploads of RenderWare identified by their RwRaster (chantier 1, voie V14).
#pragma once

#include <atomic>
#include <cstdint>
#include <vector>

class PS2Runtime;

namespace buzz::rwraster
{
    // PS2X_RWRASTER=1: sky2 uploads a raster by a REF, on the GIF DMA chain, of the raster's memory block: an A+D
    // packet (TRXPOS, TRXREG, TRXDIR; BITBLTBUF comes before, from the texture cache) then the IMAGE packet of the
    // pixels, sometimes followed by the palette's. The block is keyed by (raster, version): the version changes
    // whenever the raster may change content (lock, unlock, create, destroy, set from an image). The first upload of a
    // key goes through, each IMAGE packet after a record marker (the GPU backend keeps its data, and the VRAM pages when
    // it covers whole pages); the next ones keep the A+D packets but send a replay marker in place of each IMAGE packet:
    // the backend restores the pages, or uploads the kept data when the destination changed. Otherwise nothing is
    // installed.
    void install(PS2Runtime &runtime);

    // the marker is a write of this GS register address (none there): bits 0-23 the record, 24-31 the operation
    constexpr uint8_t kMarkerReg = 0x7Eu;
    enum Op : uint32_t
    {
        kRecord = 1u, // after the transfer's setup: its data, which follow, are the record's
        kReplay = 2u, // after the transfer's setup, in place of the record's data
        kVerify = 3u, // PS2X_RWRASTER_VERIFY=1: the data follow anyway, compared with the record's
    };

    // set by the GS frontend when the GPU backend (which decodes the markers) is in use
    inline std::atomic<bool> g_backendReady{false};

    // GIF DMA chain walker (ps2_memory.cpp, EE thread) at each REF: true when the data are a raster's block, then
    // appended to out with their markers (replay: without the IMAGE data). capturing: a capture is armed (it keeps
    // the chain's sources, the uploads go as they are)
    inline bool (*g_gifRef)(uint32_t addr, uint32_t qwc, bool capturing, std::vector<uint8_t> &out) = nullptr;
}
