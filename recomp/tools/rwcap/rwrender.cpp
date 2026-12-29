// rwrender — the native RenderWare vertex stage (rw/rw_render.cpp) on a VU + GS capture.
// Replays the VU jobs with PS2X_RWOBJ=1 (the B1 objects of gs_rw_object.h), then the GS events through the GPU
// backend; the objects' vertices come from the GLSL vertex stage (transform feedback) instead of the CPU, and the
// backend draws them in the replayed GS target, in stream order. Compares the displayed frame with the game's (as
// gsreplay --out) and the GPU vertices with the CPU ones.
// Build: tools/rwcap/build.sh
//
// Usage: rwrender CAPTURE.gs --vu CAPTURE.vu [--only I,J,…] [--cpu] [--list] [--repeat N] [--out DIR]
//   --only     objects drawn by the GPU stage (index in stream order, from 0); the others by the CPU one
//   --cpu      every object by the CPU stage (reference of the same run)
//   --list     one line per object: vertices, lights, PRIM bits, alpha / Z state, mesh, occurrences
//   --draw     the objects drawn directly by the GPU backend from persistent meshes (PS2X_RWGPU=1, the game's path):
//              no transform feedback, no vertex read back (--only, --list and the vertex comparison do not apply)
//   --rw FILE  the meshes read from the guest structures of a RenderWare capture of the same interval (rwcap .rwt:
//              PS2All instance data of every atomic, rw/rw_mesh.h) in place of the objects' vertices: each object is
//              matched with its batch (same xyz), compared field by field and drawn from the decoded vertices
//   --skin     with --rw: the skinned batches (G3_SkinUvaPER) as skinned tokens too (PS2X_RWSKIN=1): the decoded mesh
//              before the skinning and the bone palette, skinned by the GPU stage (with --draw: drawn by the backend);
//              without --draw, every token goes through the transform feedback stage and is compared with the CPU stage
//   PS2X_GL_ES=1: the backend and the vertex stage in GLES 3 contexts (Mesa, EGL)
//   PS2X_RWGEM=1, PS2X_RWNEAR=1 (with PS2X_RWCLIP=1): Gem's environment pass and the batches that cross a w plane as
//   objects
#define private public // the replay drives PS2Memory's transfer execution
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"
#undef private
#include "replay.h"
#include "rw/rw_render.h"
#include "rw/rw_mesh.h"
#include "rw/rw_trace_format.h"
#include <unordered_map>

#include <map>
#include <set>

using namespace replay;

extern "C"
{
    struct GLFWwindow;
    GLFWwindow *glfwCreateWindow(int width, int height, const char *title, void *monitor, GLFWwindow *share);
    void glfwMakeContextCurrent(GLFWwindow *window);
    void glfwWindowHint(int hint, int value);
    void glfwDefaultWindowHints(void);
    void glfwDestroyWindow(GLFWwindow *window);
}

namespace
{
    struct VertexDiff
    {
        double xy = 0, z = 0, st = 0; // largest error: pixels, Z units, relative S/T/Q
        int colour = 0, fog = 0;
        uint64_t vertices = 0, differing = 0;
        void add(const GSVertex &a, const GSVertex &b)
        {
            ++vertices;
            const double dxy = std::max(std::fabs(a.x - b.x), std::fabs(a.y - b.y)), dz = std::fabs(a.z - b.z);
            const int dc = std::max({std::abs(a.r - b.r), std::abs(a.g - b.g), std::abs(a.b - b.b), std::abs(a.a - b.a)});
            const int df = std::abs(a.fog - b.fog);
            double dst = 0;
            for (const auto [p, q] : {std::pair{a.s, b.s}, {a.t, b.t}, {a.q, b.q}})
                dst = std::max(dst, std::fabs(static_cast<double>(p) - q) / std::max(1e-6, std::fabs(static_cast<double>(q))));
            xy = std::max(xy, dxy), z = std::max(z, dz), st = std::max(st, dst), colour = std::max(colour, dc), fog = std::max(fog, df);
            differing += dxy > 0 || dz > 0 || dc > 0 || df > 0;
        }
    };

