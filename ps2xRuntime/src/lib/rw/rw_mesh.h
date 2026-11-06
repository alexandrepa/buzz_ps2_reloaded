// buzz-native: meshes of pre-instanced (native) RenderWare geometry read from guest memory (chantier 1, voie V5).
//
// Buzz's geometries are native (rpGEOMETRYNATIVE): they keep no vertex arrays, only the instance data of their
// PS2All resource entry, a DMA chain the pipeline calls (RwResEntry, then rwPS2AllResEntryHeader whose `data` is the
// chain). Each tag carries two VIF codes; per batch: STCYCL, UNPACKs of the vertex fields at fixed offsets of the
// input buffer (flag: relative to TOPS), ITOP (vertex count), MSCALF. Layouts seen in the game (tools/rwcap/README.md):
//   Generic (GenericPER, Matfx, Uva): stride 4, xyz V3-32, uv V2-32, rgba V4-8 unsigned, normal V3-8 signed
//   Skin: stride 5, the same plus a V4-32 at 4 (weights and bone indices)
//   Xd (G3xd A4DSkinGenericPER, A4DSkinGemPER; voie V16): stride 4, xyzw V4-32 (w: the strip's ADC, as raw bits in
//   pos[3]), uv V2-32, normal V3-8 signed, weights V4-32 (bone row offsets in their low 16 bits); no colour
// decode() gives the vertices of every batch as gs_rw_object.h's RwObjectVertex (what rw_native puts in a B1 object
// of the batch: colours as integers, normals / 128), so that the mesh can be drawn without the VU1 or its packet.
#pragma once
#include "runtime/gs/gs_rw_object.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace buzz::rwmesh
{
    enum class Layout : uint8_t
    {
        Unknown,
        Generic,
        Skin,
        Xd,
    };

    struct Batch
    {
        uint32_t first = 0, count = 0; // into Mesh::verts
        uint32_t source = 0;           // guest address of the batch's xyz data: its identity
        uint32_t mscal = ~0u;          // MSCAL / MSCALF: the program's address it starts (~0u: an MSCNT)
    };

    struct Mesh
    {
        Layout layout = Layout::Unknown;
        std::vector<rwobj::RwObjectVertex> verts;
        std::vector<Batch> batches;
        std::vector<float> extra; // skin, xd: the weights field, 4 floats per vertex
    };

    // offsets of the PS2All instance data (docs/RW_LAYOUT.md): RwResEntry (24 bytes), then rwPS2AllResEntryHeader
    constexpr uint32_t kResEntryHeader = 24u, kHeaderData = 8u;

    // at(addr, n): n readable bytes of guest memory at addr, or nullptr. chain: the instance data's DMA chain
    // (rwPS2AllResEntryHeader::data). False when the chain or a batch is not in a known layout.
    // the layout of the last batch decode() refused (stride, fields: UNPACK command, usn, count), for the reports
    inline thread_local char g_refused[160] = {};

    template <class At>
    bool decode(const At &at, uint32_t chain, Mesh &out)
    {
        out = Mesh{};
        // the VIF words of the chain, with the guest address of each word (0 for the tags' VIF codes)
        static thread_local std::vector<uint32_t> words, where;
        words.clear(), where.clear();
        uint32_t addr = chain;
        for (int guard = 0;; ++guard)
        {
            const uint8_t *tag = at(addr, 16u);
            if (!tag || guard > 4096)
                return false;
            uint32_t w[4];
            std::memcpy(w, tag, 16);
            const uint32_t qwc = w[0] & 0xFFFFu, id = (w[0] >> 28) & 7u;
            words.push_back(w[2]), where.push_back(0u);
            words.push_back(w[3]), where.push_back(0u);
            const uint32_t data = id == 3u || id == 4u ? w[1] : addr + 16u;
            if (qwc)
            {
                const uint8_t *p = at(data, qwc * 16u);
                if (!p)
                    return false;
                for (uint32_t i = 0; i < qwc * 4u; ++i)
                {
                    uint32_t v;
                    std::memcpy(&v, p + 4u * i, 4);
                    words.push_back(v), where.push_back(data + 4u * i);
                }
            }
            if (id == 1u)
                addr += 16u + qwc * 16u; // CNT
            else if (id == 3u || id == 4u)
                addr += 16u; // REF, REFS
            else if (id == 2u)
                addr = w[1]; // NEXT
            else if (id == 6u || id == 7u || id == 0u)
                break; // RET, END, REFE
            else
                return false; // CALL: not in instance data
        }

        // the input buffer of the current batch: per field (qword offset in a vertex), its unpack
        struct Field
        {
            uint32_t format = 0, count = 0, word = 0; // UNPACK command (bits 24-30), vectors, first data word
            bool usn = false;
        };
        Field fields[8]{};
        uint32_t stride = 0, mask = 0;
        const auto flush = [&]() -> bool
        {
            const bool xd = stride == 4u && mask == 0xFu && fields[0].format == 0x6Cu && fields[1].format == 0x64u && fields[2].format == 0x6Au &&
                            !fields[2].usn && fields[3].format == 0x6Cu;
            const Layout layout = xd ? Layout::Xd : stride == 4u && mask == 0xFu ? Layout::Generic : stride == 5u && mask == 0x1Fu ? Layout::Skin : Layout::Unknown;
            if (layout == Layout::Unknown || (out.layout != Layout::Unknown && out.layout != layout) ||
                (!xd && (fields[0].format != 0x68u || fields[1].format != 0x64u || fields[2].format != 0x6Eu || !fields[2].usn ||
                         fields[3].format != 0x6Au || fields[3].usn)) ||
                (layout == Layout::Skin && fields[4].format != 0x6Cu))
            {
                int at = std::snprintf(g_refused, sizeof(g_refused), "stride %u mask %x:", stride, mask);
                for (uint32_t f = 0; f < 8u && at < 140; ++f)
                    if (mask & (1u << f))
                        at += std::snprintf(g_refused + at, sizeof(g_refused) - at, " %u=%02x%s/%u", f, fields[f].format, fields[f].usn ? "u" : "", fields[f].count);
                return false;
            }
            out.layout = layout;
            const uint32_t n = fields[0].count;
            for (uint32_t f = 1; f < stride; ++f)
                if (fields[f].count != n)
                    return false;
            Batch b;
            b.first = static_cast<uint32_t>(out.verts.size());
            b.count = n;
            b.source = where[fields[0].word];
            const auto word = [&](uint32_t f, uint32_t i) -> uint32_t { return words[fields[f].word + i]; };
            for (uint32_t k = 0; k < n && xd; ++k)
            {
                rwobj::RwObjectVertex v{};
                std::memcpy(v.pos, &words[fields[0].word + 4u * k], 16);
                std::memcpy(v.uv, &words[fields[1].word + 2u * k], 8);
                for (uint32_t i = 0; i < 3; ++i)
                {
                    const uint32_t at8 = 3u * k + i;
                    v.nrm[i] = static_cast<float>(static_cast<int8_t>((word(2, at8 / 4u) >> (8u * (at8 % 4u))) & 0xFFu)) * 0.0078125f;
                }
                out.verts.push_back(v);
                for (uint32_t i = 0; i < 4; ++i)
                {
                    float x;
                    const uint32_t raw = word(3, 4u * k + i);
                    std::memcpy(&x, &raw, 4);
                    out.extra.push_back(x);
                }
            }
            for (uint32_t k = 0; k < n && !xd; ++k)
            {
                rwobj::RwObjectVertex v{};
                std::memcpy(v.pos, &words[fields[0].word + 3u * k], 12);
                std::memcpy(v.uv, &words[fields[1].word + 2u * k], 8);
                const uint32_t rgba = word(2, k);
                for (int i = 0; i < 4; ++i)
                    v.col[i] = static_cast<float>((rgba >> (8 * i)) & 0xFFu);
                // V3-8: 3 bytes per vertex, packed
                const uint32_t byte = 3u * k;
                for (uint32_t i = 0; i < 3; ++i)
                {
                    const uint32_t at8 = byte + i;
                    const int8_t s = static_cast<int8_t>((word(3, at8 / 4u) >> (8u * (at8 % 4u))) & 0xFFu);
                    v.nrm[i] = static_cast<float>(s) * 0.0078125f;
                }
                out.verts.push_back(v);
                if (layout == Layout::Skin)
                    for (uint32_t i = 0; i < 4; ++i)
                    {
                        float x;
                        const uint32_t raw = word(4, 4u * k + i);
                        std::memcpy(&x, &raw, 4);
                        out.extra.push_back(x);
                    }
            }
            out.batches.push_back(b);
            mask = 0;
            return true;
        };

        for (size_t i = 0; i < words.size();)
        {
            const uint32_t code = words[i++], cmd = (code >> 24) & 0x7Fu, num = (code >> 16) & 0xFFu, imm = code & 0xFFFFu;
            if (cmd >= 0x60u)
            {
                const uint32_t vn = (cmd >> 2) & 3u, vl = cmd & 3u, n = num ? num : 256u;
                const uint32_t bits = vl == 3u ? 16u : (32u >> vl) * (vn + 1u);
                const uint32_t count = (n * bits + 31u) / 32u;
                if ((cmd & 0x10u) || i + count > words.size())
                    return false; // masked unpacks: not in these layouts
                const uint32_t dest = imm & 0x3FFu;
                if (stride && dest < stride && dest < 8u)
                {
                    fields[dest] = Field{cmd & 0x6Fu, n, static_cast<uint32_t>(i), (imm & 0x4000u) != 0u};
                    mask |= 1u << dest;
                }
                i += count;
                continue;
            }
            switch (cmd)
            {
            case 0x01u: // STCYCL: CL, WL = 1 (one qword of each field per vertex)
                stride = (imm >> 8) == 1u ? imm & 0xFFu : 0u;
                break;
            case 0x14u: case 0x15u: case 0x17u: // MSCAL, MSCALF, MSCNT: the batch is complete
                if (!flush())
                    return false;
                out.batches.back().mscal = cmd == 0x17u ? ~0u : imm * 8u;
                break;
            case 0x20u: i += 1; break;                   // STMASK
            case 0x30u: case 0x31u: return false;        // STROW, STCOL
            case 0x4Au: i += (num ? num : 256u) * 2u; break; // MPG
            case 0x50u: case 0x51u: return false;        // DIRECT: not in instance data
            case 0x05u:                                  // STMOD: only the plain mode
                if (imm & 3u)
                    return false;
                break;
            default: break;                              // NOP, OFFSET, BASE, ITOP, FLUSH*, MARK
            }
        }
        return !out.batches.empty();
    }
}
