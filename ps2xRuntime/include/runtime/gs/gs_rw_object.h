#pragma once

#include <cstdint>
#include <cstring>

// buzz-native: a RenderWare GenericPER batch handed to the GS frontend as an object (vertices in the object space,
// matrix, lights and fog as parameters) instead of the GIF packet the VU1 program would kick (vu/rw_native.cpp,
// PS2X_RWOBJ). It travels as a valid GIF packet, so the arbiter, the GsFeeder queue and the GS captures carry it
// unchanged: one PACKED tag with EOP whose single register is NOP (the GS ignores its data), followed by:
//   RwObjectHeader, nLights * RwObjectLight, nVerts * RwObjectVertex
// The frontend recognises it by the tag and the magic, and draws the batch as the packet would (gs_frontend.cpp).
namespace rwobj
{
    constexpr uint32_t kMagic = 0x424f5752u; // "RWOB"
    constexpr uint16_t kVersion = 1u;
    enum Flags : uint16_t
    {
        FLit = 1u,  // colours are lit by the lights (base colour * nothing; scaled after the lights)
        FFog = 2u,  // XYZF2 fog from w (variant 608), else 0
    };
    enum LightType : uint32_t
    {
        LAmbient = 2u,
        LDirectional = 1u,
        LPoint = 128u,
    };

    struct alignas(16) RwObjectHeader
    {
        uint32_t magic, nVerts, nLights;
        uint16_t version, flags;
        uint64_t tagLo, tagHi;  // the batch's GIF tag (template q3fa, NLOOP = nVerts, EOP)
        float m[4][4];          // vf28..vf31: object -> clip rows (x, y, w lanes; z lane of m3 is the z scale)
        float off[4];           // vf2: screen offset (x, y, z)
        float scale[4];         // q3fb: colour scale applied after the lights
        float fog[4];           // q3f6.z (multiplier), q3f6.w (start): fog = clamp((w - start) * mul, 0, 255)
    };
    struct alignas(16) RwObjectLight
    {
        uint32_t type, pad[3];
        float colour[4];        // ambient: c * surf.x; directional / point: c * surf.z
        float vec[4];           // directional: direction (object space, negated); point: position, w = -1 / radius
    };
    struct alignas(16) RwObjectVertex
    {
        float pos[4];           // object space x, y, z
        float uv[4];
        float col[4];           // lit: base colour before the lights (unscaled); unlit: final colour
        float nrm[4];           // object space normal (lit only)
    };
    static_assert(sizeof(RwObjectHeader) == 144u && sizeof(RwObjectLight) == 48u && sizeof(RwObjectVertex) == 64u, "layout");

    inline uint32_t packetBytes(uint32_t nVerts, uint32_t nLights)
    {
        return 16u + static_cast<uint32_t>(sizeof(RwObjectHeader)) + nLights * static_cast<uint32_t>(sizeof(RwObjectLight)) +
               nVerts * static_cast<uint32_t>(sizeof(RwObjectVertex));
    }
    // the carrier tag: PACKED, NREG 1, REGS NOP, EOP, NLOOP = payload qwords
    inline void writeCarrierTag(uint8_t *packet, uint32_t bytes)
    {
        const uint64_t lo = static_cast<uint64_t>((bytes - 16u) / 16u) | (1ull << 15) | (1ull << 60);
        const uint64_t hi = 0xFull;
        std::memcpy(packet, &lo, 8);
        std::memcpy(packet + 8, &hi, 8);
    }
    inline const RwObjectHeader *match(const uint8_t *packet, uint32_t bytes)
    {
        if (bytes < 16u + sizeof(RwObjectHeader))
            return nullptr;
        uint64_t lo, hi;
        std::memcpy(&lo, packet, 8);
        std::memcpy(&hi, packet + 8, 8);
        if ((lo & ~0x7FFFull) != ((1ull << 15) | (1ull << 60)) || hi != 0xFull || (lo & 0x7FFFull) * 16u + 16u != bytes)
            return nullptr;
        const auto *h = reinterpret_cast<const RwObjectHeader *>(packet + 16);
        if (h->magic != kMagic || h->version != kVersion || packetBytes(h->nVerts, h->nLights) != bytes)
            return nullptr;
        return h;
    }
}