    struct Run
    {
        buzz::rwrender::ObjectRenderer *renderer = nullptr;
        GS *gs = nullptr;
        std::set<uint32_t> only; // empty: all
        bool cpu = false, list = false;
        uint32_t index = 0, native = 0;
        VertexDiff diff;
        std::map<uint64_t, uint32_t> occurrences; // mesh hash -> objects
        std::vector<std::string> lines;
        // --rw: batches decoded from the guest structures, by the hash of their xyz
        struct Decoded
        {
            const rwobj::RwObjectVertex *verts;
            uint32_t count, source;
            const float *skin; // Skin layout: the weights field, 4 words per vertex
        };
        std::unordered_multimap<uint64_t, Decoded> decoded;
        std::vector<std::unique_ptr<buzz::rwmesh::Mesh>> meshes;
        bool rw = false, skin = false;
        uint32_t skinTokens = 0, skinOutside = 0; // skinned tokens drawn; of them, with a vertex outside their bounds
        uint32_t matched = 0, unmatched = 0, fieldDiffs = 0, animatedUv = 0;
        std::vector<uint8_t> substitute;
    } g_run;

    uint64_t xyzHash(const rwobj::RwObjectVertex *v, uint32_t n)
    {
        return rwobj::xyzHash(reinterpret_cast<const uint8_t *>(v), n, sizeof(rwobj::RwObjectVertex));
    }

