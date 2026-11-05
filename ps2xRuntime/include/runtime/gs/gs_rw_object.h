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
// or, for a token (FMesh, PS2X_RWGPU=2), no vertices: those of a mesh read from the guest's PS2All instance data
// (rw/rw_hooks.cpp, found by g_findMesh), named by source and fetched by g_mesh where they are needed. A skinned token
// (FSkin, PS2X_RWSKIN=1) adds bones * RwObjectBone after the lights: its mesh's positions and normals are those before
// the skinning, blended here (or in rw/rw_render.cpp's shader) by the weights of g_meshSkin.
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
        FMesh = 4u, // token: the vertices are those of mesh source (unlit colours not yet scaled)
        FSkin = 8u, // with FMesh: positions and normals skinned by the bone palette (G3_SkinUvaPER, see skin())
        FClip = 16u, // the batch straddles the x / y planes of the clip volume (never its w planes: every vertex is in
                     // front): screen positions are not wrapped to the GS's 16 bits, the GPU or triangles() clips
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
        float fog[2];           // q3f6.z (multiplier), q3f6.w (start): fog = clamp((w - start) * mul, 0, 255)
        uint32_t source, bones; // FMesh: the mesh (rw_hooks' identifier, never 0); FSkin: RwObjectBone count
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
    // a bone of the palette, its 4 rows as in VU memory (G3_SkinUvaPER: 696 + index): x, y, z axes and translation
    struct alignas(16) RwObjectBone
    {
        float row[4][4];
    };
    constexpr uint32_t kMaxBones = 70u; // rows 696 to 975, below the lights (976)
    static_assert(sizeof(RwObjectHeader) == 144u && sizeof(RwObjectLight) == 48u && sizeof(RwObjectVertex) == 64u, "layout");

    inline uint32_t packetBytes(uint32_t nVerts, uint32_t nLights, uint16_t flags = 0, uint32_t bones = 0)
    {
        return 16u + static_cast<uint32_t>(sizeof(RwObjectHeader)) + nLights * static_cast<uint32_t>(sizeof(RwObjectLight)) +
               ((flags & FSkin) ? bones * static_cast<uint32_t>(sizeof(RwObjectBone)) : 0u) +
               ((flags & FMesh) ? 0u : nVerts * static_cast<uint32_t>(sizeof(RwObjectVertex)));
    }

    // the guest meshes (rw/rw_hooks.cpp, PS2X_RWGPU=2): the mesh whose batch has these positions, 0 if none
    // (any thread); and the vertices of a mesh (nullptr if unknown)
    inline uint32_t (*g_findMesh)(uint64_t xyzHash, uint32_t nVerts) = nullptr;
    inline const RwObjectVertex *(*g_mesh)(uint32_t source, uint32_t nVerts) = nullptr;
    // PS2X_RWSKIN=1: the skin field of a skinned mesh (4 words per vertex: the weights as the VU1 reads them, the bone's
    // row offset in the low 16 bits of each), nullptr if the mesh is not skinned; set: skinned tokens are wanted
    inline const float *(*g_meshSkin)(uint32_t source, uint32_t nVerts) = nullptr;

    // PS2X_RWGPU=3: in place of the DMA call of a mesh's instance data (rw/rw_hooks.cpp), the VIF gets only two codes:
    // ITOP (mesh & 0x3FF) and MSCAL (kTokenMscal | mesh >> 10, kTokenVerify: verify); no VU1 code lives there, so
    // rw_native takes it as the mesh's batches, drawn from the VU constants the setup and the bridge uploaded. A mesh's batches, in the order of its instance data: their token source, vertex count and
    // the bounds of their positions (nullptr if the mesh is unknown)
    struct MeshBatch
    {
        uint32_t source, nVerts;
        float lo[3], hi[3];
    };
    constexpr uint32_t kTokenMscal = 0x8000u, kTokenVerify = 0x4000u;
    inline const MeshBatch *(*g_meshBatches)(uint32_t mesh, uint32_t &count) = nullptr; // vertices: g_mesh
    // hash of the positions (x, y, z) of n vertices at stride bytes, a word at a time
    inline uint64_t xyzHash(const uint8_t *pos, uint32_t n, uint32_t stride)
    {
        uint64_t x = 0xCBF29CE484222325ull ^ n;
        for (uint32_t k = 0; k < n; ++k)
            for (uint32_t i = 0; i < 12u; i += 4u)
            {
                uint32_t w;
                std::memcpy(&w, pos + k * stride + i, 4);
                x = (x ^ w) * 0xFF51AFD7ED558CCDull;
                x ^= x >> 29;
            }
        return x;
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
        if (h->magic != kMagic || h->version != kVersion || packetBytes(h->nVerts, h->nLights, h->flags, h->bones) != bytes)
            return nullptr;
        return h;
    }
    // the vertices of an object as the GIF packet of its VU1 program would give them (lighting, projection, fog, then
    // the packet's fixed point: 1/16 pixel XY, integer Z), computed with plain floats; from vertex first on
    // the object's vertex data: in the packet, or the mesh of a token (nullptr when unknown)
    inline const uint8_t *vertexData(const uint8_t *packet, const RwObjectHeader &h)
    {
        if (h.flags & FMesh)
            return g_mesh ? reinterpret_cast<const uint8_t *>(g_mesh(h.source, h.nVerts)) : nullptr;
        return packet + 16u + sizeof(RwObjectHeader) + h.nLights * sizeof(RwObjectLight);
    }
    inline const RwObjectBone *bones(const uint8_t *packet, const RwObjectHeader &h)
    {
        return reinterpret_cast<const RwObjectBone *>(packet + 16u + sizeof(RwObjectHeader) + h.nLights * sizeof(RwObjectLight));
    }
    // G3_SkinUvaPER's skinning of a vertex (rw_native's skinGeneric, same order of operations): the rows of its 4 bones
    // blended by its weights from x to w, then position = row 3 + x * row 0 + y * row 1 + z * row 2 (normal: no row 3)
    inline void skin(const RwObjectBone *palette, const float w[4], RwObjectVertex &v, bool normal)
    {
        float rows[4][3];
        for (int r = 0; r < 4; ++r)
            for (int i = 0; i < 3; ++i)
            {
                float acc = 0.0f;
                for (int b = 0; b < 4; ++b)
                {
                    uint32_t raw;
                    std::memcpy(&raw, &w[b], 4);
                    const float x = palette[(raw & 0x3FFu) >> 2].row[r][i] * w[b];
                    acc = b ? acc + x : x;
                }
                rows[r][i] = acc;
            }
        float p[3], n[3];
        for (int i = 0; i < 3; ++i)
        {
            p[i] = rows[3][i] + rows[0][i] * v.pos[0] + rows[1][i] * v.pos[1] + rows[2][i] * v.pos[2];
            n[i] = rows[0][i] * v.nrm[0] + rows[1][i] * v.nrm[1] + rows[2][i] * v.nrm[2];
        }
        std::memcpy(v.pos, p, sizeof(p));
        if (normal)
            std::memcpy(v.nrm, n, sizeof(n));
    }

    inline void vertices(const uint8_t *packet, const RwObjectHeader &h, std::vector<GSVertex> &verts, uint32_t first = 0)
    {
        const uint8_t *at = packet + 16u + sizeof(RwObjectHeader);
        static thread_local std::vector<RwObjectLight> lights;
        lights.resize(h.nLights);
        if (h.nLights)
            std::memcpy(lights.data(), at, h.nLights * sizeof(RwObjectLight));
        at = vertexData(packet, h);
        const float *skinW = (h.flags & FSkin) && g_meshSkin ? g_meshSkin(h.source, h.nVerts) : nullptr;
        if ((h.flags & FSkin) && !skinW)
            at = nullptr;
        verts.resize(at && h.nVerts > first ? h.nVerts - first : 0u);
        if (!at)
            return;
        const bool lit = (h.flags & FLit) != 0u, fog = (h.flags & FFog) != 0u, scaleUnlit = !lit && (h.flags & FMesh);
        const auto toInt = [](float v, float scale)
        {
            const double s = static_cast<double>(v) * scale;
            return s >= 2147483647.0 ? INT32_MAX : s <= -2147483648.0 ? INT32_MIN : static_cast<int32_t>(s);
        };
        for (uint32_t k = first; k < h.nVerts; ++k)
        {
            RwObjectVertex in;
            std::memcpy(&in, at + k * sizeof(in), sizeof(in));
            if (skinW)
                skin(bones(packet, h), skinW + 4u * k, in, lit);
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
            else if (scaleUnlit)
                for (int i = 0; i < 4; ++i)
                    c[i] *= h.scale[i];
            float v[4];
            for (int i = 0; i < 4; ++i)
                v[i] = h.m[3][i] + h.m[0][i] * in.pos[0] + h.m[1][i] * in.pos[1] + h.m[2][i] * in.pos[2];
            const float q = v[3] != 0.0f ? 1.0f / v[3] : 3.4e38f;
            GSVertex &o = verts[k - first];
            if (h.flags & FClip)
            {
                o.x = static_cast<float>(toInt(v[0] * q + h.off[0], 16.0f)) / 16.0f;
                o.y = static_cast<float>(toInt(v[1] * q + h.off[1], 16.0f)) / 16.0f;
            }
            else
            {
                o.x = static_cast<float>(static_cast<uint16_t>(toInt(v[0] * q + h.off[0], 16.0f))) / 16.0f;
                o.y = static_cast<float>(static_cast<uint16_t>(toInt(v[1] * q + h.off[1], 16.0f))) / 16.0f;
            }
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
    // a token as the object it stands for (GS captures: replayable without the guest meshes); false if not a token
    // or its mesh is unknown
    inline bool expand(const uint8_t *packet, const RwObjectHeader &h, std::vector<uint8_t> &out)
    {
        const auto *v = (h.flags & FMesh) ? reinterpret_cast<const RwObjectVertex *>(vertexData(packet, h)) : nullptr;
        const float *skinW = (h.flags & FSkin) && g_meshSkin ? g_meshSkin(h.source, h.nVerts) : nullptr;
        if (!v || ((h.flags & FSkin) && !skinW))
            return false;
        RwObjectHeader e = h;
        e.flags = static_cast<uint16_t>(h.flags & ~(FMesh | FSkin));
        e.source = e.bones = 0;
        const uint32_t bytes = packetBytes(h.nVerts, h.nLights);
        out.resize(bytes);
        writeCarrierTag(out.data(), bytes);
        std::memcpy(out.data() + 16u, &e, sizeof(e));
        std::memcpy(out.data() + 16u + sizeof(e), packet + 16u + sizeof(h), h.nLights * sizeof(RwObjectLight));
        auto *o = reinterpret_cast<RwObjectVertex *>(out.data() + 16u + sizeof(e) + h.nLights * sizeof(RwObjectLight));
        const bool lit = (h.flags & FLit) != 0u;
        for (uint32_t k = 0; k < h.nVerts; ++k)
        {
            o[k] = v[k];
            if (skinW)
                skin(bones(packet, h), skinW + 4u * k, o[k], lit);
            if (!lit)
                for (int i = 0; i < 4; ++i)
                    o[k].col[i] *= h.scale[i];
        }
        return true;
    }

    // FClip: a triangle cut to the GS's coordinate range (screen space; every attribute is linear there, as the GS
    // interpolates them), as a fan appended to tris
    inline void clipTriangle(const GSVertex &a, const GSVertex &b, const GSVertex &c, std::vector<GSVertex> &tris)
    {
        GSVertex poly[2][10] = {{a, b, c}};
        int n = 3, cur = 0;
        const auto lerp = [](const GSVertex &p, const GSVertex &q, float t)
        {
            GSVertex o = p;
            const auto l = [t](float x, float y) { return x + (y - x) * t; };
            const auto l8 = [t](uint8_t x, uint8_t y) { return static_cast<uint8_t>(std::lround(x + (static_cast<float>(y) - x) * t)); };
            o.x = l(p.x, q.x), o.y = l(p.y, q.y), o.z = p.z + (q.z - p.z) * t;
            o.r = l8(p.r, q.r), o.g = l8(p.g, q.g), o.b = l8(p.b, q.b), o.a = l8(p.a, q.a), o.fog = l8(p.fog, q.fog);
            o.s = l(p.s, q.s), o.t = l(p.t, q.t), o.q = l(p.q, q.q);
            return o;
        };
        for (int plane = 0; plane < 4 && n >= 3; ++plane)
        {
            // x >= 0, x <= 4095.9375, y >= 0, y <= 4095.9375
            const auto dist = [plane](const GSVertex &v) { const float c = plane < 2 ? v.x : v.y; return (plane & 1) ? 4095.9375f - c : c; };
            int m = 0;
            for (int i = 0; i < n; ++i)
            {
                const GSVertex &p = poly[cur][i], &q = poly[cur][(i + 1) % n];
                const float dp = dist(p), dq = dist(q);
                if (dp >= 0.0f)
                    poly[cur ^ 1][m++] = p;
                if ((dp >= 0.0f) != (dq >= 0.0f))
                    poly[cur ^ 1][m++] = lerp(p, q, dp / (dp - dq));
            }
            n = m, cur ^= 1;
        }
        for (int i = 2; i < n; ++i)
        {
            tris.push_back(poly[cur][0]);
            tris.push_back(poly[cur][i - 1]);
            tris.push_back(poly[cur][i]);
        }
    }

    // the triangles of the object's primitive (list, strip, fan) appended to tris
    inline void triangles(const RwObjectHeader &h, const std::vector<GSVertex> &verts, std::vector<GSVertex> &tris)
    {
        const uint32_t type = static_cast<uint32_t>(h.tagLo >> 47) & 7u, n = static_cast<uint32_t>(verts.size());
        const auto inside = [](const GSVertex &v) { return v.x >= 0.0f && v.x < 4096.0f && v.y >= 0.0f && v.y < 4096.0f; };
        for (uint32_t k = 2; k < n; k += type == GS_PRIM_TRIANGLE ? 3u : 1u)
        {
            const GSVertex &a = verts[type == GS_PRIM_TRIFAN ? 0u : k - 2u], &b = verts[k - 1u], &c = verts[k];
            if ((h.flags & FClip) && !(inside(a) && inside(b) && inside(c)))
            {
                clipTriangle(a, b, c, tris);
                continue;
            }
            tris.push_back(a);
            tris.push_back(b);
            tris.push_back(c);
        }
    }
    // optional replacement of vertices() (the frontend's thread, GPU context current): true when it filled verts
    inline bool (*g_vertexStage)(const uint8_t *packet, const RwObjectHeader &h, std::vector<GSVertex> &verts) = nullptr;
}
