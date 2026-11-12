#pragma once

#include "runtime/gs/gs_types.h"

#include <algorithm>
#include <atomic>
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
// the skinning, blended here (or in rw/rw_render.cpp's shader) by the weights of g_meshSkin. An environment map pass
// (FEnv, G3_GemGenericPER's second pass, PS2X_RWGEM=1) adds one RwObjectEnv after the lights and bones; a batch that
// crosses a w plane (FNear, PS2X_RWNEAR=1) one RwObjectPlanes after that; G3_UvaPER's UV transform (FUva,
// PS2X_RWUVA=1) one RwObjectUva after that; a G3xd pass (FXd, A4DSkinGenericPER / A4DSkinGemPER, PS2X_RWXD=1) one
// RwObjectXd after that; a G3xd batch of the culling variant that straddles its volume (FXdCull, PS2X_RWVU0=1) one
// RwObjectXdCull after that.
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
        FEnv = 32u,  // G3_GemGenericPER's environment map pass (rw_native's runGemNative): ST from the object space
                     // normal by the RwObjectEnv rows, colour = min(lit colour * row 2.w, 255) (alpha kept)
        FNear = 64u, // with FClip: some vertices are outside the w planes (near, far) of the clip volume, as the VU1's
                     // test |a * w + b| <= w (RwObjectPlanes): the GPU (gl_ClipDistance) or triangles() cuts them in w
        FUva = 128u, // G3_UvaPER's UV pass: uv = row 2 + row 0 * u + row 1 * v (RwObjectUva) on the mesh's UVs
        FXd = 256u,  // a G3xd pass (rw_native's xdGenericPass2 / xdGemPass2): with FSkin, the palette of rows 721 + offset
                     // and the bone count of xdSkin(); A4D lighting (RwObjectXd), z from rows 2 and 3, XYZF's F and the
                     // strip's ADC from the position's raw w (pos[3] of the vertex, rw_mesh's Xd layout)
        FXdEnv = 512u, // with FXd: A4DSkinGemPER's environment map pass (RwObjectXd's env rows)
        FXdCull = 1024u, // with FXd: the culling variant (vi12) of a batch that straddles its clip volume: no triangle
                         // with a vertex out of it (RwObjectXdCull), as the VU1's ADC; the GPU (gl_ClipDistance) or triangles()
        FSkinInline = 2048u, // with FSkin, without FMesh: the vertices are in the packet, followed by their weights (4 words
                             // each, as g_meshSkin's): a G3xd batch whose mesh the registry does not hold (PS2X_RWVU0=2)
        FPalette = 4096u,    // with FSkin (PS2X_RWXDPAL=1): one RwObjectPaletteRef in place of the bones, which are those
                             // of a palette registered once for the object's tokens (registerPalette)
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
    // FEnv: Gem's rows q963..q966 as in VU memory: st = ((row 0 * n.x + row 1 * n.y + row 2 * n.z) - row 3).xy *
    // -row 3.zw (then * q as the other STs), the colour scale in row 2.w
    struct alignas(16) RwObjectEnv
    {
        float row[4][4];
    };
    // FNear: the VU1's w-plane test of a clip-space vertex, |a * w + b| <= w (a = q3fe.z, b = q3fd.z)
    struct alignas(16) RwObjectPlanes
    {
        float a, b, pad[2];
    };
    // FUva: G3_UvaPER's rows q956..q958 as in VU memory (x, y lanes)
    struct alignas(16) RwObjectUva
    {
        float row[3][4];
    };
    // FXd: the A4D lighting of the G3xd passes, in 1/128 steps of the colour (the VU1 keeps it in floats biased by
    // 65536, whose low 8 bits the GS takes): colour = min(base + sum over the 4 lights of floor(-light * min(N.L, 0)),
    // cap), N.L of light l = rows[0][l] * n.x + rows[1][l] * n.y + rows[2][l] * n.z; byte = colour & 255. FXdEnv: U =
    // n.envU.xyz - envU.w, V = n.envV.xyz - envV.w, ST = (U, V) * q, colour = min(floor(envK + base colour * envA), cap)
    struct alignas(16) RwObjectXd
    {
        float base[4];      // vf20 - 65536, times 128
        float light[4][4];  // per light, its colour row (q996 + l, times c.z) times 128
        float cap[4];       // vf19 - 65536, times 128
        float rows[3][4];   // q1004..q1006
        float envU[4], envV[4];
        float envK[4];
        float envA;
        uint32_t maxBones;  // xdSkin's bone count (row 724's flags)
        uint32_t pad[2];
    };
    // FXdCull: the clip volume of the G3xd culling variant on the projected position v (rows m): a vertex is out when
    // |sx * v.x| > |v.w|, |sy * v.y| > |v.w| or |a * v.w + b| > |v.w| (q1021.y, q1022.y, q1022.z, q1021.z)
    struct alignas(16) RwObjectXdCull
    {
        float sx, sy, a, b;
    };
    static_assert(sizeof(RwObjectHeader) == 144u && sizeof(RwObjectLight) == 48u && sizeof(RwObjectVertex) == 64u, "layout");

    // PS2X_RWXDPAL=1 (chantier 2): the bone palettes the tokens with FPalette name, registered by who builds the
    // tokens (vu/rw_native.cpp) and read where they are drawn, as the meshes of g_mesh: a ring, a palette stays until
    // kPaletteSlots others were registered (an object's tokens share one; a few per image)
    constexpr uint32_t kPaletteSlots = 1024u, kPaletteBones = 65u; // rows 721 to 981
    struct RwObjectPaletteRef
    {
        uint32_t id, pad[3];
    };
    struct PaletteSlot
    {
        std::atomic<uint32_t> id{0u};
        RwObjectBone bones[kPaletteBones];
    };
    inline PaletteSlot g_palettes[kPaletteSlots];
    inline std::atomic<uint32_t> g_paletteNext{0u};
    inline std::atomic<uint64_t> g_paletteMissed{0u};
    inline uint32_t registerPalette(const void *bones, uint32_t count)
    {
        uint32_t id = g_paletteNext.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (id == 0u)
            id = g_paletteNext.fetch_add(1u, std::memory_order_relaxed) + 1u;
        PaletteSlot &slot = g_palettes[id % kPaletteSlots];
        slot.id.store(0u, std::memory_order_release);
        std::memcpy(slot.bones, bones, std::min(count, kPaletteBones) * sizeof(RwObjectBone));
        slot.id.store(id, std::memory_order_release);
        return id;
    }
    // the bytes the bones of a skinned object take in its packet
    inline uint32_t boneBytes(uint16_t flags, uint32_t bones)
    {
        return !(flags & FSkin) ? 0u : (flags & FPalette) ? static_cast<uint32_t>(sizeof(RwObjectPaletteRef)) : bones * static_cast<uint32_t>(sizeof(RwObjectBone));
    }

    inline uint32_t packetBytes(uint32_t nVerts, uint32_t nLights, uint16_t flags = 0, uint32_t bones = 0)
    {
        return 16u + static_cast<uint32_t>(sizeof(RwObjectHeader)) + nLights * static_cast<uint32_t>(sizeof(RwObjectLight)) +
               boneBytes(flags, bones) +
               ((flags & FEnv) ? static_cast<uint32_t>(sizeof(RwObjectEnv)) : 0u) +
               ((flags & FNear) ? static_cast<uint32_t>(sizeof(RwObjectPlanes)) : 0u) +
               ((flags & FUva) ? static_cast<uint32_t>(sizeof(RwObjectUva)) : 0u) +
               ((flags & FXd) ? static_cast<uint32_t>(sizeof(RwObjectXd)) : 0u) +
               ((flags & FXdCull) ? static_cast<uint32_t>(sizeof(RwObjectXdCull)) : 0u) +
               ((flags & FMesh) ? 0u : nVerts * static_cast<uint32_t>(sizeof(RwObjectVertex))) + ((flags & FSkinInline) ? 16u * nVerts : 0u);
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
        uint32_t mscal = ~0u; // the batch starts the program (MSCAL / MSCALF at this address, the G3xd setup), else ~0u
    };
    constexpr uint32_t kTokenMscal = 0x8000u, kTokenVerify = 0x4000u;
    inline const MeshBatch *(*g_meshBatches)(uint32_t mesh, uint32_t &count) = nullptr; // vertices: g_mesh
    // PS2X_RWDIRECT_VERIFY=1 (chantier 2, étape N): the VU constants of the G3xd object whose marker is mesh, as
    // rw/rw_hooks.cpp computes them from the RenderWare structures at its bridge callback: the number of bones (a
    // word, then 3 of padding) and the rows kXdShadowFirst..1023 of VU memory; false when it has none for this mesh
    constexpr uint32_t kXdShadowFirst = 721u;
    inline bool (*g_xdShadow)(uint32_t mesh, std::vector<uint8_t> &rows) = nullptr;
    // PS2X_RWDIRECT: vu/rw_native.cpp's planner of a G3xd mesh's batches on the GameThread (see xdDirectPlan there): d,
    // 1024 rows of VU memory; state, 128 bytes aligned on 16 kept between calls; packets, a word of size before each
    inline bool (*g_xdDirectPlan)(uint8_t *d, uint32_t mesh, bool gem, void *state, std::vector<uint8_t> &packets) = nullptr;
    // PS2X_RWDIRECT=1: a marker whose mesh has kDirectMesh set stands for the packets rw_hooks planned at the bridge
    // call (the rest of the mesh field: their slot); false when the slot was reused since
    constexpr uint32_t kDirectMesh = 0x800000u;
    inline bool (*g_xdDirectFetch)(uint32_t slot, std::vector<uint8_t> &packets) = nullptr;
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
    // a group of GIF packets sent as one (rw_native's A4DSkinGemPER tokens, one XGKICK of the VU1 program: registers,
    // base pass, registers, environment map pass): a NOP carrier of one qword "RWGR", then the packets, each ending
    // at its EOP; the frontend processes them in turn. groupBytes: of n packets of bytes[i]
    constexpr uint32_t kGroupMagic = 0x52475752u; // "RWGR"
    inline void writeGroupHeader(uint8_t *packet)
    {
        writeCarrierTag(packet, 32u);
        const uint32_t q[4] = {kGroupMagic, 0u, 0u, 0u};
        std::memcpy(packet + 16, q, 16);
    }
    inline bool isGroup(const uint8_t *packet, uint32_t bytes)
    {
        if (bytes < 48u)
            return false;
        uint64_t lo, hi;
        uint32_t magic;
        std::memcpy(&lo, packet, 8), std::memcpy(&hi, packet + 8, 8), std::memcpy(&magic, packet + 16, 4);
        return lo == (1ull | (1ull << 15) | (1ull << 60)) && hi == 0xFull && magic == kGroupMagic;
    }
    // bytes of the GIF packet at data (its tags up to EOP), at most max; 0 if malformed
    inline uint32_t gifPacketBytes(const uint8_t *data, uint32_t max)
    {
        uint32_t at = 0;
        while (at + 16u <= max)
        {
            uint64_t lo;
            std::memcpy(&lo, data + at, 8);
            const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu), flg = static_cast<uint32_t>((lo >> 58) & 3u);
            const uint32_t nreg = ((lo >> 60) & 0xFu) ? static_cast<uint32_t>((lo >> 60) & 0xFu) : 16u;
            at += 16u * (1u + (flg == 0u ? nloop * nreg : flg == 1u ? (nloop * nreg + 1u) / 2u : nloop));
            if ((lo >> 15) & 1u)
                return at <= max ? at : 0u;
        }
        return 0u;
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
        return packet + 16u + sizeof(RwObjectHeader) + h.nLights * sizeof(RwObjectLight) + boneBytes(h.flags, h.bones) +
               ((h.flags & FEnv) ? sizeof(RwObjectEnv) : 0u) +
               ((h.flags & FNear) ? sizeof(RwObjectPlanes) : 0u) + ((h.flags & FUva) ? sizeof(RwObjectUva) : 0u) +
               ((h.flags & FXd) ? sizeof(RwObjectXd) : 0u) + ((h.flags & FXdCull) ? sizeof(RwObjectXdCull) : 0u);
    }
    // FSkin: the weights of the vertices (the packet's with FSkinInline, else the mesh's; nullptr when unknown)
    inline const float *skinWeights(const uint8_t *packet, const RwObjectHeader &h)
    {
        if (!(h.flags & FSkin))
            return nullptr;
        if (h.flags & FSkinInline)
            return (h.flags & FMesh) ? nullptr : reinterpret_cast<const float *>(vertexData(packet, h) + h.nVerts * sizeof(RwObjectVertex));
        return g_meshSkin ? g_meshSkin(h.source, h.nVerts) : nullptr;
    }
    inline const RwObjectBone *bones(const uint8_t *packet, const RwObjectHeader &h)
    {
        if (h.flags & FPalette) // the object's registered palette; gone from the ring (never seen): no bones
        {
            static const RwObjectBone s_none[kPaletteBones]{};
            const auto *ref = reinterpret_cast<const RwObjectPaletteRef *>(packet + 16u + sizeof(RwObjectHeader) + h.nLights * sizeof(RwObjectLight));
            const PaletteSlot &slot = g_palettes[ref->id % kPaletteSlots];
            if (slot.id.load(std::memory_order_acquire) == ref->id)
                return slot.bones;
            g_paletteMissed.fetch_add(1u, std::memory_order_relaxed);
            return s_none;
        }
        return reinterpret_cast<const RwObjectBone *>(packet + 16u + sizeof(RwObjectHeader) + h.nLights * sizeof(RwObjectLight));
    }
    // FEnv: the environment rows (nullptr without the flag)
    inline const RwObjectEnv *env(const uint8_t *packet, const RwObjectHeader &h)
    {
        if (!(h.flags & FEnv))
            return nullptr;
        return reinterpret_cast<const RwObjectEnv *>(packet + 16u + sizeof(RwObjectHeader) + h.nLights * sizeof(RwObjectLight) +
                                                     boneBytes(h.flags, h.bones));
    }
    // FNear: the w-plane test (nullptr without the flag)
    inline const RwObjectPlanes *planes(const uint8_t *packet, const RwObjectHeader &h)
    {
        if (!(h.flags & FNear))
            return nullptr;
        return reinterpret_cast<const RwObjectPlanes *>(packet + 16u + sizeof(RwObjectHeader) + h.nLights * sizeof(RwObjectLight) +
                                                        boneBytes(h.flags, h.bones) +
                                                        ((h.flags & FEnv) ? sizeof(RwObjectEnv) : 0u));
    }
    // FUva: the UV transform (nullptr without the flag)
    inline const RwObjectUva *uva(const uint8_t *packet, const RwObjectHeader &h)
    {
        if (!(h.flags & FUva))
            return nullptr;
        return reinterpret_cast<const RwObjectUva *>(packet + 16u + sizeof(RwObjectHeader) + h.nLights * sizeof(RwObjectLight) +
                                                     boneBytes(h.flags, h.bones) +
                                                     ((h.flags & FEnv) ? sizeof(RwObjectEnv) : 0u) + ((h.flags & FNear) ? sizeof(RwObjectPlanes) : 0u));
    }
    // FXd: the G3xd pass's constants (nullptr without the flag)
    inline const RwObjectXd *xd(const uint8_t *packet, const RwObjectHeader &h)
    {
        if (!(h.flags & FXd))
            return nullptr;
        return reinterpret_cast<const RwObjectXd *>(packet + 16u + sizeof(RwObjectHeader) + h.nLights * sizeof(RwObjectLight) +
                                                    boneBytes(h.flags, h.bones) +
                                                    ((h.flags & FEnv) ? sizeof(RwObjectEnv) : 0u) + ((h.flags & FNear) ? sizeof(RwObjectPlanes) : 0u) +
                                                    ((h.flags & FUva) ? sizeof(RwObjectUva) : 0u));
    }
    // FXdCull: the culling variant's volume (nullptr without the flag)
    inline const RwObjectXdCull *xdCull(const uint8_t *packet, const RwObjectHeader &h)
    {
        const RwObjectXd *x = (h.flags & FXdCull) ? xd(packet, h) : nullptr;
        return x ? reinterpret_cast<const RwObjectXdCull *>(x + 1) : nullptr;
    }
    // FXdCull: a projected position out of the volume
    inline bool xdOut(const RwObjectXdCull &c, const float v[4])
    {
        const float w = std::fabs(v[3]);
        return std::fabs(c.sx * v[0]) > w || std::fabs(c.sy * v[1]) > w || std::fabs(c.a * v[3] + c.b) > w;
    }
    // the bone count the G3xd skinning pass (rw_native's skinPass) uses for a vertex: maxBones for the batch's first,
    // else the highest bone after the first whose offset (low 16 bits of its weight) is not 0, at most maxBones
    inline int xdBones(const float w[4], uint32_t maxBones, bool first)
    {
        if (first)
            return static_cast<int>(maxBones);
        for (int b = static_cast<int>(maxBones); b > 1; --b)
        {
            uint32_t raw;
            std::memcpy(&raw, &w[b - 1], 4);
            if (raw & 0xFFFFu)
                return b;
        }
        return 1;
    }
    // the G3xd skinning of a vertex (rw_native's skinPass, same order of operations): one bone as is, else the
    // rows of its bones blended by their weights from the last to the first
    inline void xdSkin(const RwObjectBone *palette, const float w[4], uint32_t maxBones, bool first, RwObjectVertex &v)
    {
        const int nb = xdBones(w, maxBones, first);
        const auto bone = [&](int b) -> const RwObjectBone &
        {
            uint32_t raw;
            std::memcpy(&raw, &w[b], 4);
            return palette[(raw & 0x3FFu) >> 2];
        };
        float rows[4][3];
        for (int r = 0; r < 4; ++r)
            for (int i = 0; i < 3; ++i)
            {
                if (nb == 1)
                {
                    rows[r][i] = bone(0).row[r][i];
                    continue;
                }
                float acc = bone(nb - 1).row[r][i] * w[nb - 1];
                for (int b = nb - 2; b >= 1; --b)
                    acc = bone(b).row[r][i] * w[b] + acc;
                rows[r][i] = bone(0).row[r][i] * w[0] + acc;
            }
        float p[3], n[3];
        for (int i = 0; i < 3; ++i)
        {
            p[i] = ((rows[3][i] + rows[0][i] * v.pos[0]) + rows[1][i] * v.pos[1]) + rows[2][i] * v.pos[2];
            n[i] = (rows[0][i] * v.nrm[0] + rows[1][i] * v.nrm[1]) + rows[2][i] * v.nrm[2];
        }
        std::memcpy(v.pos, p, sizeof(p));
        std::memcpy(v.nrm, n, sizeof(n));
    }
    // FXd: a vertex's raw w (the strip's ADC in bit 15, XYZF's F in bits 4..11)
    inline uint32_t xdW(const RwObjectVertex &v)
    {
        uint32_t w;
        std::memcpy(&w, &v.pos[3], 4);
        return w;
    }
    // FXd: the colour lanes of a vertex in 1/128 steps (RwObjectXd), base pass and environment map pass
    inline void xdColour(const RwObjectXd &x, const float n[3], float base[4], float envColour[4])
    {
        float dots[4];
        for (int l = 0; l < 4; ++l)
            dots[l] = std::min((x.rows[0][l] * n[0] + x.rows[1][l] * n[1]) + x.rows[2][l] * n[2], 0.0f);
        for (int i = 0; i < 4; ++i)
        {
            float c = x.base[i];
            for (int l = 0; l < 4; ++l)
                c += std::floor(-x.light[l][i] * dots[l]);
            base[i] = std::min(c, x.cap[i]);
            envColour[i] = std::min(std::floor(x.envK[i] + base[i] * x.envA), x.cap[i]);
        }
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
        const float *skinW = skinWeights(packet, h);
        if ((h.flags & FSkin) && !skinW)
            at = nullptr;
        verts.resize(at && h.nVerts > first ? h.nVerts - first : 0u);
        if (!at)
            return;
        const bool lit = (h.flags & FLit) != 0u, fog = (h.flags & FFog) != 0u, scaleUnlit = !lit && (h.flags & FMesh);
        const RwObjectEnv *ev = env(packet, h);
        const RwObjectPlanes *wp = planes(packet, h);
        const RwObjectUva *ua = uva(packet, h);
        const RwObjectXd *xp = xd(packet, h);
        const auto toInt = [](float v, float scale)
        {
            const double s = static_cast<double>(v) * scale;
            return s >= 2147483647.0 ? INT32_MAX : s <= -2147483648.0 ? INT32_MIN : static_cast<int32_t>(s);
        };
        for (uint32_t k = first; k < h.nVerts && xp; ++k)
        {
            // FXd (rw_native's xdGenericPass2 / xdGemPass2)
            RwObjectVertex in;
            std::memcpy(&in, at + k * sizeof(in), sizeof(in));
            if (skinW)
                xdSkin(bones(packet, h), skinW + 4u * k, xp->maxBones, k == 0u, in);
            float base[4], envColour[4];
            xdColour(*xp, in.nrm, base, envColour);
            const bool envPass = (h.flags & FXdEnv) != 0u;
            const float *c = envPass ? envColour : base;
            float v[4];
            for (int i = 0; i < 4; ++i)
                v[i] = ((h.m[3][i] + h.m[0][i] * in.pos[0]) + h.m[1][i] * in.pos[1]) + h.m[2][i] * in.pos[2];
            v[2] = h.m[3][2] + h.m[2][2] * in.pos[2];
            const float q = v[3] != 0.0f ? 1.0f / v[3] : 3.4e38f;
            GSVertex &o = verts[k - first];
            o.x = static_cast<float>(static_cast<uint16_t>(toInt(v[0] * q + h.off[0], 16.0f))) / 16.0f;
            o.y = static_cast<float>(static_cast<uint16_t>(toInt(v[1] * q + h.off[1], 16.0f))) / 16.0f;
            o.z = static_cast<double>((static_cast<uint32_t>(toInt(v[2] * q + h.off[2], 16.0f)) >> 4) & 0xFFFFFFu);
            o.fog = static_cast<uint8_t>((xdW(in) >> 4) & 0xFFu);
            o.r = static_cast<uint8_t>(toInt(c[0], 1.0f)), o.g = static_cast<uint8_t>(toInt(c[1], 1.0f));
            o.b = static_cast<uint8_t>(toInt(c[2], 1.0f)), o.a = static_cast<uint8_t>(toInt(c[3], 1.0f));
            if (envPass)
            {
                const float u = ((in.nrm[0] * xp->envU[0] + in.nrm[2] * xp->envU[2]) + in.nrm[1] * xp->envU[1]) - xp->envU[3];
                const float t = ((in.nrm[0] * xp->envV[0] + in.nrm[1] * xp->envV[1]) + in.nrm[2] * xp->envV[2]) - xp->envV[3];
                o.s = u * q, o.t = t * q;
            }
            else
                o.s = in.uv[0] * q, o.t = in.uv[1] * q;
            o.q = q;
        }
        for (uint32_t k = first; k < h.nVerts && !xp; ++k)
        {
            RwObjectVertex in;
            std::memcpy(&in, at + k * sizeof(in), sizeof(in));
            if (skinW)
                skin(bones(packet, h), skinW + 4u * k, in, lit);
            if (ua) // the UV pass: acc = row 2, acc += row 0 * u, acc += row 1 * v
            {
                const float u = in.uv[0], v = in.uv[1];
                for (int i = 0; i < 2; ++i)
                    in.uv[i] = (ua->row[2][i] + ua->row[0][i] * u) + ua->row[1][i] * v;
            }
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
            float envSt[2] = {0.0f, 0.0f};
            if (ev)
            {
                // runGemNative: acc = row 0 * n.x + row 1 * n.y + row 2 * n.z, st = (acc - row 3) * (-row 3.zw * q)
                for (int i = 0; i < 2; ++i)
                    envSt[i] = ((ev->row[0][i] * in.nrm[0] + ev->row[1][i] * in.nrm[1]) + ev->row[2][i] * in.nrm[2]) - ev->row[3][i];
                for (int i = 0; i < 3; ++i)
                    c[i] = std::min(c[i] * ev->row[2][3], 255.0f);
            }
            float v[4];
            for (int i = 0; i < 4; ++i)
                v[i] = h.m[3][i] + h.m[0][i] * in.pos[0] + h.m[1][i] * in.pos[1] + h.m[2][i] * in.pos[2];
            GSVertex &o = verts[k - first];
            if (wp && !(std::fabs(wp->a * v[3] + wp->b) <= v[3]))
            {
                // outside the w planes: the projection without the packet's fixed point (triangles() cuts it away;
                // q = 1 / w stands for w there), w kept away from 0
                const float w = std::fabs(v[3]) < 1e-6f ? std::copysign(1e-6f, v[3]) : v[3], q = 1.0f / w;
                o.x = v[0] * q + h.off[0], o.y = v[1] * q + h.off[1];
                o.z = static_cast<double>(h.m[3][2] * q + h.off[2]);
                o.r = static_cast<uint8_t>(toInt(std::min(std::max(c[0], 0.0f), 255.0f), 1.0f));
                o.g = static_cast<uint8_t>(toInt(std::min(std::max(c[1], 0.0f), 255.0f), 1.0f));
                o.b = static_cast<uint8_t>(toInt(std::min(std::max(c[2], 0.0f), 255.0f), 1.0f));
                o.a = static_cast<uint8_t>(toInt(std::min(std::max(c[3], 0.0f), 255.0f), 1.0f));
                o.fog = static_cast<uint8_t>(fog ? std::min(std::max((v[3] - h.fog[1]) * h.fog[0], 0.0f), 255.0f) : 0.0f);
                o.s = (ev ? envSt[0] * -ev->row[3][2] : in.uv[0]) * q;
                o.t = (ev ? envSt[1] * -ev->row[3][3] : in.uv[1]) * q;
                o.q = q;
                continue;
            }
            const float q = v[3] != 0.0f ? 1.0f / v[3] : 3.4e38f;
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
            o.s = ev ? envSt[0] * (-ev->row[3][2] * q) : in.uv[0] * q;
            o.t = ev ? envSt[1] * (-ev->row[3][3] * q) : in.uv[1] * q;
            o.q = q != 0.0f ? q : 1.0f;
        }
    }
    // a token as the object it stands for (GS captures: replayable without the guest meshes); false if not a token
    // or its mesh is unknown
    inline bool expand(const uint8_t *packet, const RwObjectHeader &h, std::vector<uint8_t> &out)
    {
        const auto *v = (h.flags & FMesh) ? reinterpret_cast<const RwObjectVertex *>(vertexData(packet, h)) : nullptr;
        const float *skinW = skinWeights(packet, h);
        if (!v || ((h.flags & FSkin) && !skinW))
            return false;
        RwObjectHeader e = h;
        e.flags = static_cast<uint16_t>(h.flags & ~(FMesh | FSkin | FPalette));
        e.source = e.bones = 0;
        const RwObjectXd *xp = xd(packet, h);
        const uint32_t bytes = packetBytes(h.nVerts, h.nLights, e.flags);
        out.resize(bytes);
        writeCarrierTag(out.data(), bytes);
        std::memcpy(out.data() + 16u, &e, sizeof(e));
        std::memcpy(out.data() + 16u + sizeof(e), packet + 16u + sizeof(h), h.nLights * sizeof(RwObjectLight));
        if (const RwObjectEnv *ev = env(packet, h))
            std::memcpy(const_cast<RwObjectEnv *>(env(out.data(), e)), ev, sizeof(RwObjectEnv));
        if (const RwObjectPlanes *wp = planes(packet, h))
            std::memcpy(const_cast<RwObjectPlanes *>(planes(out.data(), e)), wp, sizeof(RwObjectPlanes));
        if (const RwObjectUva *ua = uva(packet, h))
            std::memcpy(const_cast<RwObjectUva *>(uva(out.data(), e)), ua, sizeof(RwObjectUva));
        if (xp)
            std::memcpy(const_cast<RwObjectXd *>(xd(out.data(), e)), xp, sizeof(RwObjectXd));
        if (const RwObjectXdCull *xc = xdCull(packet, h))
            std::memcpy(const_cast<RwObjectXdCull *>(xdCull(out.data(), e)), xc, sizeof(RwObjectXdCull));
        auto *o = reinterpret_cast<RwObjectVertex *>(const_cast<uint8_t *>(vertexData(out.data(), e)));
        const bool lit = (h.flags & FLit) != 0u;
        for (uint32_t k = 0; k < h.nVerts; ++k)
        {
            o[k] = v[k];
            if (xp)
            {
                if (skinW)
                    xdSkin(bones(packet, h), skinW + 4u * k, xp->maxBones, k == 0u, o[k]);
                continue;
            }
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

    // FNear: a triangle cut by the w planes |a * w + b| <= w (w = 1 / q), in clip space: an attribute linear on the
    // screen (x, y, z, s, t, q) is X / w with X linear in clip space; colours and fog at the same point of the screen.
    // New vertices get the packet's fixed point (1/16 pixel, integer z). The pieces go through clipTriangle.
    inline void nearTriangle(const RwObjectPlanes &wp, const GSVertex &a, const GSVertex &b, const GSVertex &c, std::vector<GSVertex> &tris)
    {
        GSVertex poly[2][9] = {{a, b, c}};
        int n = 3, cur = 0;
        for (int plane = 0; plane < 2 && n >= 3; ++plane)
        {
            const auto dist = [&](const GSVertex &v)
            {
                const float w = 1.0f / v.q, k = wp.a * w + wp.b;
                return plane ? w + k : w - k;
            };
            int m = 0;
            for (int i = 0; i < n; ++i)
            {
                const GSVertex &p = poly[cur][i], &q = poly[cur][(i + 1) % n];
                const float dp = dist(p), dq = dist(q);
                if (dp >= 0.0f)
                    poly[cur ^ 1][m++] = p;
                if ((dp >= 0.0f) != (dq >= 0.0f))
                {
                    const float t = dp / (dp - dq), wp0 = (1.0f - t) / p.q, wq0 = t / q.q, sw = wp0 + wq0;
                    const float u = wq0 / sw; // the point on the screen
                    const auto l = [u](float x, float y) { return x + (y - x) * u; };
                    const auto l8 = [u](uint8_t x, uint8_t y) { return static_cast<uint8_t>(std::lround(x + (static_cast<float>(y) - x) * u)); };
                    GSVertex o = p;
                    o.x = std::trunc(l(p.x, q.x) * 16.0f) / 16.0f, o.y = std::trunc(l(p.y, q.y) * 16.0f) / 16.0f;
                    o.z = std::floor(p.z + (q.z - p.z) * u);
                    o.s = l(p.s, q.s), o.t = l(p.t, q.t), o.q = l(p.q, q.q);
                    o.r = l8(p.r, q.r), o.g = l8(p.g, q.g), o.b = l8(p.b, q.b), o.a = l8(p.a, q.a), o.fog = l8(p.fog, q.fog);
                    poly[cur ^ 1][m++] = o;
                }
            }
            n = m, cur ^= 1;
        }
        for (int i = 2; i < n; ++i)
            clipTriangle(poly[cur][0], poly[cur][i - 1], poly[cur][i], tris);
    }

    // the triangles of the object's primitive (list, strip, fan) appended to tris; packet: the object's (FNear's
    // planes; without it, a triangle that crosses a w plane is dropped)
    inline void triangles(const RwObjectHeader &h, const std::vector<GSVertex> &verts, std::vector<GSVertex> &tris, const uint8_t *packet = nullptr)
    {
        const uint32_t type = static_cast<uint32_t>(h.tagLo >> 47) & 7u, n = static_cast<uint32_t>(verts.size());
        const auto inside = [](const GSVertex &v) { return v.x >= 0.0f && v.x < 4096.0f && v.y >= 0.0f && v.y < 4096.0f; };
        const RwObjectPlanes *wp = packet ? planes(packet, h) : nullptr;
        const auto inW = [&](const GSVertex &v)
        {
            const float w = 1.0f / v.q;
            return !wp || std::fabs(wp->a * w + wp->b) <= w;
        };
        // FXd: no triangle ends at a vertex with the ADC (vertices() gives every vertex: n is the batch's)
        const auto *xv = (h.flags & FXd) && packet && n == h.nVerts ? reinterpret_cast<const RwObjectVertex *>(vertexData(packet, h)) : nullptr;
        // FXdCull: no triangle with a vertex out of the volume (the skinned position projected again)
        const RwObjectXdCull *xc = xv ? xdCull(packet, h) : nullptr;
        const float *xw = xc ? skinWeights(packet, h) : nullptr;
        std::vector<uint8_t> out(xc ? n : 0u);
        for (uint32_t k = 0; k < out.size(); ++k)
        {
            RwObjectVertex in;
            std::memcpy(&in, &xv[k], sizeof(in));
            if (xw)
                xdSkin(bones(packet, h), xw + 4u * k, xd(packet, h)->maxBones, k == 0u, in);
            float v[4];
            for (int i = 0; i < 4; ++i)
                v[i] = ((h.m[3][i] + h.m[0][i] * in.pos[0]) + h.m[1][i] * in.pos[1]) + h.m[2][i] * in.pos[2];
            out[k] = xdOut(*xc, v);
        }
        for (uint32_t k = 2; k < n; k += type == GS_PRIM_TRIANGLE ? 3u : 1u)
        {
            if (xv && (xdW(xv[k]) & 0x8000u))
                continue;
            if (xc && (out[k] || out[k - 1u] || out[type == GS_PRIM_TRIFAN ? 0u : k - 2u]))
                continue;
            const GSVertex &a = verts[type == GS_PRIM_TRIFAN ? 0u : k - 2u], &b = verts[k - 1u], &c = verts[k];
            if ((h.flags & FNear) && !(inW(a) && inW(b) && inW(c)))
            {
                if (wp)
                    nearTriangle(*wp, a, b, c, tris);
                continue;
            }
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
    // FNear objects cut by the GPU's vertex stage (rw/rw_render.cpp, gl_ClipDistance; GLES with EXT_clip_cull_distance):
    // 0 not at all (rw_native keeps running the batches that cross a w plane), 1 only when every vertex has w >= 1 (GLSL
    // ES has no noperspective: the test is divided by w, linear on the screen), 2 any (homogeneous positions)
    constexpr float kNearScreenMinW = 1.0f;
    inline std::atomic<int> g_gpuNear{0};
    // optional replacement of vertices() (the frontend's thread, GPU context current): true when it filled verts
    inline bool (*g_vertexStage)(const uint8_t *packet, const RwObjectHeader &h, std::vector<GSVertex> &verts) = nullptr;
}