    // the meshes (atomics, world sectors) of every image of a rwcap capture (bridge calls: pipeData.cacheEntryRef)
    bool loadRw(const char *path, Run &r)
    {
        using namespace rwtrace;
        FILE *f = std::fopen(path, "rb");
        uint32_t header[3] = {};
        if (!f || std::fread(header, sizeof(header), 1, f) != 1 || header[0] != kMagic)
            return false;
        std::vector<uint8_t> snapshot, payload;
        std::set<uint32_t> seen;
        uint32_t entries = 0, failed = 0;
        const auto take = [&](std::vector<Call> &calls)
        {
            if (snapshot.empty())
                return;
            const Mem m{snapshot.data(), snapshot.data() + Mem::kRamSize};
            const auto at = [&](uint32_t a, uint32_t n) { return m.at(a, n); };
            for (const Call &c : calls)
            {
                if (c.kind != kBridge || !pd32(c, 0x30))
                    continue;
                const uint32_t entry = m.r32(pd32(c, 0x30));
                if (!entry || !seen.insert(entry).second)
                    continue;
                ++entries;
                auto mesh = std::make_unique<buzz::rwmesh::Mesh>();
                if (!buzz::rwmesh::decode(at, m.r32(entry + buzz::rwmesh::kResEntryHeader + buzz::rwmesh::kHeaderData), *mesh))
                {
                    ++failed;
                    continue;
                }
                const bool skinned = mesh->layout == buzz::rwmesh::Layout::Skin || mesh->layout == buzz::rwmesh::Layout::Xd;
                if (mesh->layout == buzz::rwmesh::Layout::Xd && std::getenv("RWRENDER_XD"))
                    for (const auto &b : mesh->batches)
                    {
                        // V16: where the strips' ADC is set, and the bone rows of the weights
                        uint32_t adc = 0, adcLate = 0, maxRow = 0, low = 0, bones[5] = {};
                        for (uint32_t k = 0; k < b.count; ++k)
                        {
                            uint32_t w, idx[4];
                            std::memcpy(&w, &mesh->verts[b.first + k].pos[3], 4);
                            std::memcpy(idx, &mesh->extra[4u * (b.first + k)], 16);
                            adc += (w & 0x8000u) != 0u, adcLate += k >= 2u && (w & 0x8000u);
                            int nb = 0;
                            for (int i = 0; i < 4; ++i)
                                maxRow = std::max(maxRow, idx[i] & 0x3FFu), low |= idx[i] & 3u, nb = (idx[i] & 0xFFFFu) ? i + 1 : nb;
                            ++bones[nb];
                        }
                        std::fprintf(stderr, "[rwrender] xd batch %u vertices: ADC %u (after the first two %u), w[0] %08x, max row %u, low bits %u, bones 0..4: %u %u %u %u %u\n",
                                     b.count, adc, adcLate, [&] { uint32_t w; std::memcpy(&w, &mesh->verts[b.first].pos[3], 4); return w; }(),
                                     maxRow, low, bones[0], bones[1], bones[2], bones[3], bones[4]);
                    }
                for (const auto &b : mesh->batches)
                    r.decoded.emplace(xyzHash(mesh->verts.data() + b.first, b.count),
                                      Run::Decoded{mesh->verts.data() + b.first, b.count, b.source, skinned ? mesh->extra.data() + 4u * b.first : nullptr});
                r.meshes.push_back(std::move(mesh));
            }
            calls.clear();
        };
        std::vector<Call> calls;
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
                break;
            if (kind == kRecFrame)
                take(calls);
            else if (kind == kRecSnapshot && n == Mem::kRamSize + Mem::kSprSize)
                snapshot.swap(payload);
            else if (kind == kRecCall)
            {
                const uint8_t *p = payload.data();
                Call c;
                if (c.parse(p, payload.data() + n))
                    calls.push_back(std::move(c));
            }
        }
        take(calls);
        std::fclose(f);
        std::printf("rw: %u resource entries, %zu decoded (%u not in a known layout), %zu batches\n", entries, r.meshes.size(), failed,
                    r.decoded.size());
        return true;
    }

    // --rw --draw: the decoded batches as the game's registry (rw/rw_hooks.cpp): the replayed VU1 sends tokens
    std::vector<Run::Decoded> g_tokens;
    uint32_t tokenFind(uint64_t hash, uint32_t n)
    {
        auto [lo, hi] = g_run.decoded.equal_range(hash);
        for (auto it = lo; it != hi; ++it)
            if (it->second.count == n)
            {
                g_tokens.push_back(it->second);
                return static_cast<uint32_t>(g_tokens.size());
            }
        return 0;
    }
    const rwobj::RwObjectVertex *tokenMesh(uint32_t source, uint32_t n)
    {
        return source && source <= g_tokens.size() && g_tokens[source - 1].count == n ? g_tokens[source - 1].verts : nullptr;
    }
    const float *tokenSkin(uint32_t source, uint32_t n)
    {
        return source && source <= g_tokens.size() && g_tokens[source - 1].count == n ? g_tokens[source - 1].skin : nullptr;
    }

    // --rw: the object's vertices replaced by those of its decoded batch (unlit colours scaled as rw_native does)
    const uint8_t *substituteRw(const uint8_t *packet, const rwobj::RwObjectHeader &h, uint64_t &source)
    {
        Run &r = g_run;
        const auto *v = reinterpret_cast<const rwobj::RwObjectVertex *>(rwobj::vertexData(packet, h));
        auto [lo, hi] = r.decoded.equal_range(xyzHash(v, h.nVerts));
        for (auto it = lo; it != hi; ++it)
        {
            if (it->second.count != h.nVerts)
                continue;
            const bool lit = (h.flags & rwobj::FLit) != 0u;
            r.substitute.assign(packet, packet + rwobj::packetBytes(h.nVerts, h.nLights, h.flags));
            auto *out = reinterpret_cast<rwobj::RwObjectVertex *>(const_cast<uint8_t *>(rwobj::vertexData(r.substitute.data(), h)));
            bool same = true;
            uint32_t diffUv = 0, diffCol = 0, diffNrm = 0;
            for (uint32_t k = 0; k < h.nVerts; ++k)
            {
                rwobj::RwObjectVertex d = it->second.verts[k];
                if (!lit)
                    for (int i = 0; i < 4; ++i)
                        d.col[i] *= h.scale[i];
                // colours: rw_native scales the unlit ones in the VU rounding mode (1 ulp, the same byte)
                bool col = true;
                for (int i = 0; i < 4; ++i)
                    col = col && std::fabs(d.col[i] - v[k].col[i]) <= 1e-4f * std::max(1.0f, std::fabs(v[k].col[i]));
                const bool uv = !std::memcmp(d.uv, v[k].uv, 8), nrm = !lit || !std::memcmp(d.nrm, v[k].nrm, 12);
                diffUv += !uv, diffCol += !col, diffNrm += !nrm;
                same = same && uv && col && nrm;
                std::memcpy(&out[k], &d, sizeof(d));
            }
            ++r.matched;
            r.fieldDiffs += !same;
            if (!same && std::getenv("RWRENDER_DIFFS"))
                std::printf("diff %u verts lit %d: uv %u col %u nrm %u\n", h.nVerts, lit, diffUv, diffCol, diffNrm);
            source = (static_cast<uint64_t>(it->second.source) << 16) | h.nVerts;
            if (diffUv) // animated UVs (Uva pipelines): computed per draw, not those of the mesh
            {
                ++r.animatedUv;
                for (uint32_t k = 0; k < h.nVerts; ++k)
                    std::memcpy(out[k].uv, v[k].uv, 8);
                source = 0;
            }
            return r.substitute.data();
        }
        ++r.unmatched;
        if (std::getenv("RWRENDER_DIFFS"))
            std::printf("missing %u verts lit %d tag %016llx v0 %g %g %g\n", h.nVerts, (h.flags & rwobj::FLit) != 0u,
                        static_cast<unsigned long long>(h.tagLo), v[0].pos[0], v[0].pos[1], v[0].pos[2]);
        return nullptr;
    }

    uint64_t meshHash(const uint8_t *packet, const rwobj::RwObjectHeader &h)
    {
        const uint8_t *v = rwobj::vertexData(packet, h);
        uint64_t x = 0xCBF29CE484222325ull;
        if (!v)
            return x;
        for (size_t i = 0; i < h.nVerts * sizeof(rwobj::RwObjectVertex); ++i)
            x = (x ^ v[i]) * 0x100000001B3ull;
        return x;
    }

    bool vertexStage(const uint8_t *packet, const rwobj::RwObjectHeader &h, std::vector<GSVertex> &verts)
    {
        Run &r = g_run;
        const uint32_t index = r.index++;
        if (r.list)
        {
            const uint64_t prim = (h.tagLo >> 47) & 0x7FFu, key = meshHash(packet, h);
            const GSContext &ctx = r.gs->m_ctx[(prim >> 9) & 1u];
            ++r.occurrences[key];
            char line[256];
            std::snprintf(line, sizeof(line), "%4u %4u v %2u l %s%s | prim %u iip %u tme %u fge %u abe %u | ate %u zte %u ztst %u zmsk %u | mesh %016llx",
                          index, h.nVerts, h.nLights, (h.flags & rwobj::FLit) ? "lit" : "   ", (h.flags & rwobj::FFog) ? " fog" : "    ",
                          static_cast<unsigned>(prim & 7u), static_cast<unsigned>(prim >> 3 & 1u), static_cast<unsigned>(prim >> 4 & 1u),
                          static_cast<unsigned>(prim >> 5 & 1u), static_cast<unsigned>(prim >> 6 & 1u), static_cast<unsigned>(ctx.test & 1u),
                          static_cast<unsigned>(ctx.test >> 16 & 1u), static_cast<unsigned>(ctx.test >> 17 & 3u), ctx.zbuf.zmask ? 1u : 0u,
                          static_cast<unsigned long long>(key));
            r.lines.emplace_back(line);
        }
        if (r.cpu || (!r.only.empty() && !r.only.count(index)))
            return false;
        uint64_t source = 0;
        if (r.rw && !(h.flags & (rwobj::FMesh | rwobj::FSkinInline)))
            if (const uint8_t *sub = substituteRw(packet, h, source))
                packet = sub;
        if (!r.renderer->transform(packet, h, verts, source))
            return false;
        static thread_local std::vector<GSVertex> ref;
        rwobj::vertices(packet, h, ref);
        for (size_t k = 0; k < verts.size(); ++k)
            r.diff.add(verts[k], ref[k]);
        if (h.flags & rwobj::FSkin)
        {
            // the bounds the backend projects (prepare) must hold every skinned vertex: compared on the screen
            ++r.skinTokens;
            const auto *b = r.renderer->skinnedBounds(packet, h);
            bool outside = !b;
            const auto *mv = reinterpret_cast<const rwobj::RwObjectVertex *>(rwobj::vertexData(packet, h));
            const float *w = rwobj::skinWeights(packet, h);
            for (uint32_t k = 0; b && mv && w && k < h.nVerts; ++k)
            {
                rwobj::RwObjectVertex v = mv[k];
                rwobj::skin(rwobj::bones(packet, h), w + 4u * k, v, true);
                for (int i = 0; i < 3; ++i)
                    outside = outside || v.pos[i] < b->lo[i] || v.pos[i] > b->hi[i];
            }
            r.skinOutside += outside;
        }
        ++r.native;
        return true;
    }

    // GLES 3.0 context of the vertex stage (PS2X_GL_ES=1), as gs_gpu_backend's on the PC: GLFW through EGL
    GLFWwindow *openGlesContext()
    {
        constexpr int kVisible = 0x00020004, kClientApi = 0x00022001, kCreationApi = 0x0002200B, kMajor = 0x00022002, kMinor = 0x00022003;
        glfwDefaultWindowHints();
        glfwWindowHint(kVisible, 0);
        glfwWindowHint(kClientApi, 0x00030002); // OpenGL ES
        glfwWindowHint(kCreationApi, 0x00036002); // EGL
        glfwWindowHint(kMajor, 3);
        glfwWindowHint(kMinor, 0);
        GLFWwindow *w = glfwCreateWindow(16, 16, "rwrender", nullptr, nullptr);
        if (w)
            glfwMakeContextCurrent(w);
        return w;
    }
}

