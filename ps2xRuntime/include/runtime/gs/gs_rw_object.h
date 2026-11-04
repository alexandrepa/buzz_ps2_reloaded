#pragma once

#include "runtime/gs/gs_types.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

// buzz-native: a RenderWare GenericPER batch handed to the GS frontend as an object (vertices in the object space,
// matrix, lights and fog as parameters) instead of the GIF packet the VU1 program would kick (vu/rw_native.cpp,
// PS2X_RWOBJ). It travels as a valid GIF packet, so the arbiter, the GsFeeder queue and the GS captures carry it
// unchanged: one PACKED tag with EOP whose single register is NOP (the GS ignores its data), followed by:
//   RwObjectHeader, nLights * RwObjectLight, nVerts * RwObjectVertex
// The frontend recognises it by the tag and the magic, and draws the batch as the packet would (gs_frontend.cpp): the
// vertex stage below (on the CPU) or g_vertexStage (the GPU one of rw/rw_render.cpp, tools/rwcap/rwrender).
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
    // the vertices of an object as the GIF packet of its VU1 program would give them (lighting, projection, fog, then
    // the packet's fixed point: 1/16 pixel XY, integer Z), computed with plain floats; from vertex first on
    inline void vertices(const uint8_t *packet, const RwObjectHeader &h, std::vector<GSVertex> &verts, uint32_t first = 0)
    {
        const uint8_t *at = packet + 16u + sizeof(RwObjectHeader);
        static thread_local std::vector<RwObjectLight> lights;
        lights.resize(h.nLights);
        if (h.nLights)
            std::memcpy(lights.data(), at, h.nLights * sizeof(RwObjectLight));
        at += h.nLights * sizeof(RwObjectLight);
        verts.resize(h.nVerts > first ? h.nVerts - first : 0u);
        const bool lit = (h.flags & FLit) != 0u, fog = (h.flags & FFog) != 0u;
        const auto toInt = [](float v, float scale)
        {
            const double s = static_cast<double>(v) * scale;
            return s >= 2147483647.0 ? INT32_MAX : s <= -2147483648.0 ? INT32_MIN : static_cast<int32_t>(s);
        };
        for (uint32_t k = first; k < h.nVerts; ++k)
        {
            RwObjectVertex in;
            std::memcpy(&in, at + k * sizeof(in), sizeof(in));
            float c[4] = {in.col[0], in.col[1], in.col[2], in.col[3]};
            if (lit)
            {
                for (const RwObjectLight &l : lights)
                {
                    if (l.type == LAmbient)
                    {
                        for (int i = 0; i < 3; ++i)
                            c[i] += l.colour[i];
                    }
                    else if (l.type == LDirectional)
                    {
                        const float d = std::max(in.nrm[0] * l.vec[0] + in.nrm[1] * l.vec[1] + in.nrm[2] * l.vec[2], 0.0f);
                        for (int i = 0; i < 3; ++i)
                            c[i] += l.colour[i] * d;
                    }
                    else if (l.type == LPoint)
                    {
                        const float L[3] = {l.vec[0] - in.pos[0], l.vec[1] - in.pos[1], l.vec[2] - in.pos[2]};
                        const float d2 = L[0] * L[0] + L[1] * L[1] + L[2] * L[2];
                        const float d = std::max(L[0] * in.nrm[0] + L[1] * in.nrm[1] + L[2] * in.nrm[2], 0.0f);
                        const float att = (d2 > 0.0f ? 1.0f / std::sqrt(d2) : 3.4e38f) + l.vec[3];
                        for (int i = 0; i < 3; ++i)
                            c[i] = std::max(c[i] + l.colour[i] * d * att, c[i]);
                    }
                }
                for (int i = 0; i < 4; ++i)
                    c[i] = std::min(c[i], 255.0f) * h.scale[i];
            }
            float v[4];
            for (int i = 0; i < 4; ++i)
                v[i] = h.m[3][i] + h.m[0][i] * in.pos[0] + h.m[1][i] * in.pos[1] + h.m[2][i] * in.pos[2];
            const float q = v[3] != 0.0f ? 1.0f / v[3] : 3.4e38f;
            GSVertex &o = verts[k - first];
            o.x = static_cast<float>(static_cast<uint16_t>(toInt(v[0] * q + h.off[0], 16.0f))) / 16.0f;
            o.y = static_cast<float>(static_cast<uint16_t>(toInt(v[1] * q + h.off[1], 16.0f))) / 16.0f;
            o.z = static_cast<double>((static_cast<uint32_t>(toInt(h.m[3][2] * q + h.off[2], 16.0f)) >> 4) & 0xFFFFFFu);
            const float f = fog ? std::min(std::max((v[3] - h.fog[1]) * h.fog[0], 0.0f), 255.0f) : 0.0f;
            o.fog = static_cast<uint8_t>(static_cast<uint32_t>(toInt(f, 16.0f)) >> 4);
            o.r = static_cast<uint8_t>(toInt(c[0], 1.0f));
            o.g = static_cast<uint8_t>(toInt(c[1], 1.0f));
            o.b = static_cast<uint8_t>(toInt(c[2], 1.0f));
            o.a = static_cast<uint8_t>(toInt(c[3], 1.0f));
            o.s = in.uv[0] * q;
            o.t = in.uv[1] * q;
            o.q = q != 0.0f ? q : 1.0f;
        }
    }
    // the triangles of the object's primitive (list, strip, fan) appended to tris
    inline void triangles(const RwObjectHeader &h, const std::vector<GSVertex> &verts, std::vector<GSVertex> &tris)
    {
        const uint32_t type = static_cast<uint32_t>(h.tagLo >> 47) & 7u, n = static_cast<uint32_t>(verts.size());
        for (uint32_t k = 2; k < n; k += type == GS_PRIM_TRIANGLE ? 3u : 1u)
        {
            tris.push_back(verts[type == GS_PRIM_TRIFAN ? 0u : k - 2u]);
            tris.push_back(verts[k - 1u]);
            tris.push_back(verts[k]);
        }
    }
    // optional replacement of vertices() (the frontend's thread, GPU context current): true when it filled verts
    inline bool (*g_vertexStage)(const uint8_t *packet, const RwObjectHeader &h, std::vector<GSVertex> &verts) = nullptr;
}
