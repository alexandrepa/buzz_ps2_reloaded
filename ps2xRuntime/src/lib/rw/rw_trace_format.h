// buzz-native: RenderWare call trace (chantier 1, voie V3), shared by the runtime (rw_trace.cpp) and the offline
// reader (tools/rwcap/rwtrace.cpp). A call is the guest function entered, its argument registers and the bytes the
// call reads from short-lived memory (RxPS2AllPipeData on the stack, Im2D vertices); every other field of a trace
// line is read from guest memory: live RDRAM in the game, the frame's snapshot offline. Same code both ways, so
// the two listings are equal exactly when the snapshot holds what the game read. Header only, no runtime types.
// Structure offsets: docs/RW_LAYOUT.md (tools/rwsig/rwlayout.py); addresses: port/rw_symbols.csv, port/rw_data.csv.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace rwtrace
{
    // .rwt file: header {"RWT1", version, frames}, then records {u8 kind, u32 size, payload}
    constexpr uint32_t kMagic = 0x31545752u, kVersion = 1u;
    enum Record : uint8_t
    {
        kRecFrame = 1,    // u32 frame index, u64 VBlank tick
        kRecSnapshot = 2, // RDRAM (32 MiB) then scratchpad (16 KiB), taken before the frame's first draw
        kRecCall = 3,     // Call::serialize; then u16 length + the line the game printed
        kRecEnd = 0xFF,
    };

    enum Kind : uint8_t
    {
        kCamBegin, // RwCameraBeginUpdate(camera)
        kCamEnd,   // RwCameraEndUpdate(camera)
        kShow,     // RwCameraShowRaster(camera, dev, flags): end of an image
        kPipe,     // RxPipelineExecute(pipeline, object, heapReset)
        kNode,     // PS2AllNodeBody(node, params)
        kSetup,    // PS2All object setup callback(pipeData, transform)
        kInstance, // PS2AllMat instance callback(pipeData, clusterData, numClusters)
        kBridge,   // PS2AllMat bridge callback(pipeData)
        kIm2DLine, // SkyIm2DRenderLine(verts, n, v1, v2)
        kIm2DTri,  // SkyIm2DRenderTriangle(verts, n, v1, v2, v3)
        kIm2DPrim, // SkyIm2DRenderPrimitive(prim, verts, n)
        kIm2DIdx,  // SkyIm2DRenderIndexedPrimitive(prim, verts, n, indices, ni)
        kUpload,   // _skyTexCacheUploadRaster(raster, ...)
        kKindCount
    };

    struct Hook
    {
        uint32_t addr;
        Kind kind;
        const char *name;
    };
    // port/rw_symbols.csv; PS2AllMat callbacks missing here are found at run time in the pipelines' nodes. Addresses of
    // the reference game (SCES-553.86), for the offline readers of its captures: the runtime hooks the game's own,
    // read by name ("rw." + name) in its address profile (game_profile.h; tests/run_game_profile.sh checks they agree)
    inline constexpr Hook kHooks[] = {
        {0x0032f398u, kCamBegin, "RwCameraBeginUpdate"},
        {0x0032f3b8u, kCamEnd, "RwCameraEndUpdate"},
        {0x0032f3e0u, kShow, "RwCameraShowRaster"},
        {0x00356b80u, kPipe, "RxPipelineExecute"},
        {0x003bcfa8u, kNode, "PS2AllNodeBody"},
        {0x00322ff0u, kSetup, "RwIm3DPS2AllObjectSetupCallBack"},
        {0x00396428u, kSetup, "RpPDS_G3_Skin_PS2AllObjectSetupCallBack"},
        {0x00397a60u, kSetup, "RpPDS_G3x_Generic_AtomicPS2AllSetupCallBack"},
        {0x003bdf70u, kSetup, "RpAtomicPS2AllObjectSetupCallBack"},
        {0x003c0740u, kSetup, "RpWorldSectorPS2AllObjectSetupCallBack"},
        {0x00323b10u, kInstance, "RwIm3DPS2AllInstanceCallBack"},
        {0x00396c50u, kInstance, "RpPDS_G3_Skin_PS2AllInstanceCallBack"},
        {0x003996e8u, kInstance, "RpPDS_G3d_Skin_PS2AllInstanceCallBack"},
        {0x003bfab0u, kInstance, "RpMeshPS2AllInstanceCallBack"},
        {0x00323188u, kBridge, "RwIm3DPS2AllBridgeCallBack"},
        {0x00395a10u, kBridge, "RpPDS_G3_Gem_PS2AllMatBridgeCallBack"},
        {0x003963a8u, kBridge, "RpPDS_G3_Matfx_PS2AllMatBridgeCallBack"},
        {0x00396cd0u, kBridge, "RpPDS_G3_Uva_PS2AllMatBridgeCallBack"},
        {0x00399798u, kBridge, "RpPDS_G3_Emb_PS2AllMatBridgeCallBack"},
        {0x0039a018u, kBridge, "RpPDS_G3_Bem_PS2AllMatBridgeCallBack"},
        {0x0039aaf0u, kBridge, "RpPDS_G3_Dup_PS2AllMatBridgeCallBack"},
        {0x0039b438u, kBridge, "RpPDS_G3_DupUva_PS2AllMatBridgeCallBack"},
        {0x0039be30u, kBridge, "RpPDS_G3x_Gem_MeshPS2AllBridgeCallBack"},
        {0x003be358u, kBridge, "RpMeshPS2AllBridgeCallBack"},
        {0x00352d70u, kIm2DLine, "SkyIm2DRenderLine"},
        {0x00352dc8u, kIm2DTri, "SkyIm2DRenderTriangle"},
        {0x00352e28u, kIm2DPrim, "SkyIm2DRenderPrimitive"},
        {0x00352e98u, kIm2DIdx, "SkyIm2DRenderIndexedPrimitive"},
        {0x00354218u, kUpload, "_skyTexCacheUploadRaster"},
    };
    // RxNodeDefinition of the PS2All and PS2AllMat nodes (nodePS2AllCSL.22, nodePS2AllMatCSL.43 in port/rw_data.csv),
    // reference game; the runtime reads rw.nodePS2AllCSL / rw.nodePS2AllMatCSL in the game's profile
    constexpr uint32_t kNodeDefPS2All = 0x004bd1e0u, kNodeDefPS2AllMat = 0x004bd230u;
    // plugin extension offsets read in game (docs/RW_LAYOUT.md): skin of RpGeometry and RpAtomic
    constexpr uint32_t kSkinGeometryExt = 0x8cu, kSkinAtomicExt = 0x70u;
    constexpr uint32_t kPipeDataSize = 72u, kIm2DVertexSize = 64u, kMaxIm2DCopy = 4096u;

    inline const char *hookName(uint32_t addr)
    {
        for (const Hook &h : kHooks)
            if (h.addr == addr)
                return h.name;
        return nullptr;
    }
    inline std::string callName(uint32_t addr) // PS2AllMat callbacks found at run time have no name in the table
    {
        if (const char *n = hookName(addr))
            return n;
        char b[16];
        std::snprintf(b, sizeof(b), "fn_%06x", addr);
        return b;
    }

    struct Call
    {
        uint32_t addr = 0;
        uint8_t kind = 0;
        uint32_t a[5] = {}; // $a0-$a3, $t0
        std::vector<uint8_t> extra;

        void serialize(std::vector<uint8_t> &out) const
        {
            const auto put = [&](const void *p, size_t n)
            { out.insert(out.end(), static_cast<const uint8_t *>(p), static_cast<const uint8_t *>(p) + n); };
            const uint32_t n = static_cast<uint32_t>(extra.size());
            put(&addr, 4), put(&kind, 1), put(a, sizeof(a)), put(&n, 4), put(extra.data(), n);
        }
        bool parse(const uint8_t *&p, const uint8_t *end)
        {
            uint32_t n = 0;
            if (end - p < 4 + 1 + 20 + 4)
                return false;
            std::memcpy(&addr, p, 4), std::memcpy(&kind, p + 4, 1), std::memcpy(a, p + 5, 20), std::memcpy(&n, p + 25, 4);
            p += 29;
            if (static_cast<size_t>(end - p) < n)
                return false;
            extra.assign(p, p + n);
            p += n;
            return true;
        }
    };

    // guest memory: EE RAM, scratchpad at 0x70000000; unmapped reads return 0
    struct Mem
    {
        const uint8_t *ram = nullptr, *spr = nullptr;
        static constexpr uint32_t kRamSize = 32u << 20, kSprSize = 16u << 10;
        const uint8_t *at(uint32_t addr, uint32_t n) const
        {
            if ((addr >> 28) == 7u)
                return (addr & 0x0FFFFFFFu) + n <= kSprSize ? spr + (addr & 0x3FFFu) : nullptr;
            const uint32_t phys = addr & 0x1FFFFFFFu;
            return addr && phys + n <= kRamSize && phys + n >= phys ? ram + phys : nullptr;
        }
        uint32_t r32(uint32_t addr) const
        {
            uint32_t v = 0;
            if (const uint8_t *p = at(addr, 4))
                std::memcpy(&v, p, 4);
            return v;
        }
        uint16_t r16(uint32_t addr) const
        {
            uint16_t v = 0;
            if (const uint8_t *p = at(addr, 2))
                std::memcpy(&v, p, 2);
            return v;
        }
        uint8_t r8(uint32_t addr) const
        {
            const uint8_t *p = at(addr, 1);
            return p ? *p : 0;
        }
        uint32_t hash(uint32_t addr, uint32_t n) const // FNV-1a, 0 if unreadable
        {
            const uint8_t *p = n ? at(addr, n) : nullptr;
            return p ? hashBytes(p, n) : 0u;
        }
        static uint32_t hashBytes(const uint8_t *p, size_t n)
        {
            uint32_t h = 2166136261u;
            for (size_t i = 0; i < n; ++i)
                h = (h ^ p[i]) * 16777619u;
            return h;
        }
    };

    inline uint32_t pd32(const Call &c, uint32_t off)
    {
        uint32_t v = 0;
        if (off + 4 <= c.extra.size())
            std::memcpy(&v, c.extra.data() + off, 4);
        return v;
    }
    inline uint8_t pd8(const Call &c, uint32_t off) { return off < c.extra.size() ? c.extra[off] : 0; }

    // structure checks for the fields docs/RW_LAYOUT.md could not confirm (PS2All pipe data and resource entries,
    // RpSkin, PS2All node private data); counters indexed by Check
    enum Check
    {
        kChkNodeObj,      // PS2AllNodeBody params->dataParam = object of the pipeline being executed
        kChkSetupObj,     // pipeData.sourceObject = that object
        kChkSetupMorph,   // pipeData.numMorphTargets = RpGeometry.numMorphTargets (atomics)
        kChkBridgeObj,    // bridge: pipeData.sourceObject = object
        kChkBridgeMesh,   // pipeData.meshHeader = RpGeometry.mesh, pipeData.mesh one of its RpMesh
        kChkBridgeMat,    // pipeData.texture, matCol, surfProps = those of mesh->material
        kChkResEntry,     // *cacheEntryRef = RwResEntry, rwPS2AllResEntryHeader after it: identifiers match pipeData
        kChkSkinBones,    // RpSkin (geometry skin extension) first word = RpHAnimHierarchy.numNodes (atomic ext)
        kCheckCount
    };
    inline const char *const kCheckNames[kCheckCount] = {
        "node.obj", "setup.obj", "setup.morph", "bridge.obj", "bridge.mesh", "bridge.mat", "resentry", "skin.bones"};

    struct Context
    {
        uint32_t object = 0; // object of the last RxPipelineExecute
        uint32_t ok[kCheckCount] = {}, total[kCheckCount] = {};
        void check(Check c, bool pass) { ++total[c], ok[c] += pass ? 1u : 0u; }
    };

    inline bool isAtomic(const Mem &m, uint32_t obj) { return obj && m.r8(obj) == 1u; } // rpATOMIC

    inline std::string texName(const Mem &m, uint32_t tex)
    {
        std::string s;
        for (uint32_t i = 0; tex && i < 32; ++i)
        {
            const char ch = static_cast<char>(m.r8(tex + 0x10 + i));
            if (!ch)
                break;
            s += (ch > ' ' && ch < 127) ? ch : '?';
        }
        return s.empty() ? "-" : s;
    }

    inline std::string raster(const Mem &m, uint32_t r)
    {
        char b[64];
        std::snprintf(b, sizeof(b), "%08x %dx%d/%d t%u f%02x", r, static_cast<int>(m.r32(r + 0x0c)),
                      static_cast<int>(m.r32(r + 0x10)), static_cast<int>(m.r32(r + 0x14)), m.r8(r + 0x20), m.r8(r + 0x23));
        return b;
    }

    // the line for one call, and its structure checks; ctx carries the object between calls
    inline std::string format(const Mem &m, const Call &c, Context &ctx)
    {
        const std::string fn = callName(c.addr);
        const char *name = fn.c_str();
        char b[512];
        const uint32_t *a = c.a;
        switch (c.kind)
        {
        case kCamBegin:
        {
            const uint32_t fb = m.r32(a[0] + 0x60), z = m.r32(a[0] + 0x64);
            std::snprintf(b, sizeof(b), "cam+ %08x fb=%s z=%08x", a[0], raster(m, fb).c_str(), z);
            break;
        }
        case kCamEnd:
            std::snprintf(b, sizeof(b), "cam- %08x", a[0]);
            break;
        case kShow:
            std::snprintf(b, sizeof(b), "show %08x", a[0]);
            break;
        case kPipe:
        {
            ctx.object = a[1];
            int n = std::snprintf(b, sizeof(b), "pipe %08x nodes=%u plugin=%x/%x obj=%08x", a[0], m.r32(a[0] + 4),
                                  m.r32(a[0] + 44), m.r32(a[0] + 48), a[1]);
            if (isAtomic(m, a[1]))
            {
                const uint32_t geo = m.r32(a[1] + 0x18), frame = m.r32(a[1] + 4), mt = m.r32(geo + 0x5c);
                const uint32_t nv = m.r32(geo + 0x14), verts = m.r32(mt + 0x14);
                std::snprintf(b + n, sizeof(b) - n,
                              " atomic pipe=%08x geo=%08x flags=%x v=%u t=%u morph=%u meshes=%u frame=%08x ltm=%08x"
                              " verts=%08x/%08x",
                              m.r32(a[1] + 0x6c), geo, m.r32(geo + 8), nv, m.r32(geo + 0x10), m.r32(geo + 0x18),
                              m.r16(m.r32(geo + 0x54) + 4), frame, m.hash(frame + 0x50, 64), verts,
                              verts ? m.hash(verts, nv * 12u) : 0u);
            }
            break;
        }
        case kNode:
        {
            const uint32_t obj = pd32(c, 0); // RxPipelineNodeParam is on the stack: copied with the call
            ctx.check(kChkNodeObj, obj == ctx.object);
            const uint32_t pvt = m.r32(a[0] + 20);
            std::snprintf(b, sizeof(b), "ps2all node=%08x obj=%08x pvt=%08x cb=%08x", a[0], obj, pvt, m.r32(pvt));
            break;
        }
        case kSetup:
        {
            const uint32_t obj = pd32(c, 8); // at entry: the callback itself fills meshHeader
            ctx.check(kChkSetupObj, obj == ctx.object);
            int n = std::snprintf(b, sizeof(b), "setup %s obj=%08x id=%08x morph=%u tt=%u pt=%u", name, obj,
                                  pd32(c, 24), pd32(c, 32), pd8(c, 40), pd8(c, 41));
            if (isAtomic(m, obj))
            {
                const uint32_t geo = m.r32(obj + 0x18);
                ctx.check(kChkSetupMorph, pd32(c, 32) == m.r32(geo + 0x18));
                const uint32_t skin = m.r32(geo + kSkinGeometryExt), hier = m.r32(obj + kSkinAtomicExt);
                if (skin && hier)
                {
                    const uint32_t bones = m.r32(hier + 4), pal = m.r32(hier + 8);
                    ctx.check(kChkSkinBones, m.r32(skin) == bones);
                    std::snprintf(b + n, sizeof(b) - n, " skin=%08x bones=%u/%u pal=%08x", skin, m.r32(skin), bones,
                                  bones <= 256 ? m.hash(pal, bones * 64u) : 0u);
                }
            }
            break;
        }
        case kInstance:
        case kBridge:
        {
            const uint32_t obj = pd32(c, 8), hdr = pd32(c, 12), mesh = pd32(c, 44), mat = m.r32(mesh + 8);
            const uint32_t tex = pd32(c, 64);
            if (c.kind == kBridge && isAtomic(m, obj))
            {
                ctx.check(kChkBridgeObj, obj == ctx.object);
                const uint32_t first = hdr + 16u + m.r32(hdr + 12);
                ctx.check(kChkBridgeMesh, hdr == m.r32(m.r32(obj + 0x18) + 0x54) && mesh >= first && (mesh - first) % 12u == 0 &&
                                              (mesh - first) / 12u < m.r16(hdr + 4));
                ctx.check(kChkBridgeMat, tex == m.r32(mat) && pd32(c, 68) == m.r32(mat + 4) &&
                                             pd32(c, 60) == mat + 0x0c);
                const uint32_t entry = m.r32(pd32(c, 48));
                ctx.check(kChkResEntry, entry && m.r32(entry + 0x18 + 0x10) == pd32(c, 24) &&
                                            m.r32(entry + 0x18 + 0x14) == pd32(c, 56));
            }
            std::snprintf(b, sizeof(b), "%s %s mesh=%08x n=%u mat=%08x tex=%08x %s ras=%s col=%08x id=%08x vu=%u tt=%u pt=%u",
                          c.kind == kBridge ? "mesh" : "inst", name, mesh, m.r32(mesh + 4), mat, tex,
                          texName(m, tex).c_str(), raster(m, m.r32(tex)).c_str(), pd32(c, 68), pd32(c, 56),
                          pd8(c, 43), pd8(c, 40), pd8(c, 41));
            break;
        }
        case kIm2DLine:
        case kIm2DTri:
        case kIm2DPrim:
        case kIm2DIdx:
        {
            static const char *const kinds[] = {"line", "tri", "prim", "idx"};
            const uint32_t h = Mem::hashBytes(c.extra.data(), c.extra.size());
            const uint32_t n = c.kind == kIm2DPrim || c.kind == kIm2DIdx ? a[2] : a[1];
            std::snprintf(b, sizeof(b), "im2d.%s prim=%u n=%u ni=%u data=%08x", kinds[c.kind - kIm2DLine],
                          c.kind >= kIm2DPrim ? a[0] : 0u, n, c.kind == kIm2DIdx ? a[4] : 0u, h);
            break;
        }
        case kUpload:
            std::snprintf(b, sizeof(b), "upload %s a1=%08x a2=%08x", raster(m, a[0]).c_str(), a[1], a[2]);
            break;
        default:
            std::snprintf(b, sizeof(b), "? %08x", c.addr);
        }
        return b;
    }

    // short-lived bytes a call reads, copied when it is recorded
    inline void captureExtra(const Mem &m, Call &c)
    {
        c.extra.clear();
        const auto copy = [&](uint32_t addr, uint32_t n)
        {
            if (const uint8_t *p = m.at(addr, n))
                c.extra.insert(c.extra.end(), p, p + n);
        };
        switch (c.kind)
        {
        case kNode:
            copy(c.a[1], 8u);
            break;
        case kSetup:
        case kInstance:
        case kBridge:
            copy(c.a[0], kPipeDataSize);
            break;
        case kIm2DLine:
        case kIm2DTri:
            copy(c.a[0], std::min(c.a[1], kMaxIm2DCopy) * kIm2DVertexSize);
            break;
        case kIm2DPrim:
            copy(c.a[1], std::min(c.a[2], kMaxIm2DCopy) * kIm2DVertexSize);
            break;
        case kIm2DIdx:
            copy(c.a[1], std::min(c.a[2], kMaxIm2DCopy) * kIm2DVertexSize);
            copy(c.a[3], std::min(c.a[4], kMaxIm2DCopy * 4u) * 2u);
            break;
        default:
            break;
        }
    }
}