int main(int argc, char **argv)
{
    const char *path = nullptr, *outDir = nullptr, *vuPath = nullptr;
    int repeat = 1;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        if (a == "--repeat" && i + 1 < argc)
            repeat = std::max(1, std::atoi(argv[++i]));
        else if (a == "--vu" && i + 1 < argc)
            vuPath = argv[++i];
        else if (a == "--out" && i + 1 < argc)
            outDir = argv[++i];
        else if (a == "--only" && i + 1 < argc)
            for (char *p = argv[++i]; *p;)
            {
                g_run.only.insert(static_cast<uint32_t>(std::strtoul(p, &p, 10)));
                while (*p == ',')
                    ++p;
            }
        else if (a == "--cpu")
            g_run.cpu = true;
        else if (a == "--rw" && i + 1 < argc)
        {
            if (!loadRw(argv[++i], g_run))
            {
                std::fprintf(stderr, "cannot read %s\n", argv[i]);
                return 1;
            }
            g_run.rw = true;
        }
        else if (a == "--skin")
            g_run.skin = true, setenv("PS2X_RWSKIN", "1", 0);
        else if (a == "--draw")
            setenv("PS2X_RWGPU", "1", 1), setenv("PS2X_GS_GPU_STATS", "1", 0);
        else if (a == "--list")
            g_run.list = true;
        else
            path = argv[i];
    }
    Capture cap;
    if (!vuPath || !loadCapture(path, cap))
    {
        std::fprintf(stderr, "usage: rwrender CAPTURE.gs --vu CAPTURE.vu [--only I,J] [--cpu] [--list] [--repeat N] [--out DIR]\n");
        return 1;
    }
    setenv("PS2X_RWOBJ", "1", 0);
    if (g_run.rw && ((std::getenv("PS2X_RWGPU") && std::atoi(std::getenv("PS2X_RWGPU")) != 0) || g_run.skin))
    {
        rwobj::g_findMesh = tokenFind; // the VU replay below sends tokens
        rwobj::g_mesh = tokenMesh;
        if (g_run.skin)
            rwobj::g_meshSkin = tokenSkin;
    }
    // PS2X_RWNEAR=1: the VU replay runs before the backend exists; the batches that cross a w plane become FNear
    // objects (drawn by the CPU stage if the vertex stage cannot cut them)
    if (std::getenv("PS2X_RWNEAR") && std::atoi(std::getenv("PS2X_RWNEAR")) != 0)
        rwobj::g_gpuNear.store(std::getenv("PS2X_GL_ES") && std::atoi(std::getenv("PS2X_GL_ES")) != 0 ? 1 : 2);
    const std::string vuLine = substituteVu(vuPath, 1, cap.events);
    if (vuLine.empty())
    {
        std::fprintf(stderr, "cannot replay %s\n", vuPath);
        return 1;
    }

    openGpu();
    const bool es = std::getenv("PS2X_GL_ES") && std::atoi(std::getenv("PS2X_GL_ES")) != 0;
    GLFWwindow *esWindow = es ? openGlesContext() : nullptr; // GL: raylib's context, current on this thread
    if (es && !esWindow)
    {
        std::fprintf(stderr, "no GLES 3 context\n");
        return 1;
    }
    auto renderer = std::make_unique<buzz::rwrender::ObjectRenderer>();
    if (!renderer->init(es))
    {
        std::fprintf(stderr, "vertex stage unavailable\n");
        return 1;
    }

    std::vector<uint8_t> vram(4u << 20), replayed;
    GSRegisters priv{};
    auto gsOwner = std::make_unique<GS>(); // destroyed before the window: its GPU worker uses the shared context
    GS &gs = *gsOwner;
    gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &priv);
    g_run.renderer = renderer.get();
    g_run.gs = &gs;
    const bool draw = std::getenv("PS2X_RWGPU") && std::atoi(std::getenv("PS2X_RWGPU")) != 0;

    if (!draw)
        rwobj::g_vertexStage = vertexStage;
    double best = 1e30;
    std::vector<uint8_t> scratch(1u << 20);
    for (int r = 0; r < repeat; ++r)
    {
        if (!gs.loadCaptureState(cap.initial.data(), cap.initial.size()))
        {
            std::fprintf(stderr, "state does not match this runtime build\n");
            return 1;
        }
        g_run.index = g_run.native = 0;
        g_run.diff = VertexDiff{};
        g_run.list = g_run.list && r == 0;
        renderer->resetStats();
        const auto t0 = std::chrono::steady_clock::now();
        play(gs, priv, cap.events, scratch);
        gs.saveCaptureState(replayed);
        best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    rwobj::g_vertexStage = nullptr;

    for (std::string &line : g_run.lines)
    {
        const uint64_t key = std::strtoull(line.c_str() + line.rfind(' ') + 1, nullptr, 16);
        std::printf("%s x%u\n", line.c_str(), g_run.occurrences[key]);
    }
    const Frame ref = displayed(cap.final), got = displayed(replayed);
    const Diff d = compare(ref, got);
    const auto &s = renderer->stats();
    const VertexDiff &v = g_run.diff;
    std::fputs(vuLine.c_str(), stdout);
    std::printf("%s %ux%u PSNR %.1f dB, %.2f%% px differ, %zu px > 8 | %u/%u objects on the GPU stage, %llu meshes (%llu hits, %.1f KB uploaded) | %s %.2f ms\n",
                es ? "gles" : "gl", got.width, got.height, d.psnr, d.differing, d.over8, g_run.native, g_run.index,
                static_cast<unsigned long long>(s.meshes), static_cast<unsigned long long>(s.meshHits), s.uploadBytes / 1024.0,
                repeat > 1 ? "best" : "time", best);
    std::printf("vertices: %llu, %llu differ from the CPU stage (max %.4f px, z %.0f, colour %d, fog %d, STQ %.2e) | GPU stage %s\n",
                static_cast<unsigned long long>(v.vertices), static_cast<unsigned long long>(v.differing), v.xy, v.z, v.colour, v.fog, v.st,
                s.timedDraws ? (std::to_string(s.gpuNs / 1000.0 / s.timedDraws).substr(0, 5) + " us/object, " +
                                std::to_string(static_cast<double>(s.gpuNs) / std::max<uint64_t>(1, s.vertices)).substr(0, 5) + " ns/vertex").c_str()
                             : "not timed");
    if (draw && g_run.rw)
        std::printf("rw: %zu tokens (objects drawn from the guest meshes without their vertices)\n", g_tokens.size());
    else if (g_run.skin)
        std::printf("rw: %zu tokens, %u skinned on the GPU stage (%u with a vertex outside their bounds)\n", g_tokens.size(),
                    g_run.skinTokens, g_run.skinOutside);
    else if (g_run.rw)
        std::printf("rw: %u objects drawn from the guest meshes (%u with a field differing from the object, %u of them animated UVs: "
                    "the object's), %u not found\n", g_run.matched, g_run.fieldDiffs, g_run.animatedUv, g_run.unmatched);
    if (outDir)
        writeImages(outDir, ref, got, d);
    std::fflush(stdout);
    gsOwner.reset();
    renderer.reset();
    if (esWindow)
    {
        glfwDestroyWindow(esWindow);
        glfwMakeContextCurrent(static_cast<GLFWwindow *>(GetWindowHandle()));
    }
    CloseWindow();
    return 0;
}
