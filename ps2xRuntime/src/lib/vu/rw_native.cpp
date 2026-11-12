// buzz-native: native version of RenderWare's G3_GenericPER VU1 micro-program (sky2 PDS pipeline, the most used one
// in Buzz), and of G3_UvaPER (the same with a UV transform pass, see kPrograms; PS2X_RWNATIVE_UVA=0 leaves it). Each batch is an MSCAL 0 of that program (setup, then the batch) or an MSCNT that resumes it at its end
// (0x2aa8, JR to 0x138: the batch with the previous setup's registers): it lights the vertices uploaded at TOP,
// transforms them, writes a GIF packet to the buffer in vi14 and XGKICKs it, then stops (E bit at 0x2a98). The native
// version reproduces, operation by operation and with the loose VU arithmetic (round to zero, DAZ/FTZ, fused MADD,
// clamped operands), the paths whose output it can match exactly:
//   - lighting: no light, or a list of ambient (2), directional (1) and point (128) lights; no morphing (q3fc.w == 0)
//   - transform: switch 422 (no clipping, no fog), switches 608 and 987 when every vertex is inside the clip volume
//     (fog) or when the whole batch is culled
// Batches with vertices outside the clip volume are clipped here (not as the VU1's clipper: the triangles wholly inside
// are exact, the new vertices of the clipped ones differ; checked as images by tools/rwnative/rwclipcmp.py);
// PS2X_RWNATIVE_CLIP=0 leaves them to the VU1. Also the skinning pass of the G3xd skin pipelines (A4DSkinGenericPER,
// A4DSkinGemPER), after which their VU1 program goes on (PS2X_RWNATIVE_SKIN=0 leaves it to the VU1). Voie V20:
// G3_SkinGemGenericPER (PS2X_RWSKINGEM=1, runGemNative after the skinning pass) and the G3xd setups with one vertex
// (PS2X_RWXDSETUP=1). Everything else runs on the VU1. Reference model and microcode
// walk-through: tools/rwnative/generic_ref.py.
// On by default; PS2X_RWNATIVE=0 disables it, 2 also runs the VU1 and compares every batch (counts printed every 10 s).
// PS2X_RWGPU=3: an MSCAL beyond the code memory is the marker of a guest mesh whose instance data was not sent
// (rw/rw_hooks.cpp, gs_rw_object.h): its batches become tokens, culled ones nothing, the others run from the registry.
#pragma GCC optimize("fp-contract=off")
#include "runtime/ps2_vu1.h"
#include "runtime/ps2_memory.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_rw_object.h"

#include "runtime/ps2_simd.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <unordered_map>
#include <vector>

// ps2_vu1_core.cpp sets it in execute(), before the MSCAL replaces the pc (defined below)
extern thread_local uint32_t g_rwNativeStopPc;
void rwNativeLeftOnVu(const uint8_t *vuCode, uint32_t codeSize, uint32_t startPC, bool continuation, uint32_t itop, uint64_t ns);

namespace
{
    // FNV-1a of the code the program can reach (0..0x2ab8: up to the JR of an MSCNT continuation and its delay slot)
    // in the G3_GenericPER images Buzz uploads; other pipelines are often loaded after it
    // A known block of microcode: recognised the first time by its FNV-1a (skip: 8 bytes left out, an instruction that
    // differs between images), then by comparison with that copy (hashing kilobytes at each code upload or batch cost
    // more than the native batches themselves)
    struct CodeRef
    {
        uint64_t hash;
        uint32_t size;
        uint32_t skip; // offset of the 8 bytes not compared, or ~0u
        std::vector<uint8_t> ref;
        bool matches(const uint8_t *code, uint32_t available)
        {
            if (size > available)
                return false;
            if (!ref.empty())
            {
                if (skip == ~0u)
                    return std::memcmp(code, ref.data(), size) == 0;
                return std::memcmp(code, ref.data(), skip) == 0 &&
                       std::memcmp(code + skip + 8u, ref.data() + skip + 8u, size - skip - 8u) == 0;
            }
            uint64_t h = 1469598103934665603ull;
            for (uint32_t i = 0; i < size; ++i)
                if (skip == ~0u || i < skip || i >= skip + 8u)
                    h = (h ^ code[i]) * 1099511628211ull;
            if (h != hash)
                return false;
            ref.assign(code, code + size);
            return true;
        }
    };

    // (code generation, address) -> whether a CodeRef is there: the pipelines alternate between batches
    struct CodeRefCache
    {
        uint64_t generation[4] = {~0ull, ~0ull, ~0ull, ~0ull};
        uint32_t start[4] = {};
        bool found[4] = {};
        unsigned next = 0;
        bool lookup(CodeRef &block, uint64_t gen, uint32_t at, const uint8_t *code, uint32_t codeSize)
        {
            for (int i = 0; i < 4; ++i)
                if (generation[i] == gen && start[i] == at)
                    return found[i];
            const unsigned i = next++ & 3u;
            generation[i] = gen;
            start[i] = at;
            found[i] = at < codeSize && block.matches(code + at, codeSize - at);
            return found[i];
        }
    };

    // The programs handled: G3_GenericPER, G3_SkinUvaPER (GenericPER whose conversion pass is replaced by a skinning
    // pass, see skinGeneric), and G3_UvaPER, the same with a UV transform pass after the lighting
    // (uv = q958 + q956 * u + q957 * v, written back over each vertex's qword 1, 4 vertices at a time), its code 21
    // instructions further (variants 443, 629, 1008) and its packet buffers at 544 and 750.
    struct Program
    {
        const char *name;
        uint64_t hash;      // FNV-1a of the code the program can reach
        uint32_t span;      // up to the JR of an MSCNT continuation and its delay slot
        uint32_t resumePc;  // where the program ends; an MSCNT resumes there and jumps to 0x138
        uint32_t out;       // vi14 after the setup: qword of the packet the program kicks
        uint32_t other;     // vi13 after the setup; the two swap after each kick
        int variantBase;    // added to GenericPER's variant addresses (422, 608, 987)
        bool uvTransform;
        bool skin;          // a skinning pass instead of GenericPER's conversion pass (see skinGeneric)
        bool gem;           // G3_GemGenericPER: variants 444 / 646 for 422 / 608, the rest in runGem
    };
    constexpr Program kPrograms[] = {
        {"G3_GenericPER", 0x4dc1c45e778f1d8dull, 0x2ab8u, 0x2aa8u, 764u, 552u, 0, false, false, false},
        {"G3_UvaPER", 0x7cd53dc43390320aull, 0x2b60u, 0x2b50u, 750u, 544u, 21, true, false, false},
        {"G3_SkinUvaPER", 0x0bf5d3840ff68c34ull, 0x2d88u, 0x2d78u, 565u, 430u, 90, false, true, false},
        {"G3_GemGenericPER", 0x07c0cf309ebf2a35ull, 0x2b70u, 0x28a8u, 786u, 617u, 0, false, false, true},
        // voie V20, PS2X_RWSKINGEM=1: GemGenericPER whose conversion passes are G3_SkinUvaPER's skinning passes (the
        // unlit one also skins the normals, for the environment pass): code 76 instructions further from 0x1e0
        // (variants 520 / 722), buffers 360, 473 / 436, 586 / 512; the rest as GemGenericPER (runGemNative)
        {"G3_SkinGemGenericPER", 0xc1adbbc0f4812223ull, 0x2dd0u, 0x2b08u, 586u, 473u, 76, false, true, true},
    };
    bool skinGemWanted()
    {
        static const bool s_on = std::getenv("PS2X_RWSKINGEM") && std::atoi(std::getenv("PS2X_RWSKINGEM")) != 0;
        return s_on;
    }
    bool skinGemClipWanted()
    {
        static const bool s_on = std::getenv("PS2X_RWSKINGEM") && std::atoi(std::getenv("PS2X_RWSKINGEM")) >= 2;
        return s_on;
    }

    int mode()
    {
        static const int s_mode = std::getenv("PS2X_RWNATIVE") ? std::atoi(std::getenv("PS2X_RWNATIVE")) : 1;
        return s_mode;
    }

    using V = __m128;
    inline V clampv(V v)
    {
        __m128i bits = _mm_min_epi32(_mm_castps_si128(v), _mm_set1_epi32(0x7F7FFFFF));
        bits = _mm_min_epu32(bits, _mm_set1_epi32(static_cast<int>(0xFF7FFFFFu)));
        return _mm_castsi128_ps(bits);
    }
    inline V ld(const uint8_t *d, uint32_t q) { return clampv(_mm_loadu_ps(reinterpret_cast<const float *>(d + q * 16u))); }
    inline __m128i ldi(const uint8_t *d, uint32_t q) { return _mm_loadu_si128(reinterpret_cast<const __m128i *>(d + q * 16u)); }
    inline V bc(V v, int i)
    {
        switch (i)
        {
        case 0: return _mm_shuffle_ps(v, v, _MM_SHUFFLE(0, 0, 0, 0));
        case 1: return _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 1, 1, 1));
        case 2: return _mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 2, 2, 2));
        default: return _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 3, 3, 3));
        }
    }
    inline float lane(V v, int i)
    {
        float f[4];
        _mm_storeu_ps(f, v);
        return f[i];
    }
    inline V setLane(V v, int i, float x)
    {
        float f[4];
        _mm_storeu_ps(f, v);
        f[i] = x;
        return _mm_loadu_ps(f);
    }
    // each VU FMAC result is clamped like the next instruction's operand clamp would see it
    inline V mul(V a, V b) { return clampv(_mm_mul_ps(a, b)); }
    inline V add(V a, V b) { return clampv(_mm_add_ps(a, b)); }
    inline V sub(V a, V b) { return clampv(_mm_sub_ps(a, b)); }
    inline V madd(V a, V b, V acc) { return clampv(_mm_fmadd_ps(a, b, acc)); }   // acc + a * b
    inline V msub(V a, V b, V acc) { return clampv(_mm_fnmadd_ps(a, b, acc)); }  // acc - a * b
    inline V vmax(V a, V b) { return _mm_max_ps(a, b); }
    inline V vmin(V a, V b) { return _mm_min_ps(a, b); }
    inline V itof0(__m128i i) { return _mm_cvtepi32_ps(i); }
    inline float normalizeResult(float r)
    {
        uint32_t b;
        std::memcpy(&b, &r, 4);
        if ((b & 0x7F800000u) == 0x7F800000u)
            return std::signbit(r) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        return r;
    }
    inline float vuDiv(float num, float den)
    {
        if (den == 0.0f)
            return std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        return normalizeResult(num / den);
    }
    inline float vuRsqrt(float num, float radicand)
    {
        const float den = std::sqrt(std::fabs(radicand));
        if (den == 0.0f)
            return std::signbit(num) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        return normalizeResult(num / den);
    }
    inline int32_t ftoi(float v, double scale)
    {
        const double s = static_cast<double>(v) * scale;
        return s >= static_cast<double>(std::numeric_limits<int32_t>::max()) ? std::numeric_limits<int32_t>::max()
             : s <= static_cast<double>(std::numeric_limits<int32_t>::min()) ? std::numeric_limits<int32_t>::min()
                                                                             : static_cast<int32_t>(s);
    }
    inline void st4(uint8_t *out, V v)
    {
        _mm_storeu_ps(reinterpret_cast<float *>(out), v);
    }
    inline uint32_t clipFlags(V c)
    {
        uint32_t wBits;
        float w = lane(c, 3);
        std::memcpy(&wBits, &w, 4);
        const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
        uint32_t flags = 0;
        for (int k = 0; k < 3; ++k)
        {
            float x = lane(c, k);
            int32_t b;
            std::memcpy(&b, &x, 4);
            if (b > limit)
                flags |= 1u << (2 * k);
            if (static_cast<int32_t>(static_cast<uint32_t>(b) ^ 0x80000000u) > limit)
                flags |= 2u << (2 * k);
        }
        return flags;
    }

    struct Stats
    {
        std::atomic<uint64_t> drawn{0}, culled{0}, fallback{0}, verified{0}, mismatched{0}, vuCycles{0}, vuVerts{0};
        std::atomic<uint64_t> continued{0}; // batches started by an MSCNT among drawn, culled and clipped
        std::atomic<uint64_t> clipped{0}, clipSwapped{0}, clipFxMismatched{0}; // verify: VU1 buffers swapped after it
        std::atomic<uint64_t> skinned{0}, skinMismatched{0};                   // G3xd skinning passes
        std::atomic<uint64_t> xdPass2{0}, xdMismatched{0};
        std::atomic<uint64_t> gemDrawn{0}, gemCulled{0}, gemFallback{0}, gemVerified{0}, gemMismatched{0}; // GemGenericPER                     // and whole xd batches (second pass native too)
        std::atomic<uint64_t> reasons[8]{};
        std::atomic<uint64_t> fallbackVertsBySwitch[16]{}; // vertices of the batches left to the VU1, by switch & 0xF
        std::atomic<uint64_t> clipVerts{0};
    };
    Stats g_stats;
    const char *kReasonNames[8] = {"morph", "switch", "light", "clip", "bounds", "kick", "nonfinite", "other"};
    enum Reason { RMorph, RSwitch, RLight, RClip, RBounds, RKick, RNonFinite, ROther };

    // Per-program counters (one per kPrograms entry, plus one for the G3xd skinning passes of runRwNative's
    // skinEntry > 0 branch, which is not one of kPrograms): batches by outcome, vertices (itop) of the drawn and
    // clipped ones, and the CPU time spent computing the batch natively (generic()/skinGeneric()/runGemNative(), or
    // skinPass() + the pass2 helpers for the skinning entry), regardless of outcome.
    struct ProgStats
    {
        std::atomic<uint64_t> drawn{0}, clipped{0}, culled{0}, fallback{0}, verts{0}, ns{0};
    };
    constexpr int kSkinProgIndex = 5; // the G3xd skinning passes, not a kPrograms entry
    ProgStats g_progStats[6];
    const char *kProgStatNames[6] = {"G3_GenericPER", "G3_UvaPER", "G3_SkinUvaPER", "G3_GemGenericPER", "G3_SkinGemGenericPER", "G3xd_skin"};

    struct SkinStats
    {
        std::atomic<uint64_t> tokens{0}, unknown{0}, differ{0}, palette{0}, unaligned{0}, verified{0}, verifyBad{0};
        std::atomic<uint64_t> tokenVerts{0}, paletteVerts{0}, unknownVerts{0}, paletteSpan[8]{}; // span of bones used, by 16
        std::atomic<uint64_t> boundsTokens{0}, boundsCulled{0}; // PS2X_RWSKIN=2: judged on the bounds, without skinGeneric
        double verifyMax = 0; // largest vertex error seen in verify mode (pixels, colour and fog units), VuWorker only
        void print() const
        {
            std::fprintf(stderr, "[rwnative] skinned tokens=%llu, not tokens: unknown mesh %llu, fields differ %llu, more than 70 bones %llu, bone offset not a multiple of 4 %llu | verify: %llu ok, %llu differ, max error %g\n",
                         static_cast<unsigned long long>(tokens.load()), static_cast<unsigned long long>(unknown.load()),
                         static_cast<unsigned long long>(differ.load()), static_cast<unsigned long long>(palette.load()),
                         static_cast<unsigned long long>(unaligned.load()),
                         static_cast<unsigned long long>(verified.load()), static_cast<unsigned long long>(verifyBad.load()), verifyMax);
            std::fprintf(stderr, "[rwnative] skinned on the bounds (no skinning pass): tokens %llu, culled %llu\n",
                         static_cast<unsigned long long>(boundsTokens.load()), static_cast<unsigned long long>(boundsCulled.load()));
            std::fprintf(stderr, "[rwnative] skinned vertices: tokens %llu, unknown mesh %llu, beyond the palette %llu; bones used beyond 70 (lowest..highest, by 16): %llu %llu %llu %llu %llu %llu %llu %llu\n",
                         static_cast<unsigned long long>(tokenVerts.load()), static_cast<unsigned long long>(unknownVerts.load()),
                         static_cast<unsigned long long>(paletteVerts.load()), static_cast<unsigned long long>(paletteSpan[0].load()),
                         static_cast<unsigned long long>(paletteSpan[1].load()), static_cast<unsigned long long>(paletteSpan[2].load()),
                         static_cast<unsigned long long>(paletteSpan[3].load()), static_cast<unsigned long long>(paletteSpan[4].load()),
                         static_cast<unsigned long long>(paletteSpan[5].load()), static_cast<unsigned long long>(paletteSpan[6].load()),
                         static_cast<unsigned long long>(paletteSpan[7].load()));
        }
        ~SkinStats()
        {
            if (tokens.load() || unknown.load())
                print();
        }
    } g_skinStats;

    void xdReport();
    bool xdWanted();
    void xdTokenReport();
    void xdSetupReport();
    void xdShadowReport();
    void report()
    {
        // PS2X_RWNATIVE_REPORT=seconds between the count lines (default 10, 0: after every batch)
        static const int s_every = std::getenv("PS2X_RWNATIVE_REPORT") ? std::atoi(std::getenv("PS2X_RWNATIVE_REPORT")) : 10;
        static auto s_last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - s_last < std::chrono::seconds(s_every))
            return;
        s_last = now;
        char reasons[256] = {0};
        int n = 0;
        for (int i = 0; i < 8; ++i)
            if (const uint64_t r = g_stats.reasons[i].load())
                n += std::snprintf(reasons + n, sizeof(reasons) - n, " %s=%llu", kReasonNames[i], static_cast<unsigned long long>(r));
        char sws[256] = {0};
        int m = 0;
        for (int i = 0; i < 16; ++i)
            if (const uint64_t v = g_stats.fallbackVertsBySwitch[i].load())
                m += std::snprintf(sws + m, sizeof(sws) - m, " sw%x=%llu", i, static_cast<unsigned long long>(v));
        std::fprintf(stderr, "[rwnative] fallback vertices by switch:%s (clipping: %llu)\n", sws,
                     static_cast<unsigned long long>(g_stats.clipVerts.load()));
        const uint64_t verts = g_stats.vuVerts.load();
        std::fprintf(stderr, "[rwnative] skinning passes=%llu (verify: differing %llu), whole xd batches (A4DSkinGenericPER, A4DSkinGemPER)=%llu (verify: differing %llu)\n",
                     static_cast<unsigned long long>(g_stats.skinned.load()), static_cast<unsigned long long>(g_stats.skinMismatched.load()),
                     static_cast<unsigned long long>(g_stats.xdPass2.load()), static_cast<unsigned long long>(g_stats.xdMismatched.load()));
        if (g_skinStats.tokens.load() || g_skinStats.unknown.load())
            g_skinStats.print();
        xdReport();
        if (xdWanted())
            xdTokenReport();
        xdSetupReport();
        xdShadowReport();
        std::fprintf(stderr, "[rwnative] GemGenericPER drawn=%llu culled=%llu fallback=%llu verified=%llu mismatched=%llu\n",
                     static_cast<unsigned long long>(g_stats.gemDrawn.load()), static_cast<unsigned long long>(g_stats.gemCulled.load()),
                     static_cast<unsigned long long>(g_stats.gemFallback.load()), static_cast<unsigned long long>(g_stats.gemVerified.load()),
                     static_cast<unsigned long long>(g_stats.gemMismatched.load()));
        std::fprintf(stderr, "[rwnative] clipped=%llu (verify: buffers swapped %llu, other side effects differing %llu)\n",
                     static_cast<unsigned long long>(g_stats.clipped.load()), static_cast<unsigned long long>(g_stats.clipSwapped.load()),
                     static_cast<unsigned long long>(g_stats.clipFxMismatched.load()));
        std::fprintf(stderr, "[rwnative] drawn=%llu culled=%llu (continued=%llu) fallback=%llu (%s ) verified=%llu mismatched=%llu vu-cycles/vertex=%.1f\n",
                     static_cast<unsigned long long>(g_stats.drawn.load()), static_cast<unsigned long long>(g_stats.culled.load()),
                     static_cast<unsigned long long>(g_stats.continued.load()),
                     static_cast<unsigned long long>(g_stats.fallback.load()), reasons,
                     static_cast<unsigned long long>(g_stats.verified.load()), static_cast<unsigned long long>(g_stats.mismatched.load()),
                     verts ? static_cast<double>(g_stats.vuCycles.load()) / verts : 0.0);
        for (int i = 0; i < 6; ++i)
        {
            const ProgStats &p = g_progStats[i];
            const uint64_t drawn = p.drawn.load(), clipped = p.clipped.load(), culled = p.culled.load(), fb = p.fallback.load();
            if (drawn || clipped || culled || fb)
                std::fprintf(stderr, "[rwnative] prog %s drawn=%llu clipped=%llu culled=%llu fallback=%llu verts=%llu us=%llu\n",
                             kProgStatNames[i], static_cast<unsigned long long>(drawn), static_cast<unsigned long long>(clipped),
                             static_cast<unsigned long long>(culled), static_cast<unsigned long long>(fb),
                             static_cast<unsigned long long>(p.verts.load()), static_cast<unsigned long long>(p.ns.load() / 1000ull));
        }
    }

    enum Outcome { Fallback, Culled, Drawn, Clipped };

    // Runs the batch; on Drawn, writes the packet (1 + 3 * itop qwords) to packet.
    struct SideEffects
    {
        uint32_t clipHistory = 0;   // CLIP judgements of the clip-test pass, newest in the low 6 bits
        uint32_t judgements = 0;    // how many (0: no CLIP ran)
        V transformed[0x400 / 4];   // what the clip-test pass stores over each vertex position
        bool storesTransformed = false;
        bool clipPath = false;      // the batch went through clipping: the VU1 clipper's CLIP history is not reproduced
        V vf28, vf29, vf30, vf31, vf2; // setup registers an MSCNT continuation (0x138) reuses
        uint32_t variant = 0;          // vi12, also stored to q3ff.y by the setup
        uint32_t orFlags = 0;          // clip flags of the clip-test pass, ORed over the batch's vertices
    };

    // registers an MSCNT continuation starts from (the previous batch's setup)
    struct Continuation
    {
        V vf28, vf29, vf30, vf31, vf2;
    };

    // cont: null for an MSCAL 0 batch (setup from memory), else the registers of an MSCNT continuation (0x138)
    // a vertex of a clipped polygon, in the clip-test space (x, y, w of the transformed position), with its attributes
    struct ClipVertex
    {
        float x, y, w, u, v, r, g, b, a;
    };
    inline ClipVertex lerpClip(const ClipVertex &p, const ClipVertex &q, float t)
    {
        const auto l = [t](float a, float b) { return a + (b - a) * t; };
        return {l(p.x, q.x), l(p.y, q.y), l(p.w, q.w), l(p.u, q.u), l(p.v, q.v), l(p.r, q.r), l(p.g, q.g), l(p.b, q.b), l(p.a, q.a)};
    }

    // cont: null for an MSCAL 0 batch (setup from memory), else the registers of an MSCNT continuation (0x138).
    // clipOut: null to leave the batches that need clipping to the VU1; otherwise they are clipped here (Clipped): the
    // batch's own primitive with every triangle that is not wholly inside skipped (ADC, as the VU1 does), then the
    // inside parts of the crossing triangles as a triangle list, both in clipOut. Not bit for bit the VU1's clipper (the
    // new vertices differ), the triangles inside are.
    // uvs: the UV transform pass's results for UvaPER (null: the uvs in memory)
    // vd, vtop: where the vertices are read (d, top; for a skinned program, the vertices the skinning pass leaves, with
    // their colours and normals already floats)
    // the setup (0x0000..0x0130): object -> clip rows (vf28..vf31) and screen offset (vf2) from the constants
    inline void setupFromMemory(const uint8_t *d, V &m0, V &m1, V &m2, V &m3, V &off)
    {
        const V cam = ld(d, 0x3f7);
        m0 = setLane(ld(d, 0x3f0), 2, 0.0f), m1 = setLane(ld(d, 0x3f1), 2, 0.0f), m2 = setLane(ld(d, 0x3f2), 2, 0.0f);
        m3 = setLane(ld(d, 0x3f3), 2, 1.0f);
        const V half = _mm_set1_ps(0.5f);
        const V h0 = mul(bc(m0, 3), half), h1 = mul(bc(m1, 3), half), h2 = mul(bc(m2, 3), half), h3 = mul(bc(m3, 3), half);
        m0 = _mm_blend_ps(m0, mul(sub(m0, h0), cam), 0x3);
        m1 = _mm_blend_ps(m1, mul(sub(m1, h1), cam), 0x3);
        m2 = _mm_blend_ps(m2, mul(sub(m2, h2), cam), 0x3);
        m3 = _mm_blend_ps(m3, sub(m3, h3), 0x3);
        m3 = _mm_blend_ps(m3, mul(m3, cam), 0x7);
        off = ld(d, 0x3f8);
        off = _mm_blend_ps(off, add(off, ld(d, 0x3f9)), 0x3);
        off = setLane(off, 3, 0.0f);
    }

    // the variant of an MSCAL 0 from the switch word (q3ff.x): 422, 608, 987, or 0 (left to the VU1)
    inline int switchVariant(const uint8_t *d)
    {
        const uint32_t sw = static_cast<uint32_t>(_mm_cvtsi128_si32(ldi(d, 0x3ff))) & 0xFFFFu;
        return (sw & 3u) == 0u ? 422 : (sw & 0xEu) == 0xAu ? 608 : (sw & 0xEu) == 0xEu ? 987 : 0;
    }

    Outcome generic(const Program &prog, const uint8_t *d, uint32_t top, uint32_t itop, uint8_t *packet, SideEffects &fx,
                    Reason &why, const Continuation *cont, std::vector<uint8_t> *clipOut, const V *uvs,
                    const uint8_t *vd, uint32_t vtop, V *colOut = nullptr)
    {
        const auto uvOf = [&](uint32_t k) { return uvs ? uvs[k] : ld(vd, vtop + 4u * k + 1u); };
        if (itop == 0u || top + 4u * itop > 0x3c3u)
        {
            why = RBounds;
            return Fallback;
        }
        int variant;
        if (cont)
        {
            const int raw = static_cast<int>(static_cast<uint32_t>(_mm_extract_epi32(ldi(d, 0x3ff), 1)) & 0xFFFFu); // ILW.y
            variant = prog.gem ? (raw == 444 + prog.variantBase ? 422 : raw == 646 + prog.variantBase ? 608 : 0) : raw - prog.variantBase;
        }
        else
            variant = switchVariant(d); // 987: same clip test and unclipped loop as 608 (its UV load keeps W, which GIF ST ignores)
        if (variant != 422 && variant != 608 && (variant != 987 || prog.gem))
        {
            why = RSwitch;
            return Fallback;
        }
        const V surf = ld(d, 0x3fc);
        if (lane(surf, 3) != 0.0f)
        {
            why = RMorph;
            return Fallback;
        }
        V col[0x400 / 4];
        V nrm[0x400 / 4];
        V pos[0x400 / 4];
        for (uint32_t k = 0; k < itop; ++k)
            pos[k] = ld(vd, vtop + 4u * k);

        // ---- lighting (0x190..0x0d20)
        const V scale = ld(d, 0x3fb);
        const uint32_t firstType = static_cast<uint32_t>(_mm_extract_epi32(ldi(d, 0x3d4), 3)) & 0xFFFFu;
        if (firstType == 0u)
        {
            for (uint32_t k = 0; k < itop; ++k)
                col[k] = prog.skin ? ld(vd, vtop + 4u * k + 2u) : mul(itof0(ldi(d, top + 4u * k + 2u)), scale);
        }
        else
        {
            const V inv128 = _mm_set1_ps(0.0078125f);
            for (uint32_t k = 0; k < itop; ++k)
            {
                col[k] = prog.skin ? ld(vd, vtop + 4u * k + 2u) : itof0(ldi(d, top + 4u * k + 2u));
                nrm[k] = prog.skin ? ld(vd, vtop + 4u * k + 3u) : mul(itof0(ldi(d, top + 4u * k + 3u)), inv128);
            }
            const V r0 = ld(d, 0x3d0), r1 = ld(d, 0x3d1), r2 = ld(d, 0x3d2), r3 = ld(d, 0x3d3);
            const V one = _mm_set1_ps(1.0f);
            uint32_t q = 0x3d4u;
            for (;;)
            {
                if (q + 1u >= 0x3f0u)
                {
                    why = RLight;
                    return Fallback;
                }
                const uint32_t type = static_cast<uint32_t>(_mm_extract_epi32(ldi(d, q), 3)) & 0xFFFFu;
                const V c = ld(d, q), p = ld(d, q + 1u);
                // every record: direction and position in the object space (0x3d8..0x3f8)
                V acc = mul(r0, bc(p, 0));
                acc = madd(r1, bc(p, 1), acc);
                V dir = madd(r2, bc(p, 2), acc);
                acc = madd(r2, bc(p, 2), acc);
                const V lpos = madd(r3, one, acc);
                if (type == 2u) // ambient (0x4b0)
                {
                    const V amb = mul(c, bc(surf, 0));
                    for (uint32_t k = 0; k < itop; ++k)
                        col[k] = _mm_blend_ps(col[k], add(col[k], amb), 0x7);
                    q += 1u;
                }
                else if (type == 1u) // directional (0x538)
                {
                    const float negW = lane(msub(_mm_set1_ps(1.0f), bc(r3, 3), _mm_setzero_ps()), 3);
                    dir = mul(dir, _mm_set1_ps(negW));
                    const V lc = mul(c, bc(surf, 2));
                    for (uint32_t k = 0; k < itop; ++k)
                    {
                        const V pr = mul(nrm[k], dir);
                        const float x = lane(pr, 0), y = lane(pr, 1), z = lane(pr, 2);
                        float dot;
                        switch (k & 3u) // lane-dependent summation order of the 4-vertex loop
                        {
                        case 0: dot = lane(add(add(_mm_set1_ps(x), _mm_set1_ps(z)), _mm_set1_ps(y)), 0); break;
                        case 1: dot = lane(add(add(_mm_set1_ps(y), _mm_set1_ps(x)), _mm_set1_ps(z)), 0); break;
                        case 2: dot = lane(add(add(_mm_set1_ps(z), _mm_set1_ps(y)), _mm_set1_ps(x)), 0); break;
                        default: dot = lane(add(_mm_set1_ps(x), add(_mm_set1_ps(y), _mm_set1_ps(z))), 0); break;
                        }
                        const V m = vmax(_mm_set1_ps(dot), _mm_setzero_ps());
                        col[k] = _mm_blend_ps(col[k], madd(lc, m, add(col[k], _mm_setzero_ps())), 0x7);
                    }
                    q += 2u;
                }
                else if (type == 128u) // point (0x658)
                {
                    const float radius = lane(mul(p, r0), 3);
                    const float invR = vuDiv(1.0f, radius);
                    const float negInvR = lane(sub(_mm_setzero_ps(), _mm_set1_ps(invR)), 0);
                    const V lc = mul(c, bc(surf, 2));
                    for (uint32_t k = 0; k < itop; ++k)
                    {
                        const V L = sub(lpos, pos[k]);
                        const V sq = mul(L, L);
                        const float d2 = lane(add(add(bc(sq, 0), bc(sq, 2)), bc(sq, 1)), 0);
                        const V ln = mul(L, nrm[k]);
                        const float dot = lane(add(add(bc(ln, 0), bc(ln, 2)), bc(ln, 1)), 0);
                        const float rs = vuRsqrt(1.0f, d2);
                        const V m = vmax(_mm_set1_ps(dot), _mm_setzero_ps());
                        const V v12 = mul(lc, m);
                        V a = add(col[k], _mm_setzero_ps());
                        a = madd(v12, _mm_set1_ps(negInvR), a);
                        const V lit = vmax(madd(v12, _mm_set1_ps(rs), a), col[k]);
                        col[k] = _mm_blend_ps(col[k], lit, 0x7);
                    }
                    q += 2u;
                }
                else if (type == 129u || type == 130u)
                {
                    why = RLight;
                    return Fallback;
                }
                else // end of the list (0x408): clamp to 255 and scale
                {
                    const V v255 = _mm_set1_ps(255.0f);
                    for (uint32_t k = 0; k < itop; ++k)
                        col[k] = mul(vmin(col[k], v255), scale);
                    break;
                }
            }
        }

        if (colOut)
            for (uint32_t k = 0; k < itop; ++k)
                colOut[k] = col[k];
        // ---- transform (setup 0x0000..0x0130, kept in registers for a continuation)
        V m0, m1, m2, m3, off;
        if (cont)
        {
            m0 = cont->vf28;
            m1 = cont->vf29;
            m2 = cont->vf30;
            m3 = cont->vf31;
            off = cont->vf2;
        }
        else
        {
            setupFromMemory(d, m0, m1, m2, m3, off);
        }
        const V one = _mm_set1_ps(1.0f);
        fx.vf28 = m0;
        fx.vf29 = m1;
        fx.vf30 = m2;
        fx.vf31 = m3;
        fx.vf2 = off;
        fx.variant = static_cast<uint32_t>((prog.gem ? (variant == 422 ? 444 : 646) : variant) + prog.variantBase);

        auto transform = [&](uint32_t k)
        {
            V acc = mul(m3, one);
            const V p = pos[k];
            acc = _mm_blend_ps(acc, madd(m0, bc(p, 0), acc), 0xB);
            acc = _mm_blend_ps(acc, madd(m1, bc(p, 1), acc), 0xB);
            return madd(m2, bc(p, 2), acc);
        };

        uint8_t *out = packet;
        __m128i tag = ldi(d, 0x3fa);
        tag = _mm_insert_epi32(tag, static_cast<int>(0x8000u | itop), 0);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(out), tag);
        out += 16;
        auto writeVertex = [&](uint32_t k, V xyz, float q, V xyzScale, float fogLane, bool fog)
        {
            const V uv = uvOf(k);
            const V stq = mul(_mm_setr_ps(lane(uv, 0), lane(uv, 1), 1.0f, 0.0f), _mm_set1_ps(q));
            st4(out, setLane(stq, 3, 0.0f));
            out += 16;
            float c[4];
            _mm_storeu_ps(c, col[k]);
            const int32_t rgba[4] = {ftoi(c[0], 1.0), ftoi(c[1], 1.0), ftoi(c[2], 1.0), ftoi(c[3], 1.0)};
            std::memcpy(out, rgba, 16);
            out += 16;
            V s = madd(xyzScale, _mm_set1_ps(q), off);
            float sx[4];
            _mm_storeu_ps(sx, s);
            const int32_t xyzf[4] = {ftoi(sx[0], 16.0), ftoi(sx[1], 16.0), ftoi(sx[2], 16.0), fog ? ftoi(fogLane, 16.0) : 0};
            std::memcpy(out, xyzf, 16);
            out += 16;
            (void)xyz;
        };

        if (variant == 422)
        {
            for (uint32_t k = 0; k < itop; ++k)
            {
                const V v3 = transform(k);
                const float q = vuDiv(1.0f, lane(v3, 3));
                writeVertex(k, v3, q, v3, 0.0f, false);
            }
            fx.judgements = 0;
            return Drawn;
        }

        // variant 608: clip test pass (0x1300)
        const V fd = ld(d, 0x3fd), fe = ld(d, 0x3fe);
        const V cs = _mm_setr_ps(lane(fd, 1), lane(fe, 1), lane(fe, 2), 1.0f);
        uint32_t andFlags = 63u, orFlags = 0u;
        V tr[0x400 / 4];
        uint8_t flags[0x400 / 4];
        for (uint32_t k = 0; k < itop; ++k)
        {
            V v3 = transform(k);
            v3 = setLane(v3, 2, 0.0f);
            tr[k] = v3;
            V c = mul(v3, cs);
            c = setLane(c, 2, lane(madd(bc(cs, 2), bc(v3, 3), _mm_set1_ps(lane(fd, 2))), 0));
            const uint32_t f = clipFlags(c);
            flags[k] = static_cast<uint8_t>(f);
            andFlags &= f;
            orFlags |= f;
            fx.clipHistory = ((fx.clipHistory << 6) | f) & 0xFFFFFFu;
            fx.transformed[k] = v3;
        }
        {
            // the pipelined loop also judges the slot after the last vertex (not part of the cull/clip decision)
            V acc = mul(m3, one);
            const V p = ld(vd, vtop + 4u * itop);
            acc = _mm_blend_ps(acc, madd(m0, bc(p, 0), acc), 0xB);
            acc = _mm_blend_ps(acc, madd(m1, bc(p, 1), acc), 0xB);
            V v3 = setLane(madd(m2, bc(p, 2), acc), 2, 0.0f);
            V c = mul(v3, cs);
            c = setLane(c, 2, lane(madd(bc(cs, 2), bc(v3, 3), _mm_set1_ps(lane(fd, 2))), 0));
            fx.clipHistory = ((fx.clipHistory << 6) | clipFlags(c)) & 0xFFFFFFu;
        }
        fx.judgements = itop + 1u;
        fx.storesTransformed = true;
        fx.orFlags = orFlags;
        if (andFlags != 0u)
            return Culled;
        const uint64_t tmplLo = static_cast<uint64_t>(_mm_cvtsi128_si64(ldi(d, 0x3fa)));
        const uint32_t prim = static_cast<uint32_t>(tmplLo >> 47) & 0x7FFu;
        const uint32_t primType = prim & 7u;
        if (orFlags != 0u && (!clipOut || ((tmplLo >> 46) & 1u) == 0u || (primType != 3u && primType != 4u && primType != 5u)))
        {
            why = RClip;
            return Fallback;
        }
        const V f6 = ld(d, 0x3f6);
        const float fogAcc = lane(msub(bc(f6, 3), bc(f6, 2), _mm_setzero_ps()), 0);
        const float zScale = lane(m3, 2);
        for (uint32_t k = 0; k < itop; ++k)
        {
            const V v5 = tr[k];
            const float w = lane(v5, 3);
            const float fog = lane(madd(_mm_set1_ps(w), bc(f6, 2), _mm_set1_ps(fogAcc)), 0);
            const float q = vuDiv(1.0f, w);
            float f = lane(vmin(_mm_set1_ps(fog), _mm_set1_ps(255.0f)), 0);
            f = lane(vmax(_mm_set1_ps(f), _mm_setzero_ps()), 0);
            writeVertex(k, v5, q, setLane(v5, 2, zScale), f, true);
        }
        if (orFlags == 0u)
            return Drawn;

        // ---- clipping: the batch's primitive without the triangles that are not wholly inside, then their clipped parts
        fx.clipPath = true;
        const V off4 = off;
        const float offX = lane(off4, 0), offY = lane(off4, 1), offZ = lane(off4, 2);
        const float csx = lane(cs, 0), csy = lane(cs, 1), csz = lane(cs, 2), fdz = lane(fd, 2);
        const float fogMul = lane(f6, 2);
        const auto toClip = [&](uint32_t k)
        {
            const V uv = uvOf(k);
            float c[4];
            _mm_storeu_ps(c, col[k]);
            return ClipVertex{lane(tr[k], 0), lane(tr[k], 1), lane(tr[k], 3), lane(uv, 0), lane(uv, 1), c[0], c[1], c[2], c[3]};
        };
        // plane j of the clip flags (x+, x-, y+, y-, z+, z-): inside when >= 0
        const auto dist = [&](const ClipVertex &p, int j)
        {
            const float c = j < 2 ? p.x * csx : j < 4 ? p.y * csy : csz * p.w + fdz;
            return (j & 1) ? p.w + c : p.w - c;
        };
        std::vector<uint8_t> &o = *clipOut;
        o.assign(packet, packet + 16u * (1u + 3u * itop));
        uint32_t clippedVerts = 0;
        bool insideDrawn = false;
        const size_t listTag = o.size();
        o.resize(o.size() + 16u);
        ClipVertex poly[2][16];
        for (uint32_t i = 2u; i < itop; i += primType == 3u ? 3u : 1u)
        {
            const uint32_t a = primType == 5u ? 0u : i - 2u, b = i - 1u, c = i;
            const uint32_t tor = flags[a] | flags[b] | flags[c];
            if (tor == 0u)
            {
                insideDrawn = true;
                continue;
            }
            o[16u + 48u * i + 44u + 1u] |= 0x80u; // ADC: this vertex does not close a triangle
            if ((flags[a] & flags[b] & flags[c]) != 0u)
                continue;
            int n = 3, cur = 0;
            poly[0][0] = toClip(a);
            poly[0][1] = toClip(b);
            poly[0][2] = toClip(c);
            for (int j = 0; j < 6 && n >= 3; ++j)
            {
                if (!(tor & (1u << j)))
                    continue;
                int m = 0;
                for (int e = 0; e < n && m < 15; ++e)
                {
                    const ClipVertex &p = poly[cur][e], &q = poly[cur][(e + 1) % n];
                    const float dp = dist(p, j), dq = dist(q, j);
                    if (dp >= 0.0f)
                        poly[cur ^ 1][m++] = p;
                    // from the inside end: an edge shared by two triangles (or run both ways in a degenerate one)
                    // gets the same point, no sliver
                    if ((dp >= 0.0f) != (dq >= 0.0f) && m < 16)
                        poly[cur ^ 1][m++] = dp >= 0.0f ? lerpClip(p, q, dp / (dp - dq)) : lerpClip(q, p, dq / (dq - dp));
                }
                n = m;
                cur ^= 1;
            }
            for (int t = 1; t + 1 < n; ++t)
                for (int e : {0, t, t + 1})
                {
                    const ClipVertex &p = poly[cur][e];
                    const float q = 1.0f / p.w;
                    const float st[4] = {p.u * q, p.v * q, q, 0.0f};
                    const int32_t rgba[4] = {ftoi(p.r, 1.0), ftoi(p.g, 1.0), ftoi(p.b, 1.0), ftoi(p.a, 1.0)};
                    const float fog = std::min(std::max(p.w * fogMul + fogAcc, 0.0f), 255.0f);
                    const int32_t xyzf[4] = {ftoi(p.x * q + offX, 16.0), ftoi(p.y * q + offY, 16.0),
                                             ftoi(zScale * q + offZ, 16.0), ftoi(fog, 16.0)};
                    const size_t at = o.size();
                    o.resize(at + 48u);
                    std::memcpy(&o[at], st, 16);
                    std::memcpy(&o[at + 16], rgba, 16);
                    std::memcpy(&o[at + 32], xyzf, 16);
                    ++clippedVerts;
                }
        }
        if (clippedVerts == 0u && !insideDrawn)
            return Culled; // nothing left: no kick, the buffers stay (as the VU1 leaves them)
        if (clippedVerts == 0u)
            o.resize(listTag); // the first tag keeps its EOP
        else
        {
            uint64_t lo = static_cast<uint64_t>(_mm_cvtsi128_si64(ldi(d, 0x3fa)));
            lo &= ~(0x7FFFull | (1ull << 15) | (0x7FFull << 47));
            lo |= clippedVerts | (1ull << 15) | (static_cast<uint64_t>((prim & ~7u) | 3u) << 47);
            std::memcpy(&o[listTag], &lo, 8);
            std::memcpy(&o[listTag + 8], d + 0x3fa * 16 + 8, 8);
            o[1] &= 0x7Fu; // no EOP on the first tag (bit 15)
        }
        return Clipped;
    }
}

namespace
{
    // The skinning pass of the G3xd skin pipelines (A4DSkinGenericPER, A4DSkinGemPER: the same code, loaded at 0x288
    // or 0x350, entered by the MSCNT's JR vi15): each vertex (4 qwords at TOP: xyz, uv, normal int /128, weights with
    // the bone indices in their low 16 bits) gets its bones' matrices (rows at 721..724 + index) blended by its weights
    // and applied to its position and normal, written back over xyz of qwords 0 and 2; the program then goes on at
    // the end of the block (lighting, projection) with vi6 = vi10 = TOP + 4 * ITOP and vi9 = ITOP.
    constexpr uint64_t kSkinPassHash = 0xf9dffb69ae873e99ull; // FNV-1a of the block, without the instruction at +0x770
    constexpr uint32_t kSkinPassSize = 0x8a0u;
    constexpr uint32_t kSkinPassSkip = 0x770u; // LQ.xyz or LQ.xyzw vf3 depending on the image (vf3.w unused)


    // number of bones the loop uses for a vertex after the first: the highest non-zero index, within the maximum
    inline int bonesOf(const uint8_t *d, uint32_t q, int maxBones)
    {
        const uint32_t *idx = reinterpret_cast<const uint32_t *>(d + q * 16u);
        for (int b = maxBones; b > 1; --b)
            if ((idx[b - 1] & 0xFFFFu) != 0u)
                return b;
        return 1;
    }

    // V16: the G3xd batches by second pass (0 A4DSkinGenericPER, 1 A4DSkinGemPER, 2 neither) and by path (0 native,
    // 1 no native pass, 2 fog vi11, 3 generic culling vi12, 4 Gem culling: native), batches and vertices; those with an
    // ADC in a position's w; the highest palette row and bone count seen
    struct XdStats
    {
        std::atomic<uint64_t> batches[3][5]{}, verts[3][5]{}, adc{0}, adcVerts{0}, maxRow{0}, bones[5]{};
    } g_xdStats;
    void xdCount(const uint8_t *d, uint32_t top, uint32_t itop, int kind, int path)
    {
        g_xdStats.batches[kind][path].fetch_add(1, std::memory_order_relaxed);
        g_xdStats.verts[kind][path].fetch_add(itop, std::memory_order_relaxed);
        bool adc = false;
        uint32_t maxRow = 0;
        for (uint32_t k = 0; k < itop; ++k)
        {
            const uint32_t v = (top + 4u * k) & 0x3FFu;
            uint32_t w, idx[4];
            std::memcpy(&w, d + v * 16u + 12u, 4);
            std::memcpy(idx, d + ((v + 3u) & 0x3FFu) * 16u, 16);
            adc = adc || (w & 0x8000u) != 0u;
            for (int b = 0; b < 4; ++b)
                maxRow = std::max(maxRow, idx[b] & 0xFFFFu);
        }
        if (adc)
            g_xdStats.adc.fetch_add(1, std::memory_order_relaxed), g_xdStats.adcVerts.fetch_add(itop, std::memory_order_relaxed);
        if (maxRow > g_xdStats.maxRow.load(std::memory_order_relaxed))
            g_xdStats.maxRow.store(maxRow, std::memory_order_relaxed);
        const uint32_t *flags = reinterpret_cast<const uint32_t *>(d + 724u * 16u);
        g_xdStats.bones[(flags[3] & 0xFFFFu) ? 4 : (flags[2] & 0xFFFFu) ? 3 : (flags[1] & 0xFFFFu) ? 2 : 1].fetch_add(1, std::memory_order_relaxed);
    }
    void xdReport()
    {
        char line[640];
        int n = 0;
        const char *kinds[3] = {"generic", "gem", "other"}, *paths[5] = {"native", "nopass", "fog", "cull", "gemcull"};
        for (int k = 0; k < 3; ++k)
            for (int p = 0; p < 5; ++p)
                if (const uint64_t b = g_xdStats.batches[k][p].load())
                    n += std::snprintf(line + n, sizeof(line) - n, " %s/%s=%llu/%llu", kinds[k], paths[p], static_cast<unsigned long long>(b),
                                       static_cast<unsigned long long>(g_xdStats.verts[k][p].load()));
        std::fprintf(stderr, "[rwnative] xd batches (kind/path=batches/vertices):%s | with ADC %llu/%llu | max row %llu | max bones 1..4: %llu %llu %llu %llu\n", line,
                     static_cast<unsigned long long>(g_xdStats.adc.load()), static_cast<unsigned long long>(g_xdStats.adcVerts.load()),
                     static_cast<unsigned long long>(g_xdStats.maxRow.load()), static_cast<unsigned long long>(g_xdStats.bones[1].load()),
                     static_cast<unsigned long long>(g_xdStats.bones[2].load()), static_cast<unsigned long long>(g_xdStats.bones[3].load()),
                     static_cast<unsigned long long>(g_xdStats.bones[4].load()));
    }

    // outPos / outNrm: the xyz the pass writes over qwords 0 and 2 of each vertex
    void skinPass(const uint8_t *d, uint32_t top, uint32_t itop, V *outPos, V *outNrm)
    {
        const uint32_t *flags = reinterpret_cast<const uint32_t *>(d + 724u * 16u);
        const int maxBones = (flags[3] & 0xFFFFu) ? 4 : (flags[2] & 0xFFFFu) ? 3 : (flags[1] & 0xFFFFu) ? 2 : 1;
        const V one = _mm_set1_ps(1.0f), inv128 = _mm_set1_ps(0.0078125f);
        for (uint32_t k = 0; k < itop; ++k)
        {
            const uint32_t v = (top + 4u * k) & 0x3FFu;
            const int bones = k == 0u ? maxBones : bonesOf(d, (v + 3u) & 0x3FFu, maxBones);
            const uint32_t *idx = reinterpret_cast<const uint32_t *>(d + ((v + 3u) & 0x3FFu) * 16u);
            const V w = ld(d, (v + 3u) & 0x3FFu);
            V rows[4]; // 724 (translation), 721, 722, 723
            static constexpr uint32_t kRow[4] = {724u, 721u, 722u, 723u};
            for (int r = 0; r < 4; ++r)
            {
                const auto m = [&](int bone) { return ld(d, (kRow[r] + (idx[bone] & 0xFFFFu)) & 0x3FFu); };
                if (bones == 1)
                    rows[r] = m(0);
                else
                {
                    V acc = mul(m(bones - 1), bc(w, bones - 1));
                    for (int b = bones - 2; b >= 1; --b)
                        acc = madd(m(b), bc(w, b), acc);
                    rows[r] = madd(m(0), bc(w, 0), acc);
                }
            }
            const V p = ld(d, v);
            V acc = mul(rows[0], one);
            acc = madd(rows[1], bc(p, 0), acc);
            acc = madd(rows[2], bc(p, 1), acc);
            outPos[k] = madd(rows[3], bc(p, 2), acc);
            const V n = mul(itof0(ldi(d, (v + 2u) & 0x3FFu)), inv128);
            acc = mul(rows[1], bc(n, 0));
            acc = madd(rows[2], bc(n, 1), acc);
            outNrm[k] = madd(rows[3], bc(n, 2), acc);
        }
    }

    // The second pass of G3xd_A4DSkinGenericPER (0xb28..0x1300, after the skinning pass) without fog or culling
    // (vi11 = vi12 = 0): A4D lighting (an ambient and 4 directional lights at once: N.L for the 4 lights by rows
    // q1004..1006, colour = (65536 + q995 * c.x) - sum q996..999 * c.z * min(N.L, 0) (alpha: 65536 + 2 * c.x, no
    // light term), at most 65536 + 2 * q1019, with
    // c = q1019 * q1020 / 128; written as is in the packet's RGBAQ), then the projection by vf28..31 and vf2 with ST =
    // uv * q, XYZ in 12.4 and F the position's raw w (which carries the ADC of the strip). packet: 1 + 3 * itop qwords.
    constexpr uint64_t kXdGenericPass2Hash = 0xdfa6dd784175d9deull; // FNV-1a of the code from the pass to its JR
    constexpr uint32_t kXdGenericPass2Size = 0x7f0u;

    void xdGenericPass2(const uint8_t *d, uint32_t top, uint32_t itop, const V *pos, const V *nrm, const V *m,
                        V vf2, uint8_t *packet)
    {
        const V one = _mm_set1_ps(1.0f), zero = _mm_setzero_ps();
        const V vf18 = mul(ld(d, 1020u), _mm_set1_ps(0.0078125f));
        const V vf19in = ld(d, 1019u);
        const V vf16 = mul(vf19in, bc(vf18, 0)), vf17 = mul(vf19in, bc(vf18, 2));
        const V bias = _mm_set1_ps(65536.0f);                                     // ADDAi ACC, vf15 (0), I
        const V vf19 = madd(vf19in, _mm_set1_ps(2.0f), bias);                     // MADDi with I = 2
        const V vf20 = madd(setLane(ld(d, 995u), 3, 2.0f), vf16, bias);           // ACC + vf20 * vf16 (w: ADDw vf0 + vf0w)
        V lc[4];
        for (int i = 0; i < 4; ++i)
            lc[i] = mul(setLane(ld(d, 996u + static_cast<uint32_t>(i)), 3, 0.0f), vf17); // w: SUBw vf0 - vf0w
        const V r0 = ld(d, 1004u), r1 = ld(d, 1005u), r2 = ld(d, 1006u);
        // tag: yzw of q1018, x = EOP | ITOP
        std::memcpy(packet, d + 1018u * 16u, 16);
        const uint32_t tagX = 0x8000u | (itop & 0x7FFFu);
        std::memcpy(packet, &tagX, 4);
        for (uint32_t k = 0; k < itop; ++k)
        {
            // lighting
            V acc = mul(r0, bc(nrm[k], 0));
            acc = madd(r1, bc(nrm[k], 1), acc);
            const V dots = vmin(madd(r2, bc(nrm[k], 2), acc), zero);
            acc = mul(vf20, one);
            acc = msub(lc[0], bc(dots, 0), acc);
            acc = msub(lc[1], bc(dots, 1), acc);
            acc = msub(lc[2], bc(dots, 2), acc);
            const V colour = vmin(msub(lc[3], bc(dots, 3), acc), vf19);
            // projection
            const uint32_t v = (top + 4u * k) & 0x3FFu;
            V t = mul(m[3], one);
            t = _mm_blend_ps(t, madd(m[0], bc(pos[k], 0), t), 0xB);
            t = _mm_blend_ps(t, madd(m[1], bc(pos[k], 1), t), 0xB);
            t = madd(m[2], bc(pos[k], 2), t);
            const float q = vuDiv(1.0f, lane(t, 3));
            const V uv = ld(d, (v + 1u) & 0x3FFu);
            const V st = mul(_mm_setr_ps(lane(uv, 0), lane(uv, 1), 1.0f, 0.0f), _mm_set1_ps(q));
            const V xyz = madd(t, _mm_set1_ps(q), mul(vf2, one));
            float sx[4];
            _mm_storeu_ps(sx, xyz);
            int32_t xyzf[4] = {ftoi(sx[0], 16.0), ftoi(sx[1], 16.0), ftoi(sx[2], 16.0), 0};
            std::memcpy(&xyzf[3], d + v * 16u + 12u, 4); // the position's w, as loaded
            uint8_t *o = packet + 16u * (1u + 3u * k);
            st4(o, st);
            st4(o + 16, colour);
            std::memcpy(o + 32, xyzf, 16);
        }
    }

    // The second pass of G3xd_A4DSkinGemPER (0xbf0..0x1648) without fog or culling: the same A4D lighting for the
    // base pass, an environment map pass coloured min(65536 * (1 - a) + base * a, cap) (a = q989.w) and mapped by
    // U = n.(q988 * q990.z) - q990.x * q990.z, V = n.(q989 * q990.w) - q990.y * q990.w (written back over the zw of
    // each vertex's qword 1), both kicked at once: the base pass after the header the setup left in the buffer
    // (its tag's NLOOP = ITOP), then q982..q984 and a tag (EOP | ITOP, sign-extended by MFIR; yzw of q987) and the
    // environment map vertices (ST = (U, V, 1) * q, same XYZF). packet: 8 + 6 * itop qwords; envUv: U, V per vertex.
    constexpr uint64_t kXdGemPass2Hash = 0xeab6252082d3a54full;
    constexpr uint32_t kXdGemPass2Size = 0xa70u;

    // cull (vi12, 0x1030): positions projected by a clip matrix (rows of vf28..31 with xy scaled by q1021.y, q1022.y and
    // z by q1022.z, plus q1021.z), each vertex CLIP judged; F/ADC = 0xffff8000 when one of the last 3 judgements is out
    // (FCAND 0x3ffff), else the position's w. clip: the CLIP flag history, in and out.
    void xdGemPass2(const uint8_t *d, uint32_t out, uint32_t top, uint32_t itop, const V *pos, const V *nrm, const V *m,
                    V vf2, uint8_t *packet, float (*envUv)[2], bool cull, uint32_t &clip)
    {
        const V one = _mm_set1_ps(1.0f), zero = _mm_setzero_ps();
        const V vf18in = mul(ld(d, 1020u), _mm_set1_ps(0.0078125f));
        const V vf19in = ld(d, 1019u);
        const V vf13 = ld(d, 990u);
        const V vf12 = mul(vf19in, bc(vf18in, 0)), vf11 = mul(vf19in, bc(vf18in, 2));
        const V bias = _mm_set1_ps(65536.0f);
        const V cap = madd(vf19in, _mm_set1_ps(2.0f), bias);
        const V vf20 = madd(setLane(ld(d, 995u), 3, 2.0f), vf12, bias);
        const V blendBase = madd(_mm_setzero_ps(), _mm_setzero_ps(), bias); // MADDx vf18, vf0, vf0x
        V lc[4];
        for (int i = 0; i < 4; ++i)
            lc[i] = mul(setLane(ld(d, 996u + static_cast<uint32_t>(i)), 3, 0.0f), vf11);
        const V r0 = ld(d, 1004u), r1 = ld(d, 1005u), r2 = ld(d, 1006u);
        const V q989 = ld(d, 989u);
        const V vf14 = _mm_blend_ps(q989, mul(q989, bc(vf13, 3)), 0x7);
        V vf15 = _mm_blend_ps(ld(d, 988u), mul(ld(d, 988u), bc(vf13, 2)), 0x7);
        vf15 = setLane(vf15, 3, lane(sub(one, bc(vf14, 3)), 0));
        const V vf16 = mul(add(zero, bc(vf13, 0)), bc(vf13, 2));
        const V vf17 = mul(add(zero, bc(vf13, 1)), bc(vf13, 3));
        const V blendAcc = mul(blendBase, bc(vf15, 3));
        // the cull variant's clip matrix (0x1040..0x10a8)
        V cm[4];
        V scaleXY = one;
        if (cull)
        {
            const V q1021 = ld(d, 1021u), q1022 = ld(d, 1022u);
            const V s16 = _mm_setr_ps(lane(q1021, 1), lane(q1022, 1), 0.0f, 0.0f);
            for (int r = 0; r < 4; ++r)
            {
                V row = setLane(m[r], 3, lane(mul(bc(m[r], 3), one), 0));            // MULw.w
                const float z = r == 3 ? lane(madd(bc(q1022, 2), bc(m[3], 3), add(zero, bc(q1021, 2))), 0)
                                       : lane(mul(bc(q1022, 2), bc(m[r], 3)), 0);   // MADDw.z / MULw.z
                row = setLane(row, 2, z);
                row = _mm_blend_ps(row, mul(m[r], s16), 0x3);                       // MUL.xy
                cm[r] = row;
            }
            scaleXY = _mm_setr_ps(lane(q1021, 0), lane(q1022, 0), 1.0f, 1.0f);       // vf22
        }
        // headers
        std::memcpy(packet, d + out * 16u, 64);
        const uint32_t baseTag = itop & 0xFFFFu;
        std::memcpy(packet + 48, &baseTag, 4);
        uint8_t *gem = packet + 16u * (4u + 3u * itop);
        std::memcpy(gem, d + 982u * 16u, 48);
        std::memcpy(gem + 48, d + 987u * 16u, 16);
        const int32_t gemTag = static_cast<int32_t>(static_cast<int16_t>(0x8000u | (itop & 0x7FFFu)));
        std::memcpy(gem + 48, &gemTag, 4);
        for (uint32_t k = 0; k < itop; ++k)
        {
            const V n = nrm[k];
            V acc = mul(r0, bc(n, 0));
            acc = madd(r1, bc(n, 1), acc);
            const V dots = vmin(madd(r2, bc(n, 2), acc), zero);
            acc = mul(vf20, one);
            acc = msub(lc[0], bc(dots, 0), acc);
            acc = msub(lc[1], bc(dots, 1), acc);
            acc = msub(lc[2], bc(dots, 2), acc);
            const V base = vmin(msub(lc[3], bc(dots, 3), acc), cap);
            const V gemColour = vmin(madd(base, bc(vf14, 3), blendAcc), cap);
            // environment map coordinates
            acc = mul(bc(n, 0), bc(vf15, 0));
            acc = madd(bc(n, 2), bc(vf15, 2), acc);
            acc = madd(bc(n, 1), bc(vf15, 1), acc);
            const float u = lane(msub(vf16, one, acc), 0);
            acc = mul(bc(n, 0), bc(vf14, 0));
            acc = madd(bc(n, 1), bc(vf14, 1), acc);
            acc = madd(bc(n, 2), bc(vf14, 2), acc);
            const float v = lane(msub(vf17, one, acc), 0);
            envUv[k][0] = u;
            envUv[k][1] = v;
            // projection
            const uint32_t vq = (top + 4u * k) & 0x3FFu;
            V t;
            bool skipTriangle = false;
            if (cull)
            {
                V c = mul(cm[3], one);
                c = madd(cm[0], bc(pos[k], 0), c);
                c = madd(cm[1], bc(pos[k], 1), c);
                c = madd(cm[2], bc(pos[k], 2), c);
                clip = ((clip << 6) | clipFlags(c)) & 0xFFFFFFu;
                skipTriangle = (clip & 0x3FFFFu) != 0u;
                t = setLane(mul(c, scaleXY), 2, lane(m[3], 2)); // MUL.xyw by vf22, z = vf31.z
            }
            else
            {
                t = mul(m[3], one);
                t = _mm_blend_ps(t, madd(m[0], bc(pos[k], 0), t), 0xB);
                t = _mm_blend_ps(t, madd(m[1], bc(pos[k], 1), t), 0xB);
                t = madd(m[2], bc(pos[k], 2), t);
            }
            const float q = vuDiv(1.0f, lane(t, 3));
            const V qq = _mm_set1_ps(q);
            const V uv = ld(d, (vq + 1u) & 0x3FFu);
            const V stEnv = mul(_mm_setr_ps(lane(add(zero, _mm_set1_ps(u)), 0), lane(add(zero, _mm_set1_ps(v)), 0), 1.0f, 0.0f), qq);
            const V stBase = _mm_blend_ps(stEnv, mul(uv, qq), 0x3);
            const V xyz = madd(t, qq, mul(vf2, one));
            float sx[4];
            _mm_storeu_ps(sx, xyz);
            int32_t xyzf[4] = {ftoi(sx[0], 16.0), ftoi(sx[1], 16.0), ftoi(sx[2], 16.0), 0};
            if (skipTriangle)
                xyzf[3] = static_cast<int32_t>(0xFFFF8000u); // MFIR.w of 0x8000: ADC
            else
                std::memcpy(&xyzf[3], d + vq * 16u + 12u, 4);
            uint8_t *o = packet + 16u * (4u + 3u * k);
            st4(o, stBase);
            st4(o + 16, base);
            std::memcpy(o + 32, xyzf, 16);
            uint8_t *g = gem + 16u * (4u + 3u * k);
            st4(g, stEnv);
            st4(g + 16, gemColour);
            std::memcpy(g + 32, xyzf, 16);
        }
        if (cull)
        {
            // the pipelined loop also judges the slot after the last vertex (as loaded: not skinned)
            const V p = ld(d, (top + 4u * itop) & 0x3FFu);
            V c = mul(cm[3], one);
            c = madd(cm[0], bc(p, 0), c);
            c = madd(cm[1], bc(p, 1), c);
            c = madd(cm[2], bc(p, 2), c);
            clip = ((clip << 6) | clipFlags(c)) & 0xFFFFFFu;
        }
    }

    // qwords of the GIF packet at qword q of VU1 memory (tags up to EOP), as an XGKICK would send it; 0 if malformed
    uint32_t gifPacketQwords(const uint8_t *d, uint32_t q)
    {
        uint32_t at = q;
        for (int tags = 0; tags < 64; ++tags)
        {
            if (at >= 1024u)
                return 0u;
            uint64_t lo;
            std::memcpy(&lo, d + at * 16u, 8);
            const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu), flg = static_cast<uint32_t>((lo >> 58) & 3u);
            uint32_t nreg = static_cast<uint32_t>((lo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;
            at += 1u + (flg == 0u ? nloop * nreg : flg == 1u ? (nloop * nreg + 1u) / 2u : nloop);
            if ((lo >> 15) & 1u)
                return at - q;
        }
        return 0u;
    }

    inline void storeXyz(uint8_t *d, uint32_t q, V v)
    {
        float f[4];
        _mm_storeu_ps(f, v);
        std::memcpy(d + (q & 0x3FFu) * 16u, f, 12);
    }
}

namespace
{
    // PS2X_RWXD=1 (voie V16): the whole G3xd batches (A4DSkinGenericPER, A4DSkinGemPER without fog) of a guest mesh in
    // the Xd layout (rw/rw_mesh.h) as skinned tokens (gs_rw_object.h, FXd): the bone palette of rows 721 + offset, the
    // A4D lighting constants and the projection registers vf28..vf31, vf2 the setup left; skinning, lighting and
    // projection in the vertex stage (rw/rw_render.cpp, or rwobj::vertices on the CPU). A4DSkinGemPER's batch is
    // two objects, each after the A+D registers of its pass (the setup's header in the packet buffer, q982..q984).
    bool xdWanted()
    {
        static const bool s_on = std::getenv("PS2X_RWXD") && std::atoi(std::getenv("PS2X_RWXD")) != 0;
        return s_on;
    }

    // PS2X_RWVU0 (voie V26): a G3xd batch of the culling variant that straddles its volume goes as a token whose
    // triangles with a vertex out of it the GPU drops (FXdCull, gl_ClipDistance) instead of being skinned here or run by
    // the VU1: A4DSkinGemPER's and A4DSkinGenericPER's batches (PS2X_RWVU0_GENERIC=0: Gem's only)
    bool xdCullTokens(bool gem)
    {
        static const bool s_on = std::getenv("PS2X_RWVU0") && std::atoi(std::getenv("PS2X_RWVU0")) != 0;
        static const bool s_generic = !(std::getenv("PS2X_RWVU0_GENERIC") && std::atoi(std::getenv("PS2X_RWVU0_GENERIC")) == 0);
        return s_on && (gem || s_generic) && rwobj::g_gpuNear.load(std::memory_order_relaxed) >= 1;
    }

    // why a G3xd batch is not a token
    enum XdTokenReason { XdToken, XdUnknown, XdDiffer, XdPalette, XdTag, XdCull, XdKick, XdWrap, XdCulled, XdProgram, XdCullToken, XdInline, kXdReasons };
    const char *kXdReasonNames[kXdReasons] = {"tokens", "unknown-mesh", "fields-differ", "palette", "tag", "straddling", "kick", "wrap", "culled", "program",
                                              "straddling-tokens", "inline-tokens"};
    struct XdTokenStats
    {
        std::atomic<uint64_t> batches[kXdReasons]{}, verts[kXdReasons]{}, verified{0}, verifyBad{0}, markers{0}, markerRun{0};
        std::atomic<uint64_t> leanSetups{0}; // PS2X_RWXDSETUP: setups run with one vertex, their batch planned after

        double verifyMax = 0;
    } g_xdTokens;
    void xdTokenCount(XdTokenReason r, uint32_t n)
    {
        g_xdTokens.batches[r].fetch_add(1, std::memory_order_relaxed);
        g_xdTokens.verts[r].fetch_add(n, std::memory_order_relaxed);
    }
    void xdTokenReport()
    {
        char line[512];
        int n = 0;
        for (int i = 0; i < kXdReasons; ++i)
            n += std::snprintf(line + n, sizeof(line) - n, " %s=%llu/%llu", kXdReasonNames[i], static_cast<unsigned long long>(g_xdTokens.batches[i].load()),
                               static_cast<unsigned long long>(g_xdTokens.verts[i].load()));
        std::fprintf(stderr, "[rwnative] PS2X_RWXD (batches/vertices):%s | markers %llu, batches run from them %llu (setups with one vertex %llu) | verify: %llu ok, %llu differ, max error %g\n", line,
                     static_cast<unsigned long long>(g_xdTokens.markers.load()), static_cast<unsigned long long>(g_xdTokens.markerRun.load()),
                     static_cast<unsigned long long>(g_xdTokens.leanSetups.load()),
                     static_cast<unsigned long long>(g_xdTokens.verified.load()), static_cast<unsigned long long>(g_xdTokens.verifyBad.load()),
                     g_xdTokens.verifyMax);
    }

    // the A+D registers at qword q (a PACKED tag with NLOOP * NREG = 2, then its 2 qwords) as a GIF packet with EOP
    bool xdRegisters(const uint8_t *d, uint32_t q, std::vector<uint8_t> &out)
    {
        if (q + 3u > 1024u)
            return false;
        uint64_t lo;
        std::memcpy(&lo, d + q * 16u, 8);
        const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu), flg = static_cast<uint32_t>((lo >> 58) & 3u);
        const uint32_t nreg = static_cast<uint32_t>((lo >> 60) & 0xFu) ? static_cast<uint32_t>((lo >> 60) & 0xFu) : 16u;
        if (flg != 0u || nloop * nreg != 2u)
            return false;
        out.assign(d + q * 16u, d + q * 16u + 48u);
        lo |= 1ull << 15;
        std::memcpy(out.data(), &lo, 8);
        return true;
    }

    // PS2X_RWXDSETUP=2 (chantier 2, étape N): the setup of the G3xd skin pipelines (0x0000 to the skinning pass at
    // 0x288, A4DSkinGenericPER, or 0x350, A4DSkinGemPER) computed here from the constants in VU memory, the VU1 not
    // run: the object -> screen rows vf28..vf31 (camera q1008..q1011 with z halved, by the object's matrix q991..q994;
    // xy - z, scaled by q1015), the offset vf2 (q1016 + q1017.xy), fog and culling vi11, vi12 (q1023.x), the packet
    // buffers vi13, vi14, the lights' rows by the object's matrix over its scale (q1000..q1003 -> q1004..q1006,
    // 1 / scale in q993.w); once per object (q994.w set), later setups keep the registers. A4DSkinGemPER then turns
    // its environment rows q988, q989 by the object's matrix (each time) and copies the header of its base pass
    // (q982, q985, q986, the tag q1018 less its first word) to both buffers. PS2X_RWXDSETUP_VERIFY=1 compares with
    // the VU1 (registers and rows, to the bit).
    constexpr uint64_t kXdSetupGenericHash = 0xfb16be59c7721ed2ull, kXdSetupGemHash = 0x77abe9eb8b6067eaull;
    constexpr uint32_t kXdSetupGenericSize = 0x288u, kXdSetupGemSize = 0x350u;
    constexpr uint32_t kXdGenericJr = 0x1310u, kXdGemJr = 0x1658u; // where each program stops (JR vi15 to its pass)
    struct XdSetup
    {
        V vf28, vf29, vf30, vf31, vf2; // in: the registers before; out: after
        uint16_t vi11, vi12, vi13, vi14;
    };
    int xdSetupMode()
    {
        static const bool s_direct = std::getenv("PS2X_RWDIRECT") && std::atoi(std::getenv("PS2X_RWDIRECT")) != 0;
        static const int s_set = std::getenv("PS2X_RWXDSETUP") ? std::atoi(std::getenv("PS2X_RWXDSETUP")) : 0;
        static const int s_mode = s_direct && s_set >= 1 ? std::max(s_set, 2) : s_set; // PS2X_RWDIRECT=1: native setups
        return s_mode;
    }
    bool xdSetupVerify()
    {
        static const bool s_on = std::getenv("PS2X_RWXDSETUP_VERIFY") && std::atoi(std::getenv("PS2X_RWXDSETUP_VERIFY")) != 0;
        return s_on;
    }
    // the caller sets the VU rounding mode
    void xdSetup(uint8_t *d, bool gem, XdSetup &s)
    {
        const V ones = _mm_set1_ps(1.0f);
        const bool done = (static_cast<uint32_t>(_mm_extract_epi32(ldi(d, 994u), 3)) & 0xFFFFu) != 0u;
        const V r0 = ld(d, 991u), r1 = ld(d, 992u), r2 = ld(d, 993u);
        float scale = lane(r2, 3); // 1 / the length of the matrix's first row, kept in q993.w
        s.vi13 = gem ? 256u : 384u;
        s.vi14 = gem ? 490u : 554u;
        if (!done)
        {
            const V half = _mm_set1_ps(0.5f);
            auto camera = [&](uint32_t q)
            {
                const V v = ld(d, q);
                return _mm_blend_ps(v, mul(v, half), 0x4);
            };
            const V c0 = camera(1008u), c1 = camera(1009u), c2 = camera(1010u), c3 = camera(1011u);
            const V t = ld(d, 994u), xyzScale = ld(d, 1015u);
            auto row = [&](V r) { return madd(c2, bc(r, 2), madd(c1, bc(r, 1), mul(c0, bc(r, 0)))); };
            auto lessZ = [&](V m) { return _mm_blend_ps(m, sub(m, bc(m, 2)), 0x3); };
            const V m0 = setLane(lessZ(row(r0)), 2, 0.0f), m1 = setLane(lessZ(row(r1)), 2, 0.0f), m2 = setLane(lessZ(row(r2)), 2, 0.0f);
            const V m3 = setLane(lessZ(madd(c3, ones, row(t))), 2, 1.0f);
            s.vf28 = _mm_blend_ps(m0, mul(m0, xyzScale), 0x3);
            s.vf29 = _mm_blend_ps(m1, mul(m1, xyzScale), 0x3);
            s.vf30 = _mm_blend_ps(m2, mul(m2, xyzScale), 0x3);
            s.vf31 = _mm_blend_ps(m3, mul(m3, xyzScale), 0x7);
            V off = ld(d, 1016u);
            off = _mm_blend_ps(off, add(off, ld(d, 1017u)), 0x3);
            s.vf2 = _mm_blend_ps(off, sub(s.vf2, s.vf2), 0x8);
            const V sq = mul(r0, r0);
            scale = vuRsqrt(1.0f, lane(madd(ones, bc(sq, 1), add(sq, bc(sq, 2))), 0));
            const V l0 = ld(d, 1000u), l1 = ld(d, 1001u), l2 = ld(d, 1002u), l3 = ld(d, 1003u), q = _mm_set1_ps(scale);
            auto lights = [&](V r)
            {
                const V a = mul(r, l0), b = mul(r, l1), c = mul(r, l2), e = mul(r, l3);
                const float x = lane(madd(ones, bc(a, 1), add(a, bc(a, 2))), 0);
                const float y = lane(madd(ones, bc(b, 0), add(b, bc(b, 2))), 1);
                const float z = lane(madd(ones, bc(c, 1), add(c, bc(c, 0))), 2);
                const float w = lane(madd(ones, bc(e, 2), madd(ones, bc(e, 1), mul(ones, bc(e, 0)))), 3);
                return mul(_mm_setr_ps(x, y, z, w), q);
            };
            st4(d + 1004u * 16u, lights(r0));
            st4(d + 1005u * 16u, lights(r1));
            st4(d + 1006u * 16u, lights(r2));
            const float kept = lane(mul(ones, q), 3);
            std::memcpy(d + 993u * 16u + 12u, &kept, 4);
            const uint32_t one = 1u;
            std::memcpy(d + 994u * 16u + 12u, &one, 4);
            const uint32_t flags = static_cast<uint32_t>(_mm_cvtsi128_si32(ldi(d, 1023u))) & 0xFFFFu;
            s.vi12 = static_cast<uint16_t>(flags & 2u);
            s.vi11 = static_cast<uint16_t>(flags & 1u);
        }
        if (!gem)
            return;
        const V q = _mm_set1_ps(scale);
        for (uint32_t k = 0; k < 2u; ++k)
        {
            const V e = ld(d, 988u + k);
            const V a = mul(r0, e), b = mul(r1, e), c = mul(r2, e);
            const float x = lane(madd(ones, bc(a, 2), add(a, bc(a, 1))), 0);
            const float y = lane(madd(ones, bc(b, 2), add(b, bc(b, 0))), 1);
            const float z = lane(madd(ones, bc(c, 1), add(c, bc(c, 0))), 2);
            float out[4];
            _mm_storeu_ps(out, mul(_mm_setr_ps(x, y, z, 0.0f), q));
            std::memcpy(d + (988u + k) * 16u, out, 12);
        }
        for (const uint32_t buffer : {static_cast<uint32_t>(s.vi13), static_cast<uint32_t>(s.vi14)})
        {
            std::memcpy(d + buffer * 16u, d + 982u * 16u, 16);
            std::memcpy(d + (buffer + 1u) * 16u, d + 985u * 16u, 16);
            std::memcpy(d + (buffer + 2u) * 16u, d + 986u * 16u, 16);
            std::memcpy(d + (buffer + 3u) * 16u + 4u, d + 1018u * 16u + 4u, 12);
        }
    }
    struct XdSetupStats
    {
        std::atomic<uint64_t> native{0}, verified{0}, differ{0};
    } g_xdSetupStats;
    void xdSetupReport()
    {
        if (xdSetupMode() >= 2 || xdSetupVerify())
            std::fprintf(stderr, "[rwnative] PS2X_RWXDSETUP: native setups %llu | verify: %llu ok, %llu differ\n",
                         static_cast<unsigned long long>(g_xdSetupStats.native.load()), static_cast<unsigned long long>(g_xdSetupStats.verified.load()),
                         static_cast<unsigned long long>(g_xdSetupStats.differ.load()));
    }
    // which of the two programs' setups the code at 0 is: 0 A4DSkinGenericPER, 1 A4DSkinGemPER, -1 neither
    int xdSetupKind(const uint8_t *vuCode, uint32_t codeSize, uint64_t generation)
    {
        static CodeRef s_generic{kXdSetupGenericHash, kXdSetupGenericSize, ~0u, {}}, s_gem{kXdSetupGemHash, kXdSetupGemSize, ~0u, {}};
        static thread_local CodeRefCache s_genericCache, s_gemCache;
        auto jrAt = [&](uint32_t pc)
        {
            return pc + 8u <= codeSize && *reinterpret_cast<const uint32_t *>(vuCode + pc) == 0x48007800u &&
                   *reinterpret_cast<const uint32_t *>(vuCode + pc + 4u) == 0x000002ffu;
        };
        if (s_genericCache.lookup(s_generic, generation, 0u, vuCode, codeSize))
            return jrAt(kXdGenericJr) ? 0 : -1;
        if (s_gemCache.lookup(s_gem, generation, 0u, vuCode, codeSize))
            return jrAt(kXdGemJr) ? 1 : -1;
        return -1;
    }
    // the registers of state as xdSetup wants them, and back as the VU1 leaves them after the setup's batch (the
    // buffers swapped, stopped at the JR to the pass)
    template <typename State>
    XdSetup xdSetupFrom(const State &st)
    {
        return XdSetup{_mm_loadu_ps(st.vf[28]), _mm_loadu_ps(st.vf[29]), _mm_loadu_ps(st.vf[30]), _mm_loadu_ps(st.vf[31]), _mm_loadu_ps(st.vf[2]),
                       static_cast<uint16_t>(st.vi[11]), static_cast<uint16_t>(st.vi[12]), static_cast<uint16_t>(st.vi[13]),
                       static_cast<uint16_t>(st.vi[14])};
    }
    template <typename State>
    void xdSetupTo(State &st, const XdSetup &s, bool gem)
    {
        _mm_storeu_ps(st.vf[28], s.vf28);
        _mm_storeu_ps(st.vf[29], s.vf29);
        _mm_storeu_ps(st.vf[30], s.vf30);
        _mm_storeu_ps(st.vf[31], s.vf31);
        _mm_storeu_ps(st.vf[2], s.vf2);
        st.vi[11] = s.vi11;
        st.vi[12] = s.vi12;
        st.vi[13] = s.vi14;
        st.vi[14] = s.vi13;
        st.vi[15] = static_cast<int32_t>((gem ? kXdSetupGemSize : kXdSetupGenericSize) / 8u);
        st.pc = gem ? kXdGemJr : kXdGenericJr;
        st.ebit = false;
        st.haltAfterDelaySlot = false;
        st.branchPending = false;
    }
    // PS2X_RWXDSETUP_VERIFY=1: xdSetup's result (registers s, memory d) against the VU1's after the setup and its batch
    template <typename State>
    void xdSetupCompare(const State &st, const uint8_t *vuData, const XdSetup &s, const uint8_t *d, bool gem)
    {
        State want = st;
        xdSetupTo(want, s, gem);
        unsigned bad = 0;
        for (const int r : {28, 29, 30, 31, 2})
            bad |= std::memcmp(want.vf[r], st.vf[r], 16) != 0 ? 1u : 0u;
        for (const int r : {11, 12, 13, 14, 15})
            bad |= (want.vi[r] & 0xFFFF) != (st.vi[r] & 0xFFFF) ? 2u : 0u;
        bad |= want.pc != st.pc ? 4u : 0u;
        for (const uint32_t q : {988u, 989u, 993u, 994u, 1004u, 1005u, 1006u})
            bad |= std::memcmp(d + q * 16u, vuData + q * 16u, 16) != 0 ? 8u : 0u;
        if (gem)
            for (const uint32_t buffer : {256u, 490u})
                bad |= std::memcmp(d + buffer * 16u, vuData + buffer * 16u, 48) != 0 ||
                               std::memcmp(d + (buffer + 3u) * 16u + 4u, vuData + (buffer + 3u) * 16u + 4u, 12) != 0
                           ? 16u
                           : 0u;
        (bad ? g_xdSetupStats.differ : g_xdSetupStats.verified).fetch_add(1, std::memory_order_relaxed);
        if (bad && g_xdSetupStats.differ.load() <= 8)
        {
            std::fprintf(stderr, "[rwnative] XD SETUP MISMATCH gem=%d what=%x (1 vf, 2 vi, 4 pc, 8 rows, 16 header) pc %x/%x vi11..15 %d %d %d %d %d / %d %d %d %d %d\n",
                         gem, bad, want.pc, st.pc, want.vi[11], want.vi[12], want.vi[13], want.vi[14], want.vi[15], st.vi[11], st.vi[12],
                         st.vi[13], st.vi[14], st.vi[15]);
            for (const int r : {28, 29, 30, 31, 2})
                std::fprintf(stderr, "[rwnative]   vf%d %g %g %g %g / %g %g %g %g\n", r, want.vf[r][0], want.vf[r][1], want.vf[r][2], want.vf[r][3],
                             st.vf[r][0], st.vf[r][1], st.vf[r][2], st.vf[r][3]);
            for (const uint32_t q : {988u, 989u, 993u, 994u, 1004u, 1005u, 1006u})
            {
                float a[4], b[4];
                std::memcpy(a, d + q * 16u, 16);
                std::memcpy(b, vuData + q * 16u, 16);
                std::fprintf(stderr, "[rwnative]   q%u %g %g %g %g / %g %g %g %g\n", q, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
            }
        }
    }

    // PS2X_RWDIRECT_VERIFY=1 (chantier 2, étape N): at the marker of a G3xd mesh, the constants rw_hooks computed on
    // the GameThread from the RenderWare structures (rwobj::g_xdShadow) against VU memory, by group of rows
    // PS2X_RWXDPAL=1 (chantier 2): the tokens of a G3xd object name its bone palette (rwobj::FPalette) instead of each
    // carrying up to 65 bones (4 KiB a token, about 1 MiB of packets per character and image): registered when the
    // rows differ from the last one's, or the batch names more entries than it holds
    bool xdPaletteWanted()
    {
        static const bool s_on = std::getenv("PS2X_RWXDPAL") && std::atoi(std::getenv("PS2X_RWXDPAL")) != 0;
        return s_on;
    }
    std::atomic<uint64_t> g_xdPalettes{0}, g_xdPaletteTokens{0};
    uint32_t xdPalette(const uint8_t *rows, uint32_t bones)
    {
        static thread_local uint32_t s_id = 0, s_count = 0;
        static thread_local uint8_t s_rows[rwobj::kPaletteBones * sizeof(rwobj::RwObjectBone)];
        g_xdPaletteTokens.fetch_add(1, std::memory_order_relaxed);
        if (!s_id || bones > s_count || std::memcmp(s_rows, rows, bones * sizeof(rwobj::RwObjectBone)) != 0)
        {
            std::memcpy(s_rows, rows, bones * sizeof(rwobj::RwObjectBone));
            s_count = bones;
            s_id = rwobj::registerPalette(rows, bones);
            g_xdPalettes.fetch_add(1, std::memory_order_relaxed);
        }
        return s_id;
    }

    struct XdDirectStats
    {
        std::atomic<uint64_t> same{0}, differ{0}, none{0}, drawn{0}, lost{0};
    } g_xdDirectStats;
    enum XdShadowGroup { SBoneIndex, SBones, SLtm, SLightColours, SLightDirs, SCamera, SScale, STag, SColour, SSurface, SClip, SSwitch, SEnvRegs, SEnvRows, kXdShadowGroups };
    const char *kXdShadowNames[kXdShadowGroups] = {"bone-index", "bones", "ltm", "light-colours", "light-dirs", "camera", "scale", "tag", "colour", "surface",
                                                    "clip", "switch", "env-regs", "env-rows"};
    struct XdShadowStats
    {
        std::atomic<uint64_t> objects{0}, missing{0}, noSetup{0}, differ[kXdShadowGroups]{};
    } g_xdShadowStats;
    void xdShadowCompare(const std::vector<uint8_t> &rows, const uint8_t *d, bool gem)
    {
        if (rows.empty())
        {
            g_xdShadowStats.missing.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        uint32_t bones;
        std::memcpy(&bones, rows.data(), 4);
        if (bones == ~0u)
        {
            g_xdShadowStats.noSetup.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        g_xdShadowStats.objects.fetch_add(1, std::memory_order_relaxed);
        const uint8_t *sh = rows.data() + 16u - rwobj::kXdShadowFirst * 16u; // sh + 16 * row
        const auto check = [&](XdShadowGroup g, uint32_t first, uint32_t count, uint32_t bytes = 16u)
        {
            for (uint32_t q = first; q < first + count; ++q)
                if (std::memcmp(sh + q * 16u, d + q * 16u, bytes) != 0)
                {
                    if (g_xdShadowStats.differ[g].fetch_add(1, std::memory_order_relaxed) < 4u)
                    {
                        uint32_t a[4], b[4];
                        float fa[4], fb[4];
                        std::memcpy(a, sh + q * 16u, 16), std::memcpy(b, d + q * 16u, 16);
                        std::memcpy(fa, a, 16), std::memcpy(fb, b, 16);
                        std::fprintf(stderr, "[rwnative] XD SHADOW %s q%u gem=%d: %08x %08x %08x %08x (%g %g %g %g) / VU %08x %08x %08x %08x (%g %g %g %g)\n",
                                     kXdShadowNames[g], q, gem, a[0], a[1], a[2], a[3], fa[0], fa[1], fa[2], fa[3], b[0], b[1], b[2], b[3], fb[0],
                                     fb[1], fb[2], fb[3]);
                    }
                    return;
                }
        };
        uint32_t done;
        std::memcpy(&done, d + 994u * 16u + 12u, 4);
        check(SBoneIndex, 724u, 1u);
        check(SBones, 725u, 4u * bones);
        check(SLtm, 991u, 2u);
        check(SLtm, 993u, 2u, done ? 12u : 16u); // after the object's first setup: 1 / scale and the flag in w
        check(SLightColours, 995u, 5u);
        check(SLightDirs, 1000u, 4u, 12u);
        check(SCamera, 1008u, 4u);
        check(SScale, 1014u, 4u);
        check(STag, 1018u, 1u);
        check(SColour, 1019u, 1u);
        check(SSurface, 1020u, 1u);
        check(SClip, 1021u, 2u);
        check(SSwitch, 1023u, 1u);
        if (gem)
        {
            check(SEnvRegs, 982u, 6u);
            check(SEnvRows, 988u, 3u);
        }
    }
    void xdShadowReport()
    {
        if (xdPaletteWanted())
            std::fprintf(stderr, "[rwnative] PS2X_RWXDPAL: tokens naming a palette %llu, palettes registered %llu, not found when drawn %llu\n",
                         static_cast<unsigned long long>(g_xdPaletteTokens.load()), static_cast<unsigned long long>(g_xdPalettes.load()),
                         static_cast<unsigned long long>(rwobj::g_paletteMissed.load()));
        if (!rwobj::g_xdShadow && !rwobj::g_xdDirectFetch)
            return;
        char line[512];
        int n = 0;
        for (int g = 0; g < kXdShadowGroups; ++g)
            n += std::snprintf(line + n, sizeof(line) - n, " %s=%llu", kXdShadowNames[g], static_cast<unsigned long long>(g_xdShadowStats.differ[g].load()));
        std::fprintf(stderr, "[rwnative] PS2X_RWDIRECT: packets of direct markers %llu, markers lost %llu | verify: meshes with the same packets %llu, differing %llu, not planned %llu\n",
                     static_cast<unsigned long long>(g_xdDirectStats.drawn.load()), static_cast<unsigned long long>(g_xdDirectStats.lost.load()),
                     static_cast<unsigned long long>(g_xdDirectStats.same.load()), static_cast<unsigned long long>(g_xdDirectStats.differ.load()),
                     static_cast<unsigned long long>(g_xdDirectStats.none.load()));
        std::fprintf(stderr, "[rwnative] PS2X_RWDIRECT_VERIFY: markers compared %llu, without constants %llu, without G3x skin setup %llu | differing:%s\n",
                     static_cast<unsigned long long>(g_xdShadowStats.objects.load()), static_cast<unsigned long long>(g_xdShadowStats.missing.load()),
                     static_cast<unsigned long long>(g_xdShadowStats.noSetup.load()), line);
    }

    // the token of a G3xd batch of n vertices of mesh source with bones palette entries, its strip tag at qword tagQ
    // (NLOOP set to n, EOP): the lighting as xdGenericPass2 / xdGemPass2 compute it (VU rounding mode set by the
    // caller); env: A4DSkinGemPER's environment map pass. False if the tag does not set PRIM.
    bool xdToken(const uint8_t *d, uint32_t source, uint32_t n, uint32_t bones, uint32_t tagQ, const V *m, V vf2, bool env,
                 std::vector<uint8_t> &o, bool cull = false, const uint8_t *inlineIn = nullptr)
    {
        uint64_t tag[2];
        std::memcpy(tag, d + tagQ * 16u, 16);
        if (!((tag[0] >> 46) & 1u))
            return false;
        tag[0] = (tag[0] & ~0xFFFFFFFFull) | 0x8000u | (n & 0x7FFFu); // bits 16..31: unused, whatever the buffer held
        const bool shared = !inlineIn && bones <= rwobj::kPaletteBones && xdPaletteWanted();
        const uint16_t flags = static_cast<uint16_t>((inlineIn ? rwobj::FSkinInline : rwobj::FMesh) | rwobj::FSkin | rwobj::FXd | (env ? rwobj::FXdEnv : 0u) |
                                                     (cull ? rwobj::FXdCull : 0u) | (shared ? rwobj::FPalette : 0u));
        const uint32_t bytes = rwobj::packetBytes(n, 0u, flags, bones);
        o.assign(bytes, 0u);
        rwobj::writeCarrierTag(o.data(), bytes);
        rwobj::RwObjectHeader h{};
        h.magic = rwobj::kMagic;
        h.version = rwobj::kVersion;
        h.nVerts = n;
        h.flags = flags;
        h.source = source;
        h.bones = bones;
        if (inlineIn) // no mesh: the vertices' hash (the backend compares placements by it)
            h.source = static_cast<uint32_t>(rwobj::xyzHash(inlineIn, n, 64u)) | 1u;
        h.tagLo = tag[0], h.tagHi = tag[1];
        for (int r = 0; r < 4; ++r)
            _mm_storeu_ps(h.m[r], m[r]);
        _mm_storeu_ps(h.off, vf2);
        std::memcpy(o.data() + 16u, &h, sizeof(h));
        if (shared)
        {
            const rwobj::RwObjectPaletteRef ref{xdPalette(d + 721u * 16u, bones), {}};
            std::memcpy(o.data() + 16u + sizeof(h), &ref, sizeof(ref));
        }
        else
            std::memcpy(o.data() + 16u + sizeof(h), d + 721u * 16u, bones * sizeof(rwobj::RwObjectBone));
        rwobj::RwObjectXd x{};
        // the constants of the lighting (0xb28.., 0xbf0..: the same in both programs)
        const V one = _mm_set1_ps(1.0f);
        const V vf18 = mul(ld(d, 1020u), _mm_set1_ps(0.0078125f));
        const V vf19in = ld(d, 1019u);
        const V vf16 = mul(vf19in, bc(vf18, 0)), vf17 = mul(vf19in, bc(vf18, 2));
        const V bias = _mm_set1_ps(65536.0f);
        const V cap = madd(vf19in, _mm_set1_ps(2.0f), bias);
        const V base = madd(setLane(ld(d, 995u), 3, 2.0f), vf16, bias);
        for (int i = 0; i < 4; ++i)
        {
            x.base[i] = static_cast<float>((static_cast<double>(lane(base, i)) - 65536.0) * 128.0);
            x.cap[i] = static_cast<float>((static_cast<double>(lane(cap, i)) - 65536.0) * 128.0);
        }
        for (int l = 0; l < 4; ++l)
            _mm_storeu_ps(x.light[l], mul(mul(setLane(ld(d, 996u + static_cast<uint32_t>(l)), 3, 0.0f), vf17), _mm_set1_ps(128.0f)));
        for (int r = 0; r < 3; ++r)
            _mm_storeu_ps(x.rows[r], ld(d, 1004u + static_cast<uint32_t>(r)));
        if (env)
        {
            const V vf13 = ld(d, 990u), q989 = ld(d, 989u), zero = _mm_setzero_ps();
            const V vf14 = _mm_blend_ps(q989, mul(q989, bc(vf13, 3)), 0x7);
            V vf15 = _mm_blend_ps(ld(d, 988u), mul(ld(d, 988u), bc(vf13, 2)), 0x7);
            vf15 = setLane(vf15, 3, lane(sub(one, bc(vf14, 3)), 0));
            const V u0 = mul(add(zero, bc(vf13, 0)), bc(vf13, 2)), v0 = mul(add(zero, bc(vf13, 1)), bc(vf13, 3));
            const V blendAcc = mul(madd(zero, zero, bias), bc(vf15, 3));
            _mm_storeu_ps(x.envU, setLane(vf15, 3, lane(u0, 0)));
            _mm_storeu_ps(x.envV, setLane(vf14, 3, lane(v0, 0)));
            x.envA = lane(vf14, 3);
            for (int i = 0; i < 4; ++i)
                x.envK[i] = static_cast<float>(128.0 * (65536.0 * static_cast<double>(x.envA) + static_cast<double>(lane(blendAcc, i)) - 65536.0));
        }
        const uint32_t *flagsRow = reinterpret_cast<const uint32_t *>(d + 724u * 16u);
        x.maxBones = (flagsRow[3] & 0xFFFFu) ? 4u : (flagsRow[2] & 0xFFFFu) ? 3u : (flagsRow[1] & 0xFFFFu) ? 2u : 1u;
        std::memcpy(const_cast<rwobj::RwObjectXd *>(rwobj::xd(o.data(), h)), &x, sizeof(x));
        if (cull) // xdGemPass2's clip matrix: xy of the rows scaled by q1021.y, q1022.y, z = q1022.z * w + q1021.z
        {
            const rwobj::RwObjectXdCull c{lane(ld(d, 1021u), 1), lane(ld(d, 1022u), 1), lane(ld(d, 1022u), 2), lane(ld(d, 1021u), 2)};
            std::memcpy(const_cast<rwobj::RwObjectXdCull *>(rwobj::xdCull(o.data(), h)), &c, sizeof(c));
        }
        if (inlineIn) // the batch's input (4 qwords per vertex) as the registry's Xd layout, then the weights
        {
            auto *ov = reinterpret_cast<rwobj::RwObjectVertex *>(const_cast<uint8_t *>(rwobj::vertexData(o.data(), h)));
            uint8_t *ow = reinterpret_cast<uint8_t *>(ov + n);
            for (uint32_t k = 0; k < n; ++k)
            {
                const uint8_t *v = inlineIn + 64u * k;
                int32_t nrm[3];
                std::memcpy(ov[k].pos, v, 16);
                std::memcpy(ov[k].uv, v + 16, 8);
                std::memcpy(nrm, v + 32, 12);
                for (int i = 0; i < 3; ++i)
                    ov[k].nrm[i] = static_cast<float>(nrm[i]) * 0.0078125f;
                std::memcpy(ow + 16u * k, v + 48, 16);
            }
        }
        (void)one;
        return true;
    }

    // PS2X_RWVU0=2: a G3xd batch whose mesh the registry does not hold (the game rewrites its positions) goes as a token
    // with its vertices and weights (FSkinInline; streamed to the GPU at each draw, never in a run); its palette size as
    // xdFind's
    bool xdInlineWanted()
    {
        static const bool s_on = std::getenv("PS2X_RWVU0") && std::atoi(std::getenv("PS2X_RWVU0")) >= 2;
        return s_on;
    }
    XdTokenReason xdInlineBones(const uint8_t *d, uint32_t top, uint32_t n, uint32_t &bones)
    {
        bones = 0;
        if (top + 4u * n > 721u || n == 0u)
            return XdWrap;
        uint32_t maxRow = 0, low = 0;
        for (uint32_t k = 0; k < n; ++k)
        {
            uint32_t raw[4];
            std::memcpy(raw, d + (top + 4u * k) * 16u + 48u, 16);
            for (int b = 0; b < 4; ++b)
                maxRow = std::max(maxRow, raw[b] & 0x3FFu), low |= raw[b] & 3u;
        }
        if (low || maxRow / 4u >= rwobj::kMaxBones || 721u + maxRow + 4u > 1024u)
            return XdPalette;
        bones = maxRow / 4u + 1u;
        return XdToken;
    }

    // the guest mesh of a G3xd batch in VU memory at top (4 qwords per vertex), with the same fields, and the size of
    // its palette (rows 721 + offset); XdToken if found
    XdTokenReason xdFind(const uint8_t *d, uint32_t top, uint32_t n, uint32_t &source, uint32_t &bones)
    {
        source = bones = 0;
        if (top + 4u * n > 721u)
            return XdWrap;
        const uint8_t *in = d + top * 16u;
        const uint32_t id = rwobj::g_findMesh ? rwobj::g_findMesh(rwobj::xyzHash(in, n, 64u), n) : 0u;
        const rwobj::RwObjectVertex *mv = id ? rwobj::g_mesh(id, n) : nullptr;
        const float *mw = id && rwobj::g_meshSkin ? rwobj::g_meshSkin(id, n) : nullptr;
        if (!mv || !mw)
            return XdUnknown;
        uint32_t maxRow = 0, low = 0;
        for (uint32_t k = 0; k < n; ++k)
        {
            const uint8_t *v = in + 64u * k;
            int32_t nrm[3];
            std::memcpy(nrm, v + 32, 12);
            bool same = !std::memcmp(v + 12, &mv[k].pos[3], 4) && !std::memcmp(v + 16, mv[k].uv, 8) && !std::memcmp(v + 48, mw + 4u * k, 16);
            for (int i = 0; i < 3; ++i)
                same = same && static_cast<float>(nrm[i]) * 0.0078125f == mv[k].nrm[i];
            if (!same)
                return XdDiffer;
            uint32_t raw[4];
            std::memcpy(raw, v + 48, 16);
            for (int b = 0; b < 4; ++b)
                maxRow = std::max(maxRow, raw[b] & 0x3FFu), low |= raw[b] & 3u;
        }
        if (low || maxRow / 4u >= rwobj::kMaxBones || 721u + maxRow + 4u > 1024u)
            return XdPalette;
        source = id;
        bones = maxRow / 4u + 1u;
        return XdToken;
    }

    // a G3xd mesh batch's extent (centre, half size) and the palette entries its weights name, once per source
    struct XdExtent
    {
        double centre[3], half[3];
        std::vector<uint8_t> bones;
        uint32_t palette = 0; // entries up to the highest named; 0: a weight's offset is not a multiple of 4
    };
    const XdExtent *xdExtent(uint32_t source, uint32_t n)
    {
        // by identifier (rw_hooks hands them out from 1, a few thousand at most)
        static thread_local std::vector<std::unique_ptr<XdExtent>> s_extents;
        if (source < s_extents.size() && s_extents[source])
            return s_extents[source].get();
        const rwobj::RwObjectVertex *mv = rwobj::g_mesh ? rwobj::g_mesh(source, n) : nullptr;
        const float *mw = rwobj::g_meshSkin ? rwobj::g_meshSkin(source, n) : nullptr;
        if (!mv || !mw)
            return nullptr;
        if (source >= s_extents.size())
            s_extents.resize(source + 1u);
        s_extents[source] = std::make_unique<XdExtent>();
        XdExtent &e = *s_extents[source];
        double lo[3] = {1e300, 1e300, 1e300}, hi[3] = {-1e300, -1e300, -1e300};
        bool used[rwobj::kMaxBones] = {};
        uint32_t maxRow = 0, low = 0;
        for (uint32_t k = 0; k < n; ++k)
        {
            for (int i = 0; i < 3; ++i)
                lo[i] = std::min(lo[i], static_cast<double>(mv[k].pos[i])), hi[i] = std::max(hi[i], static_cast<double>(mv[k].pos[i]));
            for (int b = 0; b < 4; ++b)
            {
                uint32_t raw;
                std::memcpy(&raw, mw + 4u * k + b, 4);
                used[std::min<uint32_t>((raw & 0x3FFu) >> 2, rwobj::kMaxBones - 1u)] = true;
                maxRow = std::max(maxRow, raw & 0x3FFu), low |= raw & 3u;
            }
        }
        for (int i = 0; i < 3; ++i)
            e.centre[i] = 0.5 * (lo[i] + hi[i]), e.half[i] = 0.5 * (hi[i] - lo[i]);
        for (uint32_t b = 0; b < rwobj::kMaxBones; ++b)
            if (used[b])
                e.bones.push_back(static_cast<uint8_t>(b));
        e.palette = !low && maxRow / 4u < rwobj::kMaxBones && 721u + maxRow + 4u <= 1024u ? maxRow / 4u + 1u : 0u;
        return &e;
    }

    // the culling variant (vi12) of a G3xd batch judged on its skinned extent: XdToken when every vertex is inside the
    // clip matrix's volume of xdGemPass2 (no triangle culled), XdCulled when all are beyond one plane, else XdCull. The
    // mesh's box through each bone it names (a vertex is a blend of those, its weights summing to 1 within the rounding
    // of their low bits: 2 % of the position as margin)
    XdTokenReason xdCullTest(const uint8_t *d, const V *m, const XdExtent &e)
    {
        const V one = _mm_set1_ps(1.0f), zero = _mm_setzero_ps();
        const V q1021 = ld(d, 1021u), q1022 = ld(d, 1022u);
        const V s16 = _mm_setr_ps(lane(q1021, 1), lane(q1022, 1), 0.0f, 0.0f);
        double cm[4][4];
        for (int r = 0; r < 4; ++r)
        {
            V row = setLane(m[r], 3, lane(mul(bc(m[r], 3), one), 0));
            const float z = r == 3 ? lane(madd(bc(q1022, 2), bc(m[3], 3), add(zero, bc(q1021, 2))), 0) : lane(mul(bc(q1022, 2), bc(m[r], 3)), 0);
            row = setLane(row, 2, z);
            row = _mm_blend_ps(row, mul(m[r], s16), 0x3);
            for (int i = 0; i < 4; ++i)
                cm[r][i] = lane(row, i);
        }
        bool inside = true;
        uint32_t allOut = 0x3Fu;
        for (const uint8_t b : e.bones)
        {
            const float *bone = reinterpret_cast<const float *>(d + (721u + 4u * b) * 16u); // rows x, y, z, translation
            double c[3], h[3];
            for (int i = 0; i < 3; ++i)
            {
                c[i] = bone[12 + i] + bone[i] * e.centre[0] + bone[4 + i] * e.centre[1] + bone[8 + i] * e.centre[2];
                h[i] = std::fabs(bone[i]) * e.half[0] + std::fabs(bone[4 + i]) * e.half[1] + std::fabs(bone[8 + i]) * e.half[2];
            }
            // per lane l, w - c.l and w + c.l are linear on the box: their least value on it
            const auto linear = [&](int l, double sign, double &centre, double &spread)
            {
                double coef[3];
                for (int r = 0; r < 3; ++r)
                    coef[r] = cm[r][3] + sign * cm[r][l];
                centre = cm[3][3] + sign * cm[3][l] + coef[0] * c[0] + coef[1] * c[1] + coef[2] * c[2];
                spread = 0.0;
                for (int r = 0; r < 3; ++r) // the box, and 2 % of the position for the weights' rounding
                    spread += std::fabs(coef[r]) * (h[r] + 0.02 * (std::fabs(c[r]) + h[r]));
            };
            uint32_t out = 0;
            for (int l = 0; l < 3; ++l)
            {
                double below, belowSpread, above, aboveSpread; // w - c.l, w + c.l
                linear(l, -1.0, below, belowSpread);
                linear(l, 1.0, above, aboveSpread);
                if (below - belowSpread < 0.0 || above - aboveSpread < 0.0)
                    inside = false;
                if (below + belowSpread < 0.0)
                    out |= 1u << (2 * l); // c.l > w everywhere
                if (above + aboveSpread < 0.0)
                    out |= 2u << (2 * l);
            }
            allOut &= out;
        }
        return inside ? XdToken : allOut ? XdCulled : XdCull;
    }

    // PS2X_RWXD_VERIFY=1: a token's vertices (CPU stage) against the packet the native pass wrote (first: qword of the
    // first vertex, ST.w aside); the largest difference in 1/16 pixels, z, colour, fog and ST (relative)
    void xdVerify(const std::vector<uint8_t> &token, const uint8_t *packet, uint32_t first)
    {
        static thread_local std::vector<GSVertex> verts;
        const auto *h = reinterpret_cast<const rwobj::RwObjectHeader *>(token.data() + 16u);
        rwobj::vertices(token.data(), *h, verts);
        double err = verts.size() == h->nVerts ? 0.0 : 1e9;
        for (uint32_t k = 0; k < verts.size() && err < 1e9; ++k)
        {
            const uint8_t *o = packet + 16u * (first + 3u * k);
            float st[4];
            uint32_t rgba[4], xyzf[4];
            std::memcpy(st, o, 16), std::memcpy(rgba, o + 16, 16), std::memcpy(xyzf, o + 32, 16);
            const GSVertex &v = verts[k];
            const double q = st[2];
            const double before = err;
            static std::atomic<uint64_t> s_bits[4]; // vertices whose S, T, Q bits differ, of all
            s_bits[0].fetch_add(std::memcmp(&v.s, &st[0], 4) != 0), s_bits[1].fetch_add(std::memcmp(&v.t, &st[1], 4) != 0);
            s_bits[2].fetch_add(std::memcmp(&v.q, &st[2], 4) != 0);
            if (s_bits[3].fetch_add(1) % 4000u == 3999u)
                std::fprintf(stderr, "[rwnative] xd verify: S, T, Q bits differ in %llu %llu %llu of %llu vertices\n",
                             static_cast<unsigned long long>(s_bits[0].load()), static_cast<unsigned long long>(s_bits[1].load()),
                             static_cast<unsigned long long>(s_bits[2].load()), static_cast<unsigned long long>(s_bits[3].load()));
            err = std::max({err, std::fabs(v.x * 16.0 - (xyzf[0] & 0xFFFFu)), std::fabs(v.y * 16.0 - (xyzf[1] & 0xFFFFu)),
                            std::fabs(v.z - ((xyzf[2] >> 4) & 0xFFFFFFu)),
                            static_cast<double>(std::abs(v.r - static_cast<int>(rgba[0] & 0xFFu)) + std::abs(v.g - static_cast<int>(rgba[1] & 0xFFu)) +
                                                std::abs(v.b - static_cast<int>(rgba[2] & 0xFFu)) + std::abs(v.a - static_cast<int>(rgba[3] & 0xFFu))),
                            static_cast<double>(std::abs(v.fog - static_cast<int>((xyzf[3] >> 4) & 0xFFu))),
                            1e3 * std::fabs(v.s - st[0]) / std::max(1e-3, std::fabs(static_cast<double>(st[0]))),
                            1e3 * std::fabs(v.t - st[1]) / std::max(1e-3, std::fabs(static_cast<double>(st[1]))),
                            1e3 * std::fabs(v.q - q) / std::max(1e-6, std::fabs(q))});
            static std::atomic<int> s_shown{0};
            if (err > 1.0 && before <= 1.0 && s_shown.fetch_add(1) < 6)
                std::fprintf(stderr, "[rwnative] xd verify v%u env=%d: token %.4f %.4f %.0f rgba %u %u %u %u fog %u st %g %g %g | packet %.4f %.4f %u rgba %u %u %u %u fog %u st %g %g %g\n",
                             k, (h->flags & rwobj::FXdEnv) != 0u, v.x, v.y, v.z, v.r, v.g, v.b, v.a, v.fog, v.s, v.t, v.q, (xyzf[0] & 0xFFFFu) / 16.0,
                             (xyzf[1] & 0xFFFFu) / 16.0, (xyzf[2] >> 4) & 0xFFFFFFu, rgba[0] & 0xFFu, rgba[1] & 0xFFu, rgba[2] & 0xFFu,
                             rgba[3] & 0xFFu, (xyzf[3] >> 4) & 0xFFu, st[0], st[1], st[2]);
        }
        g_xdTokens.verifyMax = std::max(g_xdTokens.verifyMax, err);
        (err > 1.0 ? g_xdTokens.verifyBad : g_xdTokens.verified).fetch_add(1, std::memory_order_relaxed);
        if (err > 1.0 && g_xdTokens.verifyBad.load() <= 6)
            std::fprintf(stderr, "[rwnative] XD TOKEN MISMATCH itop=%u env=%d err=%g\n", h->nVerts, (h->flags & rwobj::FXdEnv) != 0u, err);
    }

    // a G3xd batch's GIF output, one packet as the VU1's single XGKICK (the replays of tools/rwcap substitute them one
    // for one): A4DSkinGemPER's registers and passes as a group (culled: the registers only), A4DSkinGenericPER's
    // token (culled: a packet that does nothing)
    void xdPacket(bool gem, bool culled, const std::vector<uint8_t> *regs, const std::vector<uint8_t> *tokens, std::vector<uint8_t> &out)
    {
        if (gem)
        {
            out.resize(32u);
            rwobj::writeGroupHeader(out.data());
            for (const std::vector<uint8_t> *part : {&regs[0], &tokens[0], &regs[1], &tokens[1]})
                if (!culled || part == &regs[0] || part == &regs[1])
                    out.insert(out.end(), part->begin(), part->end());
        }
        else if (!culled)
            out = tokens[0];
        else
        {
            out.assign(32u, 0u);
            rwobj::writeCarrierTag(out.data(), 32u);
        }
    }
    // PS2X_RWDIRECT_VERIFY=2: the packets of the marker's batches as the VuWorker builds them (a word of size before
    // each), to compare with those rw_hooks planned on the GameThread (xdDirectPlan)
    thread_local std::vector<uint8_t> t_xdOwnPackets;
    thread_local bool t_xdOwnRecord = false;
    void xdAppend(std::vector<uint8_t> &list, const std::vector<uint8_t> &packet)
    {
        const uint32_t size = static_cast<uint32_t>(packet.size());
        list.insert(list.end(), reinterpret_cast<const uint8_t *>(&size), reinterpret_cast<const uint8_t *>(&size) + 4);
        list.insert(list.end(), packet.begin(), packet.end());
    }
    void xdSubmit(PS2Memory *memory, bool gem, bool culled, const std::vector<uint8_t> *regs, const std::vector<uint8_t> *tokens)
    {
        static thread_local std::vector<uint8_t> packet;
        xdPacket(gem, culled, regs, tokens, packet);
        if (t_xdOwnRecord)
            xdAppend(t_xdOwnPackets, packet);
        memory->submitGifPacket(GifPathId::Path1, packet.data(), static_cast<uint32_t>(packet.size()));
    }
    // PS2X_RWDIRECT (chantier 2, étape N): the batches of a G3xd mesh planned on the GameThread, from the constants
    // rw_hooks computed (d: VU memory as the object's batches would find it; state: an XdSetup kept from a bridge call
    // to the next, the registers the VU1 would hold): the setup (xdSetup), then each batch as the marker's loop of
    // runRwNative does, its packet appended to packets (a word of size before each). False when a batch could not be
    // a token (fog, a batch astride its culling volume without PS2X_RWVU0, tag, palette): the VuWorker does the mesh.
    bool xdDirectPlan(uint8_t *d, uint32_t mesh, bool gem, void *state, std::vector<uint8_t> &packets)
    {
        uint32_t count = 0;
        const rwobj::MeshBatch *batches = rwobj::g_meshBatches ? rwobj::g_meshBatches(mesh, count) : nullptr;
        if (!batches || !count)
            return false;
        XdSetup &s = *static_cast<XdSetup *>(state);
        static thread_local std::vector<uint8_t> tok[2], regs[2], packet;
        const unsigned csr = _mm_getcsr();
        _mm_setcsr((csr & ~0x6000u) | 0x6000u | 0x8040u); // round to zero, FTZ, DAZ
        bool ok = true;
        packets.clear();
        for (uint32_t k = 0; k < count && ok; ++k)
        {
            const uint32_t n = batches[k].nVerts, source = batches[k].source;
            if (batches[k].mscal != ~0u)
            {
                if (batches[k].mscal != 0u)
                {
                    ok = false;
                    break;
                }
                xdSetup(d, gem, s);
                std::swap(s.vi13, s.vi14); // as after the batch the VU1 runs with the setup
            }
            const uint32_t out = s.vi14, other = s.vi13;
            const uint32_t qwords = gem ? 8u + 6u * n : 1u + 3u * n;
            const XdExtent *extent = xdExtent(source, n);
            if (s.vi11 != 0 || out + qwords > 1024u || n == 0u || !extent || !extent->palette)
            {
                ok = false;
                break;
            }
            const V mats[4] = {s.vf28, s.vf29, s.vf30, s.vf31};
            XdTokenReason why = s.vi12 != 0 ? xdCullTest(d, mats, *extent) : XdToken;
            const bool cullToken = why == XdCull && xdCullTokens(gem);
            if (cullToken)
                why = XdToken;
            if ((why == XdToken || why == XdCulled) && gem && !(xdRegisters(d, out, regs[0]) && xdRegisters(d, 982u, regs[1])))
                why = XdTag;
            if (why == XdToken && !(gem ? xdToken(d, source, n, extent->palette, out + 3u, mats, s.vf2, false, tok[0], cullToken) &&
                                              xdToken(d, source, n, extent->palette, 987u, mats, s.vf2, true, tok[1], cullToken)
                                        : xdToken(d, source, n, extent->palette, 1018u, mats, s.vf2, false, tok[0], cullToken)))
                why = XdTag;
            if (why != XdToken && why != XdCulled)
            {
                ok = false;
                break;
            }
            xdPacket(gem, why == XdCulled, regs, tok, packet);
            xdAppend(packets, packet);
            s.vi13 = static_cast<uint16_t>(out);
            s.vi14 = static_cast<uint16_t>(other);
        }
        _mm_setcsr(csr);
        if (!ok)
            packets.clear();
        return ok;
    }
    const bool s_xdDirectPlanSet = (rwobj::g_xdDirectPlan = &xdDirectPlan, true);

    // the input of a G3xd batch at top (4 qwords per vertex, as the instance data's unpacks leave them) from its mesh
    bool xdWriteInput(uint8_t *d, uint32_t top, uint32_t source, uint32_t n)
    {
        const rwobj::RwObjectVertex *mv = rwobj::g_mesh ? rwobj::g_mesh(source, n) : nullptr;
        const float *mw = rwobj::g_meshSkin ? rwobj::g_meshSkin(source, n) : nullptr;
        if (!mv || !mw || top + 4u * n > 1024u)
            return false;
        for (uint32_t k = 0; k < n; ++k)
        {
            uint8_t *v = d + (top + 4u * k) * 16u;
            std::memcpy(v, mv[k].pos, 16);
            std::memcpy(v + 16, mv[k].uv, 8);
            const int32_t nrm[4] = {static_cast<int32_t>(mv[k].nrm[0] * 128.0f), static_cast<int32_t>(mv[k].nrm[1] * 128.0f),
                                    static_cast<int32_t>(mv[k].nrm[2] * 128.0f), 0};
            std::memcpy(v + 32, nrm, 16);
            std::memcpy(v + 48, mw + 4u * k, 16);
        }
        return true;
    }
}

namespace
{
    // G3_SkinUvaPER's skinning pass (0x1f0 lit, 0xd30 unlit): each vertex of 5 qwords (xyz, uv, rgba int, normal int,
    // weights with the bone indices in their low 16 bits) gets its 4 bones' matrices (rows 699, 696..698 + index)
    // blended by its weights, from x to w, and is written back as 4 qwords from TOP: skinned position, uv, colour as
    // floats (times q3fb unless litColour) and, when lit, the skinned normal (int / 128). out: 4 * (itop + 1)
    // qwords, the memory the rest of the program reads (the slot after the batch and the unlit normals as they are).
    void skinGeneric(const uint8_t *d, uint32_t top, uint32_t itop, bool lit, uint8_t *out, bool litColour)
    {
        for (uint32_t q = 0; q < 4u * (itop + 1u); ++q)
            std::memcpy(out + q * 16u, d + ((top + q) & 0x3FFu) * 16u, 16);
        const V one = _mm_set1_ps(1.0f), inv128 = _mm_set1_ps(0.0078125f), scale = ld(d, 0x3fb);
        static constexpr uint32_t kRow[4] = {699u, 696u, 697u, 698u};
        for (uint32_t k = 0; k < itop; ++k)
        {
            const uint32_t v = top + 5u * k;
            const uint32_t *idx = reinterpret_cast<const uint32_t *>(d + ((v + 4u) & 0x3FFu) * 16u);
            const V w = ld(d, (v + 4u) & 0x3FFu);
            V rows[4];
            for (int r = 0; r < 4; ++r)
            {
                const auto m = [&](int bone) { return ld(d, (kRow[r] + (idx[bone] & 0xFFFFu)) & 0x3FFu); };
                V acc = mul(m(0), bc(w, 0));
                acc = madd(m(1), bc(w, 1), acc);
                acc = madd(m(2), bc(w, 2), acc);
                rows[r] = madd(m(3), bc(w, 3), acc);
            }
            const V p = ld(d, v & 0x3FFu);
            V acc = mul(rows[0], one);
            acc = madd(rows[1], bc(p, 0), acc);
            acc = madd(rows[2], bc(p, 1), acc);
            _mm_storeu_ps(reinterpret_cast<float *>(out + (4u * k) * 16u), madd(rows[3], bc(p, 2), acc));
            // the uv: stored as loaded for the first vertex, then through ADDx (+ 0: denormals flushed)
            if (k == 0u)
                std::memcpy(out + (4u * k + 1u) * 16u, d + ((v + 1u) & 0x3FFu) * 16u, 16);
            else
                _mm_storeu_ps(reinterpret_cast<float *>(out + (4u * k + 1u) * 16u), add(ld(d, (v + 1u) & 0x3FFu), _mm_setzero_ps()));
            const V c = itof0(ldi(d, (v + 2u) & 0x3FFu));
            _mm_storeu_ps(reinterpret_cast<float *>(out + (4u * k + 2u) * 16u), litColour ? c : mul(c, scale));
            if (lit)
            {
                const V n = mul(itof0(ldi(d, (v + 3u) & 0x3FFu)), inv128);
                acc = mul(rows[1], bc(n, 0));
                acc = madd(rows[2], bc(n, 1), acc);
                _mm_storeu_ps(reinterpret_cast<float *>(out + (4u * k + 3u) * 16u), madd(rows[3], bc(n, 2), acc));
            }
        }
    }
}

// the registers and memory the program leaves for a later MSCNT, which resumes at 0x138 without the setup; out is the
// buffer the batch wrote its packet to (vi14 at the start), other the second one (vi13), swapped when it kicks
namespace
{
    // PS2X_RWOBJ=1: the GenericPER batches drawn without clipping (G3_GenericPER, G3_UvaPER, G3_SkinUvaPER) go to the
    // GS as objects (gs_rw_object.h: object space vertices, matrix, lights, fog) instead of their GIF packet
    bool objectsWanted()
    {
        static const bool s_on = (std::getenv("PS2X_RWOBJ") && std::atoi(std::getenv("PS2X_RWOBJ")) != 0) ||
                                 (std::getenv("PS2X_RWGPU") && std::atoi(std::getenv("PS2X_RWGPU")) != 0);
        return s_on;
    }

    // PS2X_RWUVA=1: G3_UvaPER's batches of a guest mesh as tokens with the UV transform (FUva, rows q956..q958); with
    // PS2X_RWGPU=3, rw_hooks marks the instance data only the Uva bridge calls
    bool uvaObjectsWanted()
    {
        static const bool s_on = std::getenv("PS2X_RWUVA") && std::atoi(std::getenv("PS2X_RWUVA")) != 0;
        return s_on;
    }

    // PS2X_RWUVA=1 at a marker: the UV transform of the mesh's last Uva pass, for the passes of other programs that
    // follow (they read the UVs it animated in VU memory); nullptr when none (VuWorker thread)
    thread_local const rwobj::RwObjectUva *g_markerUva = nullptr;

    // G3_SkinUvaPER's bone palette: 4 rows per bone from 696 (x, y, z axes, translation); a weight's low 10 bits are
    // the row offset of its bone (of its low 16, which the VU1 adds to 696 in a 10-bit address)
    constexpr uint32_t kSkinPalette = 696u;

    // a skinned batch at top (5 qwords per vertex: xyz, uv, rgba, normal, weights) as a token of mesh: the bone count of
    // its palette (0: not a token, mesh left 0): same positions, UVs, colours, normals and weights as the mesh's batch,
    // bone offsets multiples of 4 within the palette. PS2X_RWSKIN_VERIFY=1 also compares the token's vertices (CPU
    // stage) with the object's, skinned by skinGeneric (in report()).
    uint32_t skinToken(const uint8_t *d, uint32_t top, uint32_t itop, bool lit, uint32_t &mesh, bool count = true)
    {
        mesh = 0;
        if (top + 5u * itop > 0x2b8u)
            return 0;
        const auto qw = [&](uint32_t v, uint32_t q) { return d + (top + 5u * v + q) * 16u; };
        const uint32_t id = rwobj::g_findMesh(rwobj::xyzHash(qw(0, 0), itop, 80u), itop);
        const rwobj::RwObjectVertex *mv = id ? rwobj::g_mesh(id, itop) : nullptr;
        const float *mw = id ? rwobj::g_meshSkin(id, itop) : nullptr;
        if (!mv || !mw)
        {
            if (count)
                g_skinStats.unknown.fetch_add(1, std::memory_order_relaxed), g_skinStats.unknownVerts.fetch_add(itop, std::memory_order_relaxed);
            return 0;
        }
        uint32_t maxRow = 0, minRow = 0xFFFFu, low = 0;
        for (uint32_t k = 0; k < itop; ++k)
        {
            int32_t c[4], n[4];
            std::memcpy(c, qw(k, 2), 16);
            std::memcpy(n, qw(k, 3), 16);
            bool same = !std::memcmp(qw(k, 1), mv[k].uv, 8) && !std::memcmp(qw(k, 4), mw + 4u * k, 16);
            for (int i = 0; i < 4; ++i)
                same = same && static_cast<float>(c[i]) == mv[k].col[i];
            for (int i = 0; i < 3 && lit; ++i)
                same = same && static_cast<float>(n[i]) * 0.0078125f == mv[k].nrm[i];
            if (!same)
            {
                if (count)
                    g_skinStats.differ.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
            uint32_t raw[4];
            std::memcpy(raw, qw(k, 4), 16);
            for (int b = 0; b < 4; ++b)
                // the VU1 adds the 16 bits to 696 in a 10-bit address: the bits above 0x3FF (left by the weight's
                // rounding) do not change the row
                maxRow = std::max(maxRow, raw[b] & 0x3FFu), minRow = std::min(minRow, raw[b] & 0x3FFu), low |= raw[b] & 3u;
        }
        if ((low || maxRow / 4u >= rwobj::kMaxBones) && !count)
            return 0;
        if (low || maxRow / 4u >= rwobj::kMaxBones)
        {
            (low ? g_skinStats.unaligned : g_skinStats.palette).fetch_add(1, std::memory_order_relaxed);
            if (!low)
            {
                g_skinStats.paletteVerts.fetch_add(itop, std::memory_order_relaxed);
                g_skinStats.paletteSpan[std::min(7u, (maxRow - minRow) / 4u / 16u)].fetch_add(1, std::memory_order_relaxed);
                static std::atomic<int> s_shown{0};
                if (s_shown.fetch_add(1) < 6)
                    std::fprintf(stderr, "[rwnative] skinned batch beyond the palette: itop=%u rows %u..%u\n", itop, minRow, maxRow);
            }
            return 0;
        }
        if (count)
            g_skinStats.tokens.fetch_add(1, std::memory_order_relaxed), g_skinStats.tokenVerts.fetch_add(itop, std::memory_order_relaxed);
        mesh = id;
        return maxRow / 4u + 1u;
    }

    // The object of a batch generic() drew (Drawn), from the same inputs: fx holds the setup registers it used.
    // Run with the VU rounding mode set (the per-batch light constants are computed as the VU1 does).
    // token: the batch of a guest mesh drawn from a marker (PS2X_RWGPU=3): its source, no vertex data (vd unused)
    bool objectPacket(const Program &prog, const uint8_t *d, uint32_t top, uint32_t itop, const uint8_t *vd, uint32_t vtop,
                      const V *uvs, const SideEffects &fx, std::vector<uint8_t> &o, uint32_t token = 0u, uint16_t extraFlags = 0u)
    {
        rwobj::RwObjectLight lights[24];
        uint32_t nLights = 0;
        const V surf = ld(d, 0x3fc);
        const bool lit = (static_cast<uint32_t>(_mm_extract_epi32(ldi(d, 0x3d4), 3)) & 0xFFFFu) != 0u;
        if (lit)
        {
            const V r0 = ld(d, 0x3d0), r1 = ld(d, 0x3d1), r2 = ld(d, 0x3d2), r3 = ld(d, 0x3d3);
            const V one = _mm_set1_ps(1.0f);
            for (uint32_t q = 0x3d4u;;)
            {
                if (q + 1u >= 0x3f0u || nLights == 24u)
                    return false;
                const uint32_t type = static_cast<uint32_t>(_mm_extract_epi32(ldi(d, q), 3)) & 0xFFFFu;
                const V c = ld(d, q), p = ld(d, q + 1u);
                V acc = mul(r0, bc(p, 0));
                acc = madd(r1, bc(p, 1), acc);
                V dir = madd(r2, bc(p, 2), acc);
                acc = madd(r2, bc(p, 2), acc);
                const V lpos = madd(r3, one, acc);
                rwobj::RwObjectLight &l = lights[nLights];
                l = {};
                l.type = type;
                if (type == rwobj::LAmbient)
                {
                    _mm_storeu_ps(l.colour, mul(c, bc(surf, 0)));
                    q += 1u;
                }
                else if (type == rwobj::LDirectional)
                {
                    const float negW = lane(msub(_mm_set1_ps(1.0f), bc(r3, 3), _mm_setzero_ps()), 3);
                    _mm_storeu_ps(l.colour, mul(c, bc(surf, 2)));
                    _mm_storeu_ps(l.vec, mul(dir, _mm_set1_ps(negW)));
                    q += 2u;
                }
                else if (type == rwobj::LPoint)
                {
                    const float invR = vuDiv(1.0f, lane(mul(p, r0), 3));
                    _mm_storeu_ps(l.colour, mul(c, bc(surf, 2)));
                    _mm_storeu_ps(l.vec, setLane(lpos, 3, -invR));
                    q += 2u;
                }
                else if (type == 129u || type == 130u)
                    return false;
                else
                    break;
                ++nLights;
            }
        }
        // PS2X_RWGPU=2: a batch of a guest mesh read by rw_hooks (same positions, its own UVs and colours) goes as a
        // token, without its vertices
        const bool uvaToken = (prog.uvTransform && uvaObjectsWanted()) || (token && g_markerUva);
        uint32_t mesh = token                                                     ? token
                        : rwobj::g_findMesh && !prog.skin && (!uvs || uvaToken) ? rwobj::g_findMesh(rwobj::xyzHash(vd + vtop * 16u, itop, 64u), itop)
                                                                                : 0u;
        // PS2X_RWSKIN=1: a skinned batch (G3_SkinUvaPER) of a guest mesh, by the positions before the skinning (d, 5
        // qwords per vertex), as a token with its bone palette (rows 696 + index of the 4 weights' low 16 bits)
        uint32_t bones = 0;
        static thread_local bool s_verifying = false;
        if (prog.skin && !token && rwobj::g_meshSkin && rwobj::g_findMesh && !uvs && !s_verifying)
            bones = skinToken(d, top, itop, lit, mesh);
        // same UVs (a previous pass of the batch may have animated them in place) and base colours
        if (const rwobj::RwObjectVertex *mv = mesh && !token && !bones ? rwobj::g_mesh(mesh, itop) : nullptr)
            for (uint32_t k = 0; k < itop && mesh; ++k)
            {
                int32_t c[4];
                std::memcpy(c, d + ((top + 4u * k + 2u) & 0x3FFu) * 16u, 16);
                if (std::memcmp(vd + ((vtop + 4u * k + 1u) & 0x3FFu) * 16u, mv[k].uv, 8) != 0 || static_cast<float>(c[0]) != mv[k].col[0] ||
                    static_cast<float>(c[1]) != mv[k].col[1] || static_cast<float>(c[2]) != mv[k].col[2] || static_cast<float>(c[3]) != mv[k].col[3])
                    mesh = 0u;
            }
        const uint16_t meshFlag = mesh ? static_cast<uint16_t>((bones ? rwobj::FMesh | rwobj::FSkin : rwobj::FMesh) | (uvaToken ? rwobj::FUva : 0u)) : 0u;
        const uint32_t bytes = rwobj::packetBytes(itop, nLights, static_cast<uint16_t>(meshFlag | (extraFlags & rwobj::FNear)), bones);
        o.resize(bytes);
        rwobj::writeCarrierTag(o.data(), bytes);
        rwobj::RwObjectHeader h{};
        h.source = mesh;
        h.bones = bones;
        h.magic = rwobj::kMagic;
        h.version = rwobj::kVersion;
        h.nVerts = itop;
        h.nLights = nLights;
        h.flags = static_cast<uint16_t>((lit ? rwobj::FLit : 0u) | (fx.storesTransformed ? rwobj::FFog : 0u) | meshFlag | extraFlags);
        __m128i tag = _mm_insert_epi32(ldi(d, 0x3fa), static_cast<int>(0x8000u | itop), 0);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&h.tagLo), tag);
        _mm_storeu_ps(h.m[0], fx.vf28);
        _mm_storeu_ps(h.m[1], fx.vf29);
        _mm_storeu_ps(h.m[2], fx.vf30);
        _mm_storeu_ps(h.m[3], fx.vf31);
        _mm_storeu_ps(h.off, fx.vf2);
        const V scale = ld(d, 0x3fb);
        _mm_storeu_ps(h.scale, scale);
        const V f6 = ld(d, 0x3f6);
        h.fog[0] = lane(f6, 2);
        h.fog[1] = lane(f6, 3);
        uint8_t *at = o.data() + 16u;
        std::memcpy(at, &h, sizeof(h));
        at += sizeof(h);
        std::memcpy(at, lights, nLights * sizeof(rwobj::RwObjectLight));
        at += nLights * sizeof(rwobj::RwObjectLight);
        if (bones)
            std::memcpy(at, d + kSkinPalette * 16u, bones * sizeof(rwobj::RwObjectBone));
        if (h.flags & rwobj::FUva)
        {
            // the UV pass's rows, applied to the mesh's UVs (the instance data's)
            rwobj::RwObjectUva ua;
            for (uint32_t r = 0; r < 3u; ++r)
                _mm_storeu_ps(ua.row[r], ld(d, 956u + r));
            if (!prog.uvTransform && g_markerUva)
                ua = *g_markerUva;
            std::memcpy(const_cast<rwobj::RwObjectUva *>(rwobj::uva(o.data(), h)), &ua, sizeof(ua));
        }
        if (h.flags & rwobj::FNear)
        {
            // the w-plane test of generic()'s clip pass: |q3fe.z * w + q3fd.z| <= w
            const rwobj::RwObjectPlanes wp{lane(ld(d, 0x3fe), 2), lane(ld(d, 0x3fd), 2), {0.0f, 0.0f}};
            std::memcpy(const_cast<rwobj::RwObjectPlanes *>(rwobj::planes(o.data(), h)), &wp, sizeof(wp));
        }
        static const bool s_skinVerify = std::getenv("PS2X_RWSKIN_VERIFY") && std::atoi(std::getenv("PS2X_RWSKIN_VERIFY")) != 0;
        if (bones && s_skinVerify)
        {
            // the token's vertices against those of the object of the skinned vertices, both by the CPU stage
            static thread_local std::vector<uint8_t> ref;
            static thread_local std::vector<GSVertex> a, b;
            s_verifying = true;
            const bool built = objectPacket(prog, d, top, itop, vd, vtop, uvs, fx, ref);
            s_verifying = false;
            rwobj::vertices(o.data(), h, a);
            if (built)
                rwobj::vertices(ref.data(), *reinterpret_cast<const rwobj::RwObjectHeader *>(ref.data() + 16u), b);
            double err = built && a.size() == b.size() ? 0.0 : 1e9;
            for (size_t k = 0; k < a.size() && k < b.size(); ++k)
                err = std::max({err, static_cast<double>(std::fabs(a[k].x - b[k].x)), static_cast<double>(std::fabs(a[k].y - b[k].y)),
                                std::fabs(static_cast<double>(a[k].z) - static_cast<double>(b[k].z)) / 16.0,
                                static_cast<double>(std::abs(a[k].r - b[k].r) + std::abs(a[k].g - b[k].g) + std::abs(a[k].b - b[k].b) +
                                                    std::abs(a[k].a - b[k].a) + std::abs(a[k].fog - b[k].fog))});
            g_skinStats.verifyMax = std::max(g_skinStats.verifyMax, err);
            (err > 1e-3 ? g_skinStats.verifyBad : g_skinStats.verified).fetch_add(1, std::memory_order_relaxed);
            if (err > 1e-3 && g_skinStats.verifyBad.load() <= 8)
                std::fprintf(stderr, "[rwnative] SKIN TOKEN MISMATCH itop=%u bones=%u err=%g\n", itop, bones, err);
        }
        if (mesh)
            return true;
        const V inv128 = _mm_set1_ps(0.0078125f);
        at = const_cast<uint8_t *>(rwobj::vertexData(o.data(), h));
        for (uint32_t k = 0; k < itop; ++k, at += sizeof(rwobj::RwObjectVertex))
        {
            rwobj::RwObjectVertex v{};
            _mm_storeu_ps(v.pos, ld(vd, vtop + 4u * k));
            _mm_storeu_ps(v.uv, uvs ? uvs[k] : ld(vd, vtop + 4u * k + 1u));
            const V base = prog.skin ? ld(vd, vtop + 4u * k + 2u) : itof0(ldi(d, top + 4u * k + 2u));
            _mm_storeu_ps(v.col, lit || prog.skin ? base : mul(base, scale));
            if (lit)
                _mm_storeu_ps(v.nrm, prog.skin ? ld(vd, vtop + 4u * k + 3u) : mul(itof0(ldi(d, top + 4u * k + 3u)), inv128));
            std::memcpy(at, &v, sizeof(v));
        }
        return true;
    }
}

namespace
{
    // PS2X_RWGEM=1: G3_GemGenericPER's batches as objects (and tokens at a marker): its base pass is GenericPER's
    // object; the environment map pass is the same object with FEnv, its GIF tag (q962) and rows q963..q966, drawn
    // after it. Lit batches only (the pass reads the normals); 646's two parts are one strip.
    bool gemObjectsWanted()
    {
        static const bool s_on = std::getenv("PS2X_RWGEM") && std::atoi(std::getenv("PS2X_RWGEM")) != 0;
        return s_on;
    }
    // PS2X_RWNEAR=1 (with PS2X_RWCLIP=1): a batch that crosses a w plane (near, far) as an object the GPU cuts in w
    // (FNear), when the GPU's vertex stage writes gl_ClipDistance: minW, the least w of its vertices (level 1, GLES:
    // every w >= kNearScreenMinW)
    bool nearObjectsWanted(float minW)
    {
        static const bool s_on = std::getenv("PS2X_RWNEAR") && std::atoi(std::getenv("PS2X_RWNEAR")) != 0;
        const int level = s_on ? rwobj::g_gpuNear.load(std::memory_order_relaxed) : 0;
        return level == 2 || (level == 1 && minW >= rwobj::kNearScreenMinW);
    }

    bool envObject(const uint8_t *d, const std::vector<uint8_t> &base, std::vector<uint8_t> &o, uint32_t partMax = 28u, bool skinned = false)
    {
        const rwobj::RwObjectHeader *b = rwobj::match(base.data(), static_cast<uint32_t>(base.size()));
        const uint32_t type = b ? static_cast<uint32_t>(b->tagLo >> 47) & 7u : 0u;
        if (!b || !(b->flags & rwobj::FLit) || ((b->flags & rwobj::FSkin) && !skinned) || (type != GS_PRIM_TRISTRIP && b->nVerts > partMax))
            return false;
        rwobj::RwObjectHeader h = *b;
        h.flags = static_cast<uint16_t>(h.flags | rwobj::FEnv);
        const __m128i tag = _mm_insert_epi32(ldi(d, 962u), static_cast<int>(0x8000u | h.nVerts), 0);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&h.tagLo), tag);
        const uint32_t bytes = rwobj::packetBytes(h.nVerts, h.nLights, h.flags, h.bones);
        // FSkin (G3_SkinGemGenericPER): the palette stays before the rows
        const uint32_t head = 16u + static_cast<uint32_t>(sizeof(h)) + h.nLights * static_cast<uint32_t>(sizeof(rwobj::RwObjectLight)) +
                              ((h.flags & rwobj::FSkin) ? h.bones * static_cast<uint32_t>(sizeof(rwobj::RwObjectBone)) : 0u);
        o.resize(bytes);
        rwobj::writeCarrierTag(o.data(), bytes);
        std::memcpy(o.data() + 16u, &h, sizeof(h));
        std::memcpy(o.data() + 16u + sizeof(h), base.data() + 16u + sizeof(h), head - 16u - sizeof(h));
        for (uint32_t r = 0; r < 4u; ++r)
            _mm_storeu_ps(reinterpret_cast<float *>(o.data() + head + 16u * r), ld(d, 963u + r));
        std::memcpy(o.data() + head + sizeof(rwobj::RwObjectEnv), base.data() + head, base.size() - head);
        return true;
    }
    // the passes in the order of the VU1's kicks: the fixed packet at 959, the base pass, the one at 956, the
    // environment pass (false, nothing sent, when a fixed packet is not whole)
    bool submitGem(PS2Memory *memory, const uint8_t *d, const std::vector<uint8_t> &base, const std::vector<uint8_t> &env)
    {
        const uint32_t fixed959 = gifPacketQwords(d, 959u), fixed956 = gifPacketQwords(d, 956u);
        if (!fixed959 || !fixed956)
            return false;
        memory->submitGifPacket(GifPathId::Path1, d + 959u * 16u, 16u * fixed959);
        memory->submitGifPacket(GifPathId::Path1, base.data(), static_cast<uint32_t>(base.size()));
        memory->submitGifPacket(GifPathId::Path1, d + 956u * 16u, 16u * fixed956);
        memory->submitGifPacket(GifPathId::Path1, env.data(), static_cast<uint32_t>(env.size()));
        return true;
    }
}

namespace
{
    // PS2X_RWGPU=3: a marker of a guest mesh (gs_rw_object.h, kTokenMscal) in place of its instance data. Each batch,
    // with the constants the setup and the bridge uploaded: a token if the batch is wholly inside the clip volume
    // (the 8 corners of its bounds; switch 422 always), nothing if wholly outside one of its planes, else its vertices
    // written at TOP 0 from the registry and the batch run as an MSCAL 0 (natively or on the VU1: clipping).
    enum class TokenPlan : uint8_t
    {
        Token,
        Cull,
        Run,
    };
    // why a batch of a marker is run instead of drawn as a token
    enum RunCause { RunProgram, RunVariant, RunFogW, RunStraddle, RunNear, RunObject, RunKick, kRunCauses };
    const char *kRunCauseNames[kRunCauses] = {"program", "variant", "q3fc.w", "straddling", "w planes", "object", "kick"};
    struct TokenStats
    {
        std::atomic<uint64_t> markers{0}, tokens{0}, culled{0}, run{0}, lost{0}, verifyOk{0}, verifyBad{0}, verifyStale{0}, verifyStaleRun{0};
        std::atomic<uint64_t> tokenVerts{0}, culledVerts{0}, runBy[kRunCauses]{}, runVertsBy[kRunCauses]{}, runNs{0}, planNs{0}, clipTokens{0}, gemTokens{0}, nearTokens{0}, nearLowW{0};
        std::atomic<uint64_t> wPlane[4]{}; // RunNear: clip flags of lane z (1: above, 2: below, 3: both)
        std::atomic<uint64_t> programVerts[6]{}; // RunProgram: vertices by resident program (kPrograms index, 4: none, 5: empty batch)
    };
    TokenStats g_tokenStats;
    struct Expected // PS2X_RWTOKEN_VERIFY: what the marker planned for the next batch the instance data runs
    {
        TokenPlan plan;
        std::vector<uint8_t> packet;
    };
    thread_local std::deque<Expected> g_expected;

    void tokenReport()
    {
        static auto s_last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - s_last < std::chrono::seconds(10))
            return;
        s_last = now;
        const TokenStats &t = g_tokenStats;
        std::fprintf(stderr, "[rwnative] markers=%llu: batches as tokens %llu, culled %llu, run %llu, lost %llu (verify: same %llu, differing %llu, unchecked %llu and %llu planned to run)\n",
                     static_cast<unsigned long long>(t.markers.load()), static_cast<unsigned long long>(t.tokens.load()),
                     static_cast<unsigned long long>(t.culled.load()), static_cast<unsigned long long>(t.run.load()),
                     static_cast<unsigned long long>(t.lost.load()), static_cast<unsigned long long>(t.verifyOk.load()),
                     static_cast<unsigned long long>(t.verifyBad.load()), static_cast<unsigned long long>(t.verifyStale.load()),
                     static_cast<unsigned long long>(t.verifyStaleRun.load()));
        char causes[320] = {0};
        int n = 0;
        for (int i = 0; i < kRunCauses; ++i)
            n += std::snprintf(causes + n, sizeof(causes) - n, " %s=%llu/%llu", kRunCauseNames[i], static_cast<unsigned long long>(t.runBy[i].load()),
                               static_cast<unsigned long long>(t.runVertsBy[i].load()));
        std::fprintf(stderr, "[rwnative] marker w planes crossed: +%llu -%llu both %llu; as tokens (PS2X_RWNEAR) %llu, run for a w < 1 (GLES) %llu\n",
                     static_cast<unsigned long long>(t.wPlane[1].load()), static_cast<unsigned long long>(t.wPlane[2].load()),
                     static_cast<unsigned long long>(t.wPlane[3].load()), static_cast<unsigned long long>(t.nearTokens.load()),
                     static_cast<unsigned long long>(t.nearLowW.load()));
        std::fprintf(stderr, "[rwnative] marker run by program (vertices): GenericPER %llu UvaPER %llu SkinUvaPER %llu Gem %llu none %llu empty %llu\n",
                     static_cast<unsigned long long>(t.programVerts[0].load()), static_cast<unsigned long long>(t.programVerts[1].load()),
                     static_cast<unsigned long long>(t.programVerts[2].load()), static_cast<unsigned long long>(t.programVerts[3].load()),
                     static_cast<unsigned long long>(t.programVerts[4].load()), static_cast<unsigned long long>(t.programVerts[5].load()));
        std::fprintf(stderr, "[rwnative] marker vertices: tokens %llu (straddling, clipped by the GPU: %llu batches; Gem: %llu), culled %llu; run by cause (batches/vertices):%s; us plan %llu, run %llu\n",
                     static_cast<unsigned long long>(t.tokenVerts.load()), static_cast<unsigned long long>(t.clipTokens.load()),
                     static_cast<unsigned long long>(t.gemTokens.load()),
                     static_cast<unsigned long long>(t.culledVerts.load()), causes,
                     static_cast<unsigned long long>(t.planNs.load() / 1000ull), static_cast<unsigned long long>(t.runNs.load() / 1000ull));
    }

    // with the VU rounding mode set
    TokenPlan planToken(const Program *prog, const uint8_t *d, const rwobj::MeshBatch &b, SideEffects &fx, std::vector<uint8_t> &o,
                        std::vector<uint8_t> &env, RunCause &cause, uint16_t &clipFlag)
    {
        clipFlag = 0u;
        const bool gem = prog == &kPrograms[3] && gemObjectsWanted();
        const bool uva = prog == &kPrograms[1] && uvaObjectsWanted();
        const bool handled = prog == &kPrograms[0] || gem || uva;
        const int variant = switchVariant(d);
        cause = !handled || b.nVerts == 0u ? RunProgram : variant == 0 || (gem && variant == 987) ? RunVariant : RunFogW;
        if (!handled || variant == 0 || (gem && variant == 987) || lane(ld(d, 0x3fc), 3) != 0.0f || b.nVerts == 0u)
            return TokenPlan::Run;
        V m0, m1, m2, m3, off;
        setupFromMemory(d, m0, m1, m2, m3, off);
        fx.vf28 = m0, fx.vf29 = m1, fx.vf30 = m2, fx.vf31 = m3, fx.vf2 = off;
        fx.variant = static_cast<uint32_t>(gem ? (variant == 422 ? 444 : 646) : variant + prog->variantBase);
        fx.storesTransformed = variant != 422;
        if (variant != 422)
        {
            // generic()'s clip test (variant 608) on the corners: the clip volume is convex
            const V fd = ld(d, 0x3fd), fe = ld(d, 0x3fe), one = _mm_set1_ps(1.0f);
            const V cs = _mm_setr_ps(lane(fd, 1), lane(fe, 1), lane(fe, 2), 1.0f);
            const auto flagsOf = [&](const float *xyz)
            {
                const V p = _mm_setr_ps(xyz[0], xyz[1], xyz[2], 1.0f);
                V acc = mul(m3, one);
                acc = _mm_blend_ps(acc, madd(m0, bc(p, 0), acc), 0xB);
                acc = _mm_blend_ps(acc, madd(m1, bc(p, 1), acc), 0xB);
                const V v3 = setLane(madd(m2, bc(p, 2), acc), 2, 0.0f);
                V k = mul(v3, cs);
                k = setLane(k, 2, lane(madd(bc(cs, 2), bc(v3, 3), _mm_set1_ps(lane(fd, 2))), 0));
                return clipFlags(k);
            };
            uint32_t andFlags = 63u, orFlags = 0u;
            for (int c = 0; c < 8; ++c)
            {
                const float p[3] = {(c & 1) ? b.hi[0] : b.lo[0], (c & 2) ? b.hi[1] : b.lo[1], (c & 4) ? b.hi[2] : b.lo[2]};
                const uint32_t f = flagsOf(p);
                andFlags &= f;
                orFlags |= f;
            }
            if (andFlags != 0u)
                return TokenPlan::Cull;
            if (orFlags != 0u)
            {
                // PS2X_RWCLIP=1: a batch straddling only the x / y planes (every vertex inside the w planes, so in
                // front of the eye) is a token whose triangles the GPU clips (FClip); one that may cross a w plane
                // (near, far) still runs, for the exact clipping
                static const bool s_gpuClip = std::getenv("PS2X_RWCLIP") && std::atoi(std::getenv("PS2X_RWCLIP")) != 0;
                cause = RunStraddle;
                if (!s_gpuClip)
                    return TokenPlan::Run;
                if (orFlags & 0x30u)
                {
                    const rwobj::RwObjectVertex *v = rwobj::g_mesh ? rwobj::g_mesh(b.source, b.nVerts) : nullptr;
                    uint32_t vertexFlags = v ? 0u : 0x30u;
                    for (uint32_t k = 0; v && k < b.nVerts && !(vertexFlags & 0x30u); ++k)
                        vertexFlags |= flagsOf(v[k].pos);
                    // the least w (FNear on GLES)
                    float minW = 3.4e38f;
                    for (uint32_t k = 0; v && (vertexFlags & 0x30u) && k < b.nVerts; ++k)
                        minW = std::min(minW, lane(madd(m2, _mm_set1_ps(v[k].pos[2]), madd(m1, _mm_set1_ps(v[k].pos[1]),
                                                                                             madd(m0, _mm_set1_ps(v[k].pos[0]), m3))), 3));
                    cause = RunNear;
                    if (vertexFlags & 0x30u)
                    {
                        g_tokenStats.wPlane[(vertexFlags >> 4) & 3u].fetch_add(1);
                        // PS2X_RWNEAR=1: cut in w by the GPU (FNear) when its vertex stage can
                        if (!v || !nearObjectsWanted(minW))
                        {
                            if (v && nearObjectsWanted(3.4e38f))
                                g_tokenStats.nearLowW.fetch_add(1);
                            return TokenPlan::Run;
                        }
                        clipFlag = rwobj::FNear;
                    }
                }
                clipFlag = static_cast<uint16_t>(clipFlag | rwobj::FClip);
            }
        }
        cause = RunObject;
        if (!objectPacket(*prog, d, 0u, b.nVerts, nullptr, 0u, nullptr, fx, o, b.source, clipFlag))
            return TokenPlan::Run;
        return !gem || envObject(d, o, env) ? TokenPlan::Token : TokenPlan::Run;
    }

    // PS2X_RWSKIN=2: a skinned batch (G3_SkinUvaPER) that can be a skinned token, judged without its skinning pass:
    // the clip test of generic() on the corners of the mesh's extent through each bone the batch uses (a vertex is a
    // blend of its bones' transforms, inside their hull; 1 % margin for the weights' low bits). Token (o) if wholly
    // inside, Cull if wholly outside one plane, else Run (skinGeneric and generic() as before). With the VU rounding
    // mode set. cont: the registers of an MSCNT continuation, else the setup from memory.
    TokenPlan planSkinToken(const Program &prog, const uint8_t *d, uint32_t top, uint32_t itop, bool lit, const Continuation *cont,
                            SideEffects &fx, std::vector<uint8_t> &o)
    {
        uint16_t clipFlag = 0u;
        const int variant = cont ? static_cast<int>(static_cast<uint32_t>(_mm_extract_epi32(ldi(d, 0x3ff), 1)) & 0xFFFFu) - prog.variantBase
                                 : switchVariant(d);
        if ((variant != 422 && variant != 608 && variant != 987) || top + 5u * itop > 0x2b8u)
            return TokenPlan::Run;
        uint32_t mesh = 0;
        const uint32_t bones = skinToken(d, top, itop, lit, mesh, false);
        const rwobj::RwObjectVertex *mv = bones ? rwobj::g_mesh(mesh, itop) : nullptr;
        if (!mv)
            return TokenPlan::Run;
        V m0, m1, m2, m3, off;
        if (cont)
            m0 = cont->vf28, m1 = cont->vf29, m2 = cont->vf30, m3 = cont->vf31, off = cont->vf2;
        else
            setupFromMemory(d, m0, m1, m2, m3, off);
        fx.vf28 = m0, fx.vf29 = m1, fx.vf30 = m2, fx.vf31 = m3, fx.vf2 = off;
        fx.variant = static_cast<uint32_t>(variant + prog.variantBase);
        fx.storesTransformed = variant != 422;
        if (variant != 422)
        {
            // the bones used and the mesh's extent (before the skinning)
            uint64_t used[2] = {0, 0};
            float lo[3] = {3.4e38f, 3.4e38f, 3.4e38f}, hi[3] = {-3.4e38f, -3.4e38f, -3.4e38f};
            for (uint32_t k = 0; k < itop; ++k)
            {
                uint32_t raw[4];
                std::memcpy(raw, d + (top + 5u * k + 4u) * 16u, 16);
                for (int b = 0; b < 4; ++b)
                {
                    // a weight with a zero exponent is 0 for the VU1 (denormal): its bone (often an unused row) is not
                    // part of the blend
                    const uint32_t bone = (raw[b] & 0x3FFu) >> 2;
                    if (raw[b] & 0x7F800000u)
                        used[bone >> 6] |= 1ull << (bone & 63u);
                }
                for (int i = 0; i < 3; ++i)
                    lo[i] = std::min(lo[i], mv[k].pos[i]), hi[i] = std::max(hi[i], mv[k].pos[i]);
            }
            const V c0 = _mm_setr_ps(0.5f * (lo[0] + hi[0]), 0.5f * (lo[1] + hi[1]), 0.5f * (lo[2] + hi[2]), 0.0f);
            const V e0 = _mm_setr_ps(0.5f * (hi[0] - lo[0]), 0.5f * (hi[1] - lo[1]), 0.5f * (hi[2] - lo[2]), 0.0f);
            const V absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
            V blo = _mm_set1_ps(3.4e38f), bhi = _mm_set1_ps(-3.4e38f);
            for (uint32_t bone = 0; bone < bones; ++bone)
            {
                if (!((used[bone >> 6] >> (bone & 63u)) & 1u))
                    continue;
                const uint32_t q = kSkinPalette + 4u * bone; // rows: x, y, z axes, translation (lanes x, y, z)
                const V ax = ld(d, q), ay = ld(d, q + 1u), az = ld(d, q + 2u), t = ld(d, q + 3u);
                const V c = add(add(add(t, mul(ax, bc(c0, 0))), mul(ay, bc(c0, 1))), mul(az, bc(c0, 2)));
                const V e = add(add(mul(_mm_and_ps(ax, absMask), bc(e0, 0)), mul(_mm_and_ps(ay, absMask), bc(e0, 1))),
                                mul(_mm_and_ps(az, absMask), bc(e0, 2)));
                blo = _mm_min_ps(blo, sub(c, e));
                bhi = _mm_max_ps(bhi, add(c, e));
            }
            const V margin = add(mul(sub(bhi, blo), _mm_set1_ps(0.01f)), _mm_set1_ps(1e-3f));
            blo = sub(blo, margin), bhi = add(bhi, margin);
            const V fd = ld(d, 0x3fd), fe = ld(d, 0x3fe), one = _mm_set1_ps(1.0f);
            const V cs = _mm_setr_ps(lane(fd, 1), lane(fe, 1), lane(fe, 2), 1.0f);
            uint32_t andFlags = 63u, orFlags = 0u;
            float minW = 3.4e38f; // on the box: w is linear, its least value at a corner
            for (int c = 0; c < 8; ++c)
            {
                const V p = _mm_blendv_ps(blo, bhi, _mm_castsi128_ps(_mm_setr_epi32(c & 1 ? -1 : 0, c & 2 ? -1 : 0, c & 4 ? -1 : 0, 0)));
                V acc = mul(m3, one);
                acc = _mm_blend_ps(acc, madd(m0, bc(p, 0), acc), 0xB);
                acc = _mm_blend_ps(acc, madd(m1, bc(p, 1), acc), 0xB);
                const V v3 = setLane(madd(m2, bc(p, 2), acc), 2, 0.0f);
                minW = std::min(minW, lane(v3, 3));
                V k = mul(v3, cs);
                k = setLane(k, 2, lane(madd(bc(cs, 2), bc(v3, 3), _mm_set1_ps(lane(fd, 2))), 0));
                const uint32_t f = clipFlags(k);
                andFlags &= f;
                orFlags |= f;
            }
            if (andFlags != 0u)
                return TokenPlan::Cull;
            // PS2X_RWVU0=1 (with PS2X_RWCLIP=1): a straddling one is a token the GPU clips (FClip), cut in w (FNear) when
            // its box crosses a w plane, as planToken does with the marker batches
            static const bool s_gpuClip = std::getenv("PS2X_RWCLIP") && std::atoi(std::getenv("PS2X_RWCLIP")) != 0 &&
                                          std::getenv("PS2X_RWVU0") && std::atoi(std::getenv("PS2X_RWVU0")) != 0 &&
                                          !(std::getenv("PS2X_RWVU0_SKINCLIP") && std::atoi(std::getenv("PS2X_RWVU0_SKINCLIP")) == 0);
            if (orFlags != 0u && (!s_gpuClip || ((orFlags & 0x30u) && !nearObjectsWanted(minW))))
                return TokenPlan::Run;
            if (orFlags != 0u)
                clipFlag = static_cast<uint16_t>(rwobj::FClip | ((orFlags & 0x30u) ? rwobj::FNear : 0u));
        }
        return objectPacket(prog, d, top, itop, d, top, nullptr, fx, o, 0u, clipFlag) &&
                       (rwobj::match(o.data(), static_cast<uint32_t>(o.size()))->flags & rwobj::FSkin)
                   ? TokenPlan::Token
                   : TokenPlan::Run;
    }

    // the batch's input as the instance data's unpacks leave it at TOP (xyz, uv, rgba, normal; w lanes kept); uva: the
    // UVs as the mesh's last Uva pass left them (G3_UvaPER's UV pass, VU rounding)
    bool writeBatchInput(uint8_t *d, uint32_t top, const rwobj::MeshBatch &b, const rwobj::RwObjectUva *uva = nullptr)
    {
        const rwobj::RwObjectVertex *v = rwobj::g_mesh ? rwobj::g_mesh(b.source, b.nVerts) : nullptr;
        if (!v || top + 4u * b.nVerts > 0x3c3u)
            return false;
        for (uint32_t k = 0; k < b.nVerts; ++k)
        {
            uint8_t *q = d + (top + 4u * k) * 16u;
            std::memcpy(q, v[k].pos, 12);
            std::memcpy(q + 16, v[k].uv, 8);
            if (uva)
            {
                const unsigned previousCsr = _mm_getcsr();
                _mm_setcsr((previousCsr & ~0x6000u) | 0x6000u | 0x8040u);
                const V uv = _mm_setr_ps(v[k].uv[0], v[k].uv[1], 0.0f, 0.0f);
                V acc = mul(_mm_loadu_ps(uva->row[2]), _mm_set1_ps(1.0f));
                acc = madd(_mm_loadu_ps(uva->row[0]), bc(uv, 0), acc);
                acc = madd(_mm_loadu_ps(uva->row[1]), bc(uv, 1), acc);
                _mm_setcsr(previousCsr);
                float t[4];
                _mm_storeu_ps(t, acc);
                std::memcpy(q + 16, t, 8);
            }
            const int32_t c[4] = {static_cast<int32_t>(v[k].col[0]), static_cast<int32_t>(v[k].col[1]), static_cast<int32_t>(v[k].col[2]),
                                  static_cast<int32_t>(v[k].col[3])};
            std::memcpy(q + 32, c, 16);
            const int32_t n[3] = {static_cast<int32_t>(std::lround(v[k].nrm[0] * 128.0f)), static_cast<int32_t>(std::lround(v[k].nrm[1] * 128.0f)),
                                  static_cast<int32_t>(std::lround(v[k].nrm[2] * 128.0f))};
            std::memcpy(q + 48, n, 12);
        }
        return true;
    }

    // verify: the next expected batch against what the instance data's batch gave
    void checkExpected(Outcome outcome, bool asObject, const std::vector<uint8_t> &obj)
    {
        if (g_expected.empty())
            return;
        const Expected e = std::move(g_expected.front());
        g_expected.pop_front();
        bool same = e.plan == TokenPlan::Run || (e.plan == TokenPlan::Cull && outcome == Culled);
        if (e.plan == TokenPlan::Token && outcome == Drawn && asObject)
        {
            const auto *a = rwobj::match(e.packet.data(), static_cast<uint32_t>(e.packet.size()));
            const auto *b = rwobj::match(obj.data(), static_cast<uint32_t>(obj.size()));
            rwobj::RwObjectHeader ha, hb;
            if (a && b)
            {
                ha = *a, hb = *b;
                ha.flags &= ~rwobj::FMesh, hb.flags &= ~rwobj::FMesh;
                ha.source = hb.source = 0;
                same = std::memcmp(&ha, &hb, sizeof(ha)) == 0 &&
                       std::memcmp(a + 1, b + 1, a->nLights * sizeof(rwobj::RwObjectLight)) == 0;
            }
        }
        (same ? g_tokenStats.verifyOk : g_tokenStats.verifyBad).fetch_add(1);
        if (!same && g_tokenStats.verifyBad.load() <= 8)
            std::fprintf(stderr, "[rwnative] TOKEN MISMATCH planned %d, batch outcome %d (object %d)\n", static_cast<int>(e.plan),
                         static_cast<int>(outcome), asObject ? 1 : 0);
    }
}

#define applySetupState(vu, vuData, fx, drawn, out, other)                                                              \
    do                                                                                                                  \
    {                                                                                                                   \
        _mm_storeu_ps((vu).m_state.vf[28], (fx).vf28);                                                                  \
        _mm_storeu_ps((vu).m_state.vf[29], (fx).vf29);                                                                  \
        _mm_storeu_ps((vu).m_state.vf[30], (fx).vf30);                                                                  \
        _mm_storeu_ps((vu).m_state.vf[31], (fx).vf31);                                                                  \
        _mm_storeu_ps((vu).m_state.vf[2], (fx).vf2);                                                                    \
        (vu).m_state.vi[12] = static_cast<int32_t>((fx).variant);                                                      \
        (vu).m_state.vi[13] = static_cast<int32_t>((drawn) ? (out) : (other));                                          \
        (vu).m_state.vi[14] = static_cast<int32_t>((drawn) ? (other) : (out));                                          \
        (vu).m_state.vi[15] = 39;                                                                                       \
        const uint32_t v12 = (fx).variant;                                                                              \
        std::memcpy((vuData) + 0x3ff * 16 + 4, &v12, 4);                                                                \
    } while (0)

namespace
{
    // the program in VU1 code memory, identified once per code upload (VuWorker thread)
    const Program *residentProgram(const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory)
    {
        static uint64_t s_generation = ~0ull;
        static const Program *s_program = nullptr;
        const uint64_t generation = memory->getVU1CodeGeneration();
        if (generation != s_generation)
        {
            static CodeRef s_programCode[] = {{kPrograms[0].hash, kPrograms[0].span, ~0u, {}},
                                              {kPrograms[1].hash, kPrograms[1].span, ~0u, {}},
                                              {kPrograms[2].hash, kPrograms[2].span, ~0u, {}},
                                              {kPrograms[3].hash, kPrograms[3].span, ~0u, {}},
                                              {kPrograms[4].hash, kPrograms[4].span, ~0u, {}}};
            static_assert(sizeof(kPrograms) / sizeof(kPrograms[0]) == 5, "one CodeRef per program");
            s_program = nullptr;
            for (size_t i = 0; i < (skinGemWanted() ? 5u : 4u) && !s_program; ++i)
                if (s_programCode[i].matches(vuCode, codeSize))
                    s_program = &kPrograms[i];
            s_generation = generation;
        }
        return s_program;
    }
}

bool VU1Interpreter::runRwNative(uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize, GS &gs,
                                 PS2Memory *memory, uint32_t startPC, uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    // a marker of a guest mesh (PS2X_RWGPU=3): never run on the VU1, whatever happens
    if (startPC >= rwobj::kTokenMscal * 8u && m_unit == Unit::VU1)
    {
        const uint32_t imm = startPC / 8u;
        const uint32_t mesh = ((imm & 0x3FFFu) << 10) | (itop & 0x3FFu);
        const bool verify = (imm & rwobj::kTokenVerify) != 0u;
        uint32_t count = 0;
        const rwobj::MeshBatch *batches = rwobj::g_meshBatches ? rwobj::g_meshBatches(mesh, count) : nullptr;
        // PS2X_RWDIRECT=1: the packets rw_hooks planned on the GameThread at the bridge call, nothing else to do here
        if (mesh & rwobj::kDirectMesh)
        {
            static thread_local std::vector<uint8_t> direct;
            if (!memory || !rwobj::g_xdDirectFetch || !rwobj::g_xdDirectFetch(mesh & (rwobj::kDirectMesh - 1u), direct))
            {
                g_xdDirectStats.lost.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            m_activeVuData = vuData;
            m_activeVuDataSize = dataSize;
            m_activeGs = &gs;
            m_activeMemory = memory;
            if (m_xgkick.active)
                advanceXgkickTo(m_xgkick.progressCycle + (1ull << 20));
            for (size_t at = 0; at + 4u <= direct.size();)
            {
                uint32_t size;
                std::memcpy(&size, direct.data() + at, 4);
                memory->submitGifPacket(GifPathId::Path1, direct.data() + at + 4u, size);
                at += 4u + size;
                g_xdDirectStats.drawn.fetch_add(1, std::memory_order_relaxed);
            }
            tokenReport();
            return true;
        }
        g_tokenStats.markers.fetch_add(1);
        // PS2X_RWDIRECT_VERIFY=1: the constants rw_hooks queued at the bridge call this marker stands for
        static thread_local std::vector<uint8_t> shadowRows;
        if (rwobj::g_xdShadow && !rwobj::g_xdShadow(mesh, shadowRows))
            shadowRows.clear();
        if (!batches || codeSize != 0x4000u || dataSize != 0x4000u || !memory)
        {
            g_tokenStats.lost.fetch_add(1);
            tokenReport();
            return true;
        }
        for (const Expected &e : g_expected) // batches planned by the previous marker that no batch run checked
            (e.plan == TokenPlan::Run ? g_tokenStats.verifyStaleRun : g_tokenStats.verifyStale).fetch_add(1);
        g_expected.clear();
        // PS2X_RWXD=1: a G3xd mesh (rw_hooks marks its instance data): its batches resume the program where it stopped
        // (the JR vi15 to the skinning pass), as tokens, nothing when culled, else run from the registry's vertices
        if (xdWanted() && rwobj::g_meshSkin && count && rwobj::g_meshSkin(batches[0].source, batches[0].nVerts))
        {
            g_xdTokens.markers.fetch_add(1, std::memory_order_relaxed);
            if (verify)
            {
                tokenReport();
                return true; // the instance data follows
            }
            uint32_t jr = g_rwNativeStopPc; // where the next batch resumes: as the VU1 or the last token left it
            static CodeRef s_skinBlock{kSkinPassHash, kSkinPassSize, kSkinPassSkip, {}};
            static CodeRef s_genericPass2{kXdGenericPass2Hash, kXdGenericPass2Size, ~0u, {}};
            static CodeRef s_gemPass2{kXdGemPass2Hash, kXdGemPass2Size, ~0u, {}};
            static thread_local CodeRefCache s_skinCache, s_genericCache, s_gemCache;
            static thread_local std::vector<uint8_t> xdTok[2], xdRegs[2];
            if (rwobj::g_xdShadow)
                xdShadowCompare(shadowRows, vuData, xdSetupKind(vuCode, codeSize, memory->getVU1CodeGeneration()) == 1);
            // PS2X_RWDIRECT_VERIFY=2: the packets planned on the GameThread follow the rows; those built here are kept
            // to compare (rows 721..723, copied in the tokens before the palette and never uploaded, emptied first)
            constexpr size_t kShadowBytes = 16u + (1024u - rwobj::kXdShadowFirst) * 16u;
            const bool comparePackets = rwobj::g_xdShadow && shadowRows.size() > kShadowBytes;
            bool ownComplete = true;
            if (comparePackets)
            {
                std::memset(vuData + 721u * 16u, 0, 48);
                t_xdOwnPackets.clear();
                t_xdOwnRecord = true;
            }
            else if (rwobj::g_xdShadow && !shadowRows.empty())
                g_xdDirectStats.none.fetch_add(1, std::memory_order_relaxed);
            for (uint32_t k = 0; k < count; ++k)
            {
                const uint32_t n = batches[k].nVerts, source = batches[k].source;
                if (batches[k].mscal != ~0u)
                {
                    // the batch that starts the program (its setup): run by the VU1 from the registry's vertices
                    if (!xdWriteInput(vuData, 0u, source, n))
                    {
                        g_tokenStats.lost.fetch_add(1);
                        continue;
                    }
                    // PS2X_RWXDSETUP=1 (voie V20): the setup with the batch's first vertex only (a strip of one
                    // vertex draws nothing), then the batch as the following ones (token, or the VU1 from where it stopped)
                    static const bool s_lean = std::getenv("PS2X_RWXDSETUP") && std::atoi(std::getenv("PS2X_RWXDSETUP")) != 0;
                    // PS2X_RWXDSETUP=2: the setup computed here (xdSetup), the VU1 not run
                    const int setupKind = s_lean && batches[k].mscal == 0u && (xdSetupMode() >= 2 || xdSetupVerify())
                                              ? xdSetupKind(vuCode, codeSize, memory->getVU1CodeGeneration())
                                              : -1;
                    if (setupKind >= 0)
                    {
                        static thread_local std::vector<uint8_t> s_copy;
                        const bool verifySetup = xdSetupVerify();
                        uint8_t *d = vuData;
                        if (verifySetup)
                        {
                            s_copy.assign(vuData, vuData + dataSize);
                            d = s_copy.data();
                        }
                        XdSetup setup = xdSetupFrom(m_state);
                        const unsigned csr = _mm_getcsr();
                        _mm_setcsr((csr & ~0x6000u) | 0x6000u | 0x8040u);
                        xdSetup(d, setupKind == 1, setup);
                        _mm_setcsr(csr);
                        if (verifySetup)
                        {
                            execute(vuCode, codeSize, vuData, dataSize, gs, memory, batches[k].mscal, 0u, 1u, maxCycles);
                            xdSetupCompare(m_state, vuData, setup, d, setupKind == 1);
                        }
                        else
                        {
                            xdSetupTo(m_state, setup, setupKind == 1);
                            g_xdSetupStats.native.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    else
                        execute(vuCode, codeSize, vuData, dataSize, gs, memory, batches[k].mscal, 0u, s_lean ? 1u : n, maxCycles);
                    jr = m_state.pc;
                    g_xdTokens.markerRun.fetch_add(1, std::memory_order_relaxed);
                    if (!s_lean)
                        continue;
                    g_xdTokens.leanSetups.fetch_add(1, std::memory_order_relaxed);
                }
                const uint64_t generation = memory->getVU1CodeGeneration();
                const uint32_t start = (static_cast<uint32_t>(m_state.vi[15]) & 0xFFFFu) * 8u;
                const bool atJr = jr + 8u <= codeSize && *reinterpret_cast<const uint32_t *>(vuCode + jr) == 0x48007800u &&
                                  *reinterpret_cast<const uint32_t *>(vuCode + jr + 4u) == 0x000002ffu &&
                                  s_skinCache.lookup(s_skinBlock, generation, start, vuCode, codeSize);
                const bool generic = atJr && s_genericCache.lookup(s_genericPass2, generation, start + kSkinPassSize, vuCode, codeSize);
                const bool gemPass = atJr && !generic && s_gemCache.lookup(s_gemPass2, generation, start + kSkinPassSize, vuCode, codeSize);
                const uint32_t xdOut = static_cast<uint32_t>(m_state.vi[14]) & 0xFFFFu, xdOther = static_cast<uint32_t>(m_state.vi[13]) & 0xFFFFu;
                const uint32_t qwords = gemPass ? 8u + 6u * n : 1u + 3u * n;
                const bool cullVariant = m_state.vi[12] != 0;
                const XdExtent *extent = xdExtent(source, n);
                XdTokenReason why = !(generic || gemPass) || m_state.vi[11] != 0 || xdOut + qwords > 1024u || n == 0u ? XdProgram
                                    : !extent || !extent->palette                                                    ? XdPalette
                                                                                                                     : XdToken;
                const V mats[4] = {_mm_loadu_ps(m_state.vf[28]), _mm_loadu_ps(m_state.vf[29]), _mm_loadu_ps(m_state.vf[30]),
                                   _mm_loadu_ps(m_state.vf[31])};
                const V vf2 = _mm_loadu_ps(m_state.vf[2]);
                const unsigned previousCsr = _mm_getcsr();
                _mm_setcsr((previousCsr & ~0x6000u) | 0x6000u | 0x8040u); // round to zero, FTZ, DAZ
                const auto planStart = std::chrono::steady_clock::now();
                if (why == XdToken && cullVariant)
                    why = xdCullTest(vuData, mats, *extent);
                const bool cullToken = why == XdCull && xdCullTokens(gemPass);
                if (cullToken)
                    why = XdToken;
                if ((why == XdToken || why == XdCulled) && gemPass && !(xdRegisters(vuData, xdOut, xdRegs[0]) && xdRegisters(vuData, 982u, xdRegs[1])))
                    why = XdTag;
                if (why == XdToken && !(gemPass ? xdToken(vuData, source, n, extent->palette, xdOut + 3u, mats, vf2, false, xdTok[0], cullToken) &&
                                                      xdToken(vuData, source, n, extent->palette, 987u, mats, vf2, true, xdTok[1], cullToken)
                                                : xdToken(vuData, source, n, extent->palette, 1018u, mats, vf2, false, xdTok[0], cullToken)))
                    why = XdTag;
                _mm_setcsr(previousCsr);
                g_tokenStats.planNs.fetch_add(static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - planStart).count()));
                if (why == XdToken || why == XdCulled)
                {
                    m_activeVuData = vuData;
                    m_activeVuDataSize = dataSize;
                    m_activeGs = &gs;
                    m_activeMemory = memory;
                    if (m_xgkick.active)
                        advanceXgkickTo(m_xgkick.progressCycle + (1ull << 20));
                    if (m_xgkick.active)
                        why = XdKick;
                }
                xdTokenCount(why == XdToken && cullToken ? XdCullToken : why, n);
                if (why == XdToken || why == XdCulled)
                {
                    xdSubmit(memory, gemPass, why == XdCulled, xdRegs, xdTok);
                    m_cycle += 28u * n + 40u * n;
                    m_state.cycles = m_cycle;
                    m_state.vi[13] = static_cast<int32_t>(xdOut);
                    m_state.vi[14] = static_cast<int32_t>(xdOther);
                    m_state.vi[15] = static_cast<int32_t>(start / 8u);
                    m_state.pc = jr;
                    m_state.ebit = false;
                    m_state.haltAfterDelaySlot = false;
                    m_state.branchPending = false;
                    g_tokenStats.tokens.fetch_add(1, std::memory_order_relaxed);
                    g_tokenStats.tokenVerts.fetch_add(n, std::memory_order_relaxed);
                    continue;
                }
                // run: the batch's input below the packet buffers, then the MSCNT it stands for
                const uint32_t top = 0u;
                if (4u * n + 1u > std::min(xdOut, xdOther) || !xdWriteInput(vuData, top, source, n))
                {
                    g_tokenStats.lost.fetch_add(1);
                    continue;
                }
                m_state.pc = jr;
                const auto runStart = std::chrono::steady_clock::now();
                resume(vuCode, codeSize, vuData, dataSize, gs, memory, top, n, maxCycles);
                jr = m_state.pc;
                g_tokenStats.runNs.fetch_add(static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - runStart).count()));
                g_xdTokens.markerRun.fetch_add(1, std::memory_order_relaxed);
                ownComplete = false;
            }
            if (comparePackets)
            {
                t_xdOwnRecord = false;
                const bool same = ownComplete && t_xdOwnPackets.size() == shadowRows.size() - kShadowBytes &&
                                  std::memcmp(t_xdOwnPackets.data(), shadowRows.data() + kShadowBytes, t_xdOwnPackets.size()) == 0;
                (same ? g_xdDirectStats.same : g_xdDirectStats.differ).fetch_add(1, std::memory_order_relaxed);
                if (!same && g_xdDirectStats.differ.load() <= 6)
                {
                    size_t at = 0;
                    const size_t n = std::min(t_xdOwnPackets.size(), shadowRows.size() - kShadowBytes);
                    while (at < n && t_xdOwnPackets[at] == shadowRows[kShadowBytes + at])
                        ++at;
                    std::fprintf(stderr, "[rwnative] XD DIRECT MISMATCH mesh %u: here %zu bytes (complete %d), planned %zu, first difference at %zu\n", mesh,
                                 t_xdOwnPackets.size(), ownComplete, shadowRows.size() - kShadowBytes, at);
                }
            }
            tokenReport();
            return true;
        }
        const Program *prog = residentProgram(vuCode, codeSize, memory);
        static thread_local std::vector<uint8_t> token, envToken;
        static thread_local SideEffects tfx;
        const bool gem = prog == &kPrograms[3];
        // PS2X_RWUVA=1: a Uva pass records its transform for the mesh; another program's pass applies the last one
        static thread_local std::unordered_map<uint32_t, rwobj::RwObjectUva> s_lastUva;
        g_markerUva = nullptr;
        if (uvaObjectsWanted() && prog == &kPrograms[1])
        {
            rwobj::RwObjectUva &ua = s_lastUva[mesh];
            for (uint32_t r = 0; r < 3u; ++r)
                _mm_storeu_ps(ua.row[r], ld(vuData, 956u + r));
        }
        else if (uvaObjectsWanted())
        {
            const auto it = s_lastUva.find(mesh);
            g_markerUva = it != s_lastUva.end() ? &it->second : nullptr;
        }
        bool setupLeft = false; // the VU registers are those of a token's setup, not of a batch run after it
        for (uint32_t k = 0; k < count; ++k)
        {
            const unsigned previousCsr = _mm_getcsr();
            _mm_setcsr((previousCsr & ~0x6000u) | 0x6000u | 0x8040u); // round to zero, FTZ, DAZ
            const auto planStart = std::chrono::steady_clock::now();
            RunCause cause = RunProgram;
            uint16_t clipFlag = 0u;
            TokenPlan plan = planToken(prog, vuData, batches[k], tfx, token, envToken, cause, clipFlag);
            _mm_setcsr(previousCsr);
            const auto planEnd = std::chrono::steady_clock::now();
            g_tokenStats.planNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(planEnd - planStart).count()));
            if (verify)
            {
                g_expected.push_back({plan, plan == TokenPlan::Token ? token : std::vector<uint8_t>{}});
                continue;
            }
            if (plan == TokenPlan::Token)
            {
                // the previous program's packet first, as for a native batch
                m_activeVuData = vuData;
                m_activeVuDataSize = dataSize;
                m_activeGs = &gs;
                m_activeMemory = memory;
                if (m_xgkick.active)
                    advanceXgkickTo(m_xgkick.progressCycle + (1ull << 20));
                if (m_xgkick.active)
                    plan = TokenPlan::Run, cause = RunKick;
            }
            if (plan == TokenPlan::Token && gem && !submitGem(memory, vuData, token, envToken))
                plan = TokenPlan::Run, cause = RunObject;
            if (plan == TokenPlan::Token)
            {
                if (!gem)
                    memory->submitGifPacket(GifPathId::Path1, token.data(), static_cast<uint32_t>(token.size()));
                g_tokenStats.tokens.fetch_add(1);
                g_tokenStats.tokenVerts.fetch_add(batches[k].nVerts);
                if (clipFlag)
                    g_tokenStats.clipTokens.fetch_add(1);
                if (gem)
                    g_tokenStats.gemTokens.fetch_add(1);
                if (clipFlag & rwobj::FNear)
                    g_tokenStats.nearTokens.fetch_add(1);
                setupLeft = true;
            }
            else if (plan == TokenPlan::Cull)
            {
                g_tokenStats.culled.fetch_add(1);
                g_tokenStats.culledVerts.fetch_add(batches[k].nVerts);
                setupLeft = true;
            }
            else if (writeBatchInput(vuData, 0u, batches[k], g_markerUva))
            {
                execute(vuCode, codeSize, vuData, dataSize, gs, memory, 0u, 0u, batches[k].nVerts, maxCycles);
                g_tokenStats.run.fetch_add(1);
                g_tokenStats.runBy[cause].fetch_add(1);
                g_tokenStats.runVertsBy[cause].fetch_add(batches[k].nVerts);
                if (cause == RunProgram)
                    g_tokenStats.programVerts[batches[k].nVerts == 0u ? 5 : prog ? prog - kPrograms : 4].fetch_add(batches[k].nVerts ? batches[k].nVerts : 1u);
                g_tokenStats.runNs.fetch_add(static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - planEnd).count()));
                setupLeft = false;
            }
            else
                g_tokenStats.lost.fetch_add(1);
        }
        g_markerUva = nullptr;
        if (setupLeft)
        {
            // as after a culled batch: the setup's registers for a continuation, the program at its end
            applySetupState(*this, vuData, tfx, false, prog->out, prog->other);
            if (gem) // runGemNative's three buffers as after a setup, and its continuation mark
            {
                m_state.vi[12] = 448;
                m_state.vi[13] = tfx.variant == 646u ? 563 : 617;
                m_state.vi[14] = tfx.variant == 646u ? 678 : 786;
                m_state.vi[15] = 40;
            }
            m_state.pc = prog->resumePc;
            m_state.ebit = false;
            m_state.haltAfterDelaySlot = false;
            m_state.branchPending = false;
        }
        tokenReport();
        return true;
    }
    const int m = mode();
    if (m == 0 || m_unit != Unit::VU1 || codeSize != 0x4000u || dataSize != 0x4000u || !memory || m_reference)
        return false;
    // PS2X_RWXDSETUP=1 (voie V20): the MSCAL 0 of a G3xd skin pipeline (its skinning pass at 0x288) outside markers:
    // the setup with the first vertex only (its input kept: the pass compacts the vertices in place), then the batch
    // from where the VU1 stopped, as an MSCNT (the skinning pass below, native)
    static const bool s_xdLean = std::getenv("PS2X_RWXDSETUP") && std::atoi(std::getenv("PS2X_RWXDSETUP")) != 0;
    if (s_xdLean && startPC == 0u && m_unit == Unit::VU1 && (itop & 0x3FFu) > 1u && (top & 0x3FFu) + 5u <= dataSize / 16u &&
        codeSize == 0x4000u && memory)
    {
        static CodeRef s_leanSkinBlock{kSkinPassHash, kSkinPassSize, kSkinPassSkip, {}};
        static thread_local CodeRefCache s_leanCache;
        if (s_leanCache.lookup(s_leanSkinBlock, memory->getVU1CodeGeneration(), 0x288u, vuCode, codeSize))
        {
            // PS2X_RWXDSETUP=2: the setup computed here (xdSetup), the VU1 not run
            const int setupKind = xdSetupMode() >= 2 || xdSetupVerify() ? xdSetupKind(vuCode, codeSize, memory->getVU1CodeGeneration()) : -1;
            const bool verifySetup = setupKind >= 0 && xdSetupVerify();
            static thread_local std::vector<uint8_t> s_copy;
            XdSetup setup = xdSetupFrom(m_state);
            if (setupKind >= 0)
            {
                uint8_t *d = vuData;
                if (verifySetup)
                {
                    s_copy.assign(vuData, vuData + dataSize);
                    d = s_copy.data();
                }
                const unsigned csr = _mm_getcsr();
                _mm_setcsr((csr & ~0x6000u) | 0x6000u | 0x8040u);
                xdSetup(d, setupKind == 1, setup);
                _mm_setcsr(csr);
            }
            if (setupKind >= 0 && !verifySetup)
            {
                xdSetupTo(m_state, setup, setupKind == 1);
                g_xdSetupStats.native.fetch_add(1, std::memory_order_relaxed);
            }
            else
            {
                uint8_t saved[5u * 16u];
                std::memcpy(saved, vuData + (top & 0x3FFu) * 16u, sizeof(saved));
                m_state.itop = 1u;
                const auto leanStart = std::chrono::steady_clock::now();
                runVerified(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
                rwNativeLeftOnVu(vuCode, codeSize, 0u, false, 1u,
                                 static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - leanStart).count()));
                std::memcpy(vuData + (top & 0x3FFu) * 16u, saved, sizeof(saved));
                if (verifySetup)
                    xdSetupCompare(m_state, vuData, setup, s_copy.data(), setupKind == 1);
            }
            g_xdTokens.leanSetups.fetch_add(1, std::memory_order_relaxed);
            resume(vuCode, codeSize, vuData, dataSize, gs, memory, top, itop, maxCycles);
            return true;
        }
    }
    // an MSCNT into a G3xd skin pipeline (JR vi15 to its skinning pass): the pass runs here, the VU1 goes on after it
    int skinEntry = 0; // 1: the skinning pass, -1: it but left to the VU1, 0: another program
    if (startPC != 0u && startPC + 8u <= codeSize && !m_state.branchPending &&
        *reinterpret_cast<const uint32_t *>(vuCode + startPC) == 0x48007800u &&
        *reinterpret_cast<const uint32_t *>(vuCode + startPC + 4u) == 0x000002ffu)
    {
        static CodeRef s_skinBlock{kSkinPassHash, kSkinPassSize, kSkinPassSkip, {}};
        static CodeRefCache s_skinCache;
        const uint32_t start = (static_cast<uint32_t>(m_state.vi[15]) & 0xFFFFu) * 8u;
        const bool s_skinMatch = s_skinCache.lookup(s_skinBlock, memory->getVU1CodeGeneration(), start, vuCode, codeSize);
        static const bool s_skin = !(std::getenv("PS2X_RWNATIVE_SKIN") && std::atoi(std::getenv("PS2X_RWNATIVE_SKIN")) == 0);
        skinEntry = s_skinMatch ? (s_skin && (itop & 0x3FFu) != 0u ? 1 : -1) : 0;
    }
    if (skinEntry < 0)
        return false;
    if (skinEntry > 0)
    {
        const uint32_t start = (static_cast<uint32_t>(m_state.vi[15]) & 0xFFFFu) * 8u;
        const uint32_t t = top & 0x3FFu, n = itop & 0x3FFu;
        static thread_local V pos[0x400 / 4], nrm[0x400 / 4];
        const unsigned previousCsr = _mm_getcsr();
        _mm_setcsr((previousCsr & ~0x6000u) | 0x6000u | 0x8040u); // round to zero, FTZ, DAZ
        const auto xdTimeStart = std::chrono::steady_clock::now();
        // A4DSkinGenericPER's second pass too, for batches without fog or culling, continued after a setup
        static CodeRef s_genericPass2{kXdGenericPass2Hash, kXdGenericPass2Size, ~0u, {}};
        static CodeRef s_gemPass2{kXdGemPass2Hash, kXdGemPass2Size, ~0u, {}};
        static CodeRefCache s_genericCache, s_gemCache;
        const uint64_t codeGeneration = memory->getVU1CodeGeneration();
        const bool s_pass2Match = s_genericCache.lookup(s_genericPass2, codeGeneration, start + kSkinPassSize, vuCode, codeSize);
        const bool s_pass2Gem = !s_pass2Match && s_gemCache.lookup(s_gemPass2, codeGeneration, start + kSkinPassSize, vuCode, codeSize);
        static const bool s_xdPass2 = !(std::getenv("PS2X_RWNATIVE_XD2") && std::atoi(std::getenv("PS2X_RWNATIVE_XD2")) == 0);
        const uint32_t xdOut = static_cast<uint32_t>(m_state.vi[14]) & 0xFFFFu, xdOther = static_cast<uint32_t>(m_state.vi[13]) & 0xFFFFu;
        const uint32_t xdQwords = s_pass2Gem ? 8u + 6u * n : 1u + 3u * n;
        const bool xdCull = s_pass2Gem && m_state.vi[12] != 0;
        const bool pass2 = s_xdPass2 && (s_pass2Match || s_pass2Gem) && m_state.vi[11] == 0 && (m_state.vi[12] == 0 || xdCull) &&
                           xdOut + xdQwords <= dataSize / 16u;
        uint32_t xdClip = m_workingClip;
        xdCount(vuData, t, n, s_pass2Match ? 0 : s_pass2Gem ? 1 : 2,
                !s_xdPass2 || !(s_pass2Match || s_pass2Gem) ? 1 : m_state.vi[11] != 0 ? 2 : (m_state.vi[12] != 0 && !xdCull) ? 3 : xdCull ? 4 : 0);
        static thread_local uint8_t xdPacket[16u * (8u + 6u * 0x400u)];
        static thread_local float envUv[0x400][2];
        // the culling variant of A4DSkinGenericPER is not native: as a token when its extent is inside (PS2X_RWXD)
        const bool xdTokenable = pass2 || (s_xdPass2 && s_pass2Match && m_state.vi[11] == 0 && xdOut + xdQwords <= dataSize / 16u);
        if (xdTokenable && xdWanted() && m != 2)
        {
            // PS2X_RWXD=1: the batch of a guest mesh as tokens, nothing computed here
            uint32_t source = 0, bones = 0;
            const bool cullVariant = m_state.vi[12] != 0;
            XdTokenReason why = xdFind(vuData, t, n, source, bones);
            const V mats[4] = {_mm_loadu_ps(m_state.vf[28]), _mm_loadu_ps(m_state.vf[29]), _mm_loadu_ps(m_state.vf[30]),
                               _mm_loadu_ps(m_state.vf[31])};
            const uint8_t *inlineIn = nullptr;
            // PS2X_RWVU0_INLINE_ALL=1 (test): the batches of known meshes as well; 2: not those of the culling variant
            static const int s_forceMode = std::getenv("PS2X_RWVU0_INLINE_ALL") ? std::atoi(std::getenv("PS2X_RWVU0_INLINE_ALL")) : 0;
            static const bool s_forceInline = s_forceMode != 0;
            if (s_forceInline && why == XdToken && !(s_forceMode == 2 && cullVariant))
                why = XdUnknown;
            if (why == XdUnknown && xdInlineWanted() && xdInlineBones(vuData, t, n, bones) == XdToken)
            {
                inlineIn = vuData + t * 16u;
                why = cullVariant ? XdCull : XdToken; // no extent to judge: the GPU drops what the VU1 would
            }
            else if (why == XdToken && cullVariant)
            {
                const XdExtent *extent = xdExtent(source, n);
                why = extent ? xdCullTest(vuData, mats, *extent) : XdCull;
            }
            const bool cullToken = why == XdCull && xdCullTokens(s_pass2Gem);
            if (cullToken)
                why = XdToken;
            static thread_local std::vector<uint8_t> xdTok[2], xdRegs[2];
            const V vf2 = _mm_loadu_ps(m_state.vf[2]);
            if (why == XdCulled && s_pass2Gem && !(xdRegisters(vuData, xdOut, xdRegs[0]) && xdRegisters(vuData, 982u, xdRegs[1])))
                why = XdTag;
            if (why == XdToken &&
                !(s_pass2Gem ? xdRegisters(vuData, xdOut, xdRegs[0]) && xdRegisters(vuData, 982u, xdRegs[1]) &&
                                   xdToken(vuData, source, n, bones, xdOut + 3u, mats, vf2, false, xdTok[0], cullToken, inlineIn) &&
                                   xdToken(vuData, source, n, bones, 987u, mats, vf2, true, xdTok[1], cullToken, inlineIn)
                             : xdToken(vuData, source, n, bones, 1018u, mats, vf2, false, xdTok[0], cullToken, inlineIn)))
                why = XdTag;
            if (why == XdToken || why == XdCulled)
            {
                m_activeVuData = vuData;
                m_activeVuDataSize = dataSize;
                m_activeGs = &gs;
                m_activeMemory = memory;
                if (m_xgkick.active)
                    advanceXgkickTo(m_xgkick.progressCycle + (1ull << 20));
                if (m_xgkick.active)
                    why = XdKick;
            }
            xdTokenCount(why == XdToken && inlineIn ? XdInline : why == XdToken && cullToken ? XdCullToken : why, n);
            if (why == XdToken || why == XdCulled)
            {
                static const bool s_verify = std::getenv("PS2X_RWXD_VERIFY") && std::atoi(std::getenv("PS2X_RWXD_VERIFY")) != 0;
                if (s_verify && why == XdToken && (!cullVariant || s_pass2Gem))
                {
                    skinPass(vuData, t, n, pos, nrm);
                    if (s_pass2Gem)
                    {
                        uint32_t clip = m_workingClip;
                        xdGemPass2(vuData, xdOut, t, n, pos, nrm, mats, vf2, xdPacket, envUv, cullVariant, clip);
                        xdVerify(xdTok[0], xdPacket, 4u);
                        xdVerify(xdTok[1], xdPacket, 8u + 3u * n);
                    }
                    else
                    {
                        xdGenericPass2(vuData, t, n, pos, nrm, mats, vf2, xdPacket);
                        xdVerify(xdTok[0], xdPacket, 1u);
                    }
                }
                _mm_setcsr(previousCsr);
                xdSubmit(memory, s_pass2Gem, why == XdCulled, xdRegs, xdTok);
                // as after the native batch's kick
                m_cycle += 28u * n + 40u * n;
                m_state.cycles = m_cycle;
                m_state.vi[13] = static_cast<int32_t>(xdOut);
                m_state.vi[14] = static_cast<int32_t>(xdOther);
                m_state.vi[15] = static_cast<int32_t>(start / 8u);
                m_state.pc = startPC;
                m_state.ebit = false;
                m_state.haltAfterDelaySlot = false;
                m_state.branchPending = false;
                g_progStats[kSkinProgIndex].ns.fetch_add(static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - xdTimeStart).count()));
                report();
                return true;
            }
        }
        skinPass(vuData, t, n, pos, nrm);
        if (pass2)
        {
            const V mats[4] = {_mm_loadu_ps(m_state.vf[28]), _mm_loadu_ps(m_state.vf[29]), _mm_loadu_ps(m_state.vf[30]),
                               _mm_loadu_ps(m_state.vf[31])};
            // the second pass reads the skinned vertices from memory: in verify mode they are not written yet
            if (s_pass2Gem)
                xdGemPass2(vuData, xdOut, t, n, pos, nrm, mats, _mm_loadu_ps(m_state.vf[2]), xdPacket, envUv, xdCull, xdClip);
            else
                xdGenericPass2(vuData, t, n, pos, nrm, mats, _mm_loadu_ps(m_state.vf[2]), xdPacket);
        }
        g_progStats[kSkinProgIndex].ns.fetch_add(static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - xdTimeStart).count()));
        _mm_setcsr(previousCsr);
        if (m == 2)
        {
            if (pass2)
            {
                // verify: the VU1 runs the whole program; its packet (ST.w aside) and buffer swap are compared
                runVerified(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
                bool same = m_state.vi[13] == static_cast<int32_t>(xdOut) && m_state.vi[14] == static_cast<int32_t>(xdOther) &&
                            (!xdCull || m_workingClip == xdClip);
                if (xdCull && m_workingClip != xdClip && g_stats.xdMismatched.load() < 8)
                    std::fprintf(stderr, "[rwnative] XD CULL clip history vu=%06x native=%06x\n", m_workingClip, xdClip);
                // headers whole, vertices with ST.w aside (not sent)
                const uint32_t header = s_pass2Gem ? 4u : 1u;
                same = same && std::memcmp(vuData + xdOut * 16u, xdPacket, 16u * header) == 0;
                for (uint32_t k = 0; same && k < n; ++k)
                {
                    const uint8_t *a = vuData + (xdOut + header + 3u * k) * 16u, *b = xdPacket + 16u * (header + 3u * k);
                    same = std::memcmp(a, b, 12) == 0 && std::memcmp(a + 16, b + 16, 32) == 0;
                }
                if (s_pass2Gem)
                {
                    const uint32_t g = xdOut + 4u + 3u * n;
                    same = same && std::memcmp(vuData + g * 16u, xdPacket + 16u * (4u + 3u * n), 64) == 0;
                    for (uint32_t k = 0; same && k < n; ++k)
                    {
                        const uint8_t *a = vuData + (g + 4u + 3u * k) * 16u, *b = xdPacket + 16u * (8u + 3u * n + 3u * k);
                        same = std::memcmp(a, b, 12) == 0 && std::memcmp(a + 16, b + 16, 32) == 0;
                    }
                    for (uint32_t k = 0; same && k < n; ++k)
                        same = std::memcmp(vuData + ((t + 4u * k + 1u) & 0x3FFu) * 16u + 8u, envUv[k], 8) == 0;
                }
                if (!same && g_stats.xdMismatched.fetch_add(1) < 8)
                {
                    std::fprintf(stderr, "[rwnative] XD PASS2 MISMATCH %s itop=%u vi13/14=%d/%d (out %u)\n", s_pass2Gem ? "gem" : "generic", n,
                                 m_state.vi[13], m_state.vi[14], xdOut);
                    const uint32_t header = s_pass2Gem ? 4u : 1u;
                    for (uint32_t h = 0; s_pass2Gem && h < 4u; ++h)
                    {
                        const uint32_t *a = reinterpret_cast<const uint32_t *>(vuData + (xdOut + 4u + 3u * n + h) * 16u);
                        const uint32_t *b = reinterpret_cast<const uint32_t *>(xdPacket + 16u * (4u + 3u * n + h));
                        std::fprintf(stderr, "  gem header %u vu %08x %08x %08x %08x nat %08x %08x %08x %08x\n", h, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
                    }
                    for (uint32_t k = 0; k < std::min(2u, n); ++k)
                    {
                        const uint32_t *a = reinterpret_cast<const uint32_t *>(vuData + (xdOut + header + 3u * k) * 16u);
                        const uint32_t *b = reinterpret_cast<const uint32_t *>(xdPacket + 16u * (header + 3u * k));
                        std::fprintf(stderr, "  v%u vu  %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x\n", k, a[0], a[1], a[2], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]);
                        std::fprintf(stderr, "  v%u nat %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x\n", k, b[0], b[1], b[2], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11]);
                    }
                }
                g_stats.xdPass2.fetch_add(1);
                g_stats.skinned.fetch_add(1);
                g_progStats[kSkinProgIndex].drawn.fetch_add(1);
                g_progStats[kSkinProgIndex].verts.fetch_add(n);
                report();
                return true;
            }
            // verify: the VU1 runs the whole program, its skinned positions and normals are compared
            runVerified(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
            bool same = true;
            for (uint32_t k = 0; same && k < n; ++k)
                same = std::memcmp(vuData + ((t + 4u * k) & 0x3FFu) * 16u, &pos[k], 12) == 0 &&
                       std::memcmp(vuData + ((t + 4u * k + 2u) & 0x3FFu) * 16u, &nrm[k], 12) == 0;
            if (!same && g_stats.skinMismatched.fetch_add(1) < 8)
                std::fprintf(stderr, "[rwnative] SKIN MISMATCH top=%x itop=%u bones=%x\n", t, n,
                             *reinterpret_cast<const uint32_t *>(vuData + 724u * 16u + 12u));
            g_stats.skinned.fetch_add(1);
            g_progStats[kSkinProgIndex].fallback.fetch_add(1);
            report();
            return true;
        }
        for (uint32_t k = 0; k < n; ++k)
        {
            storeXyz(vuData, t + 4u * k, pos[k]);
            storeXyz(vuData, t + 4u * k + 2u, nrm[k]);
        }
        if (pass2)
        {
            // the whole batch here: packet to the buffer in vi14, buffers swapped, kicked, stopped at the end
            m_activeVuData = vuData;
            m_activeVuDataSize = dataSize;
            m_activeGs = &gs;
            m_activeMemory = memory;
            if (m_xgkick.active)
                advanceXgkickTo(m_xgkick.progressCycle + (1ull << 20));
            if (!m_xgkick.active)
            {
                std::memcpy(vuData + xdOut * 16u, xdPacket, 16u * xdQwords);
                for (uint32_t k = 0; s_pass2Gem && k < n; ++k)
                    std::memcpy(vuData + ((t + 4u * k + 1u) & 0x3FFu) * 16u + 8u, envUv[k], 8);
                m_cycle += 28u * n + 40u * n; // the batch's VU1 time
                m_state.cycles = m_cycle;
                startXgkick(xdOut);
                flushPipelines();
                m_state.vi[13] = static_cast<int32_t>(xdOut);
                m_state.vi[14] = static_cast<int32_t>(xdOther);
                if (xdCull)
                {
                    m_workingClip = xdClip;
                    m_state.clip = xdClip;
                }
                m_state.vi[15] = static_cast<int32_t>(start / 8u);
                m_state.pc = startPC; // the JR vi15 the next MSCNT resumes at
                m_state.ebit = false;
                m_state.haltAfterDelaySlot = false;
                m_state.branchPending = false;
                g_stats.xdPass2.fetch_add(1);
                g_stats.skinned.fetch_add(1);
                g_progStats[kSkinProgIndex].drawn.fetch_add(1);
                g_progStats[kSkinProgIndex].verts.fetch_add(n);
                report();
                return true;
            }
        }
        const int32_t end = static_cast<int32_t>((t + 4u * n) & 0xFFFFu);
        m_state.vi[6] = end;
        m_state.vi[10] = end;
        m_state.vi[9] = static_cast<int32_t>(n);
        m_state.pc = start + kSkinPassSize;
        m_cycle += 28u * n; // the pass's VU1 time
        m_state.cycles = m_cycle;
        g_stats.skinned.fetch_add(1);
        g_progStats[kSkinProgIndex].fallback.fetch_add(1);
        report();
        runVerified(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
        return true;
    }
    static const bool s_loose = !(std::getenv("PS2X_VU1_STRICT") && std::atoi(std::getenv("PS2X_VU1_STRICT")) != 0);
    if (!s_loose)
        return false;
    const Program *s_program = residentProgram(vuCode, codeSize, memory);
    if (!s_program)
        return false;
    const Program &prog = *s_program;
    const int progIdx = static_cast<int>(s_program - kPrograms);
    if (prog.gem)
        return runGemNative(&prog, vuCode, codeSize, vuData, dataSize, gs, memory, startPC, top, itop, maxCycles, m);
    // PS2X_RWNATIVE_UVA=0 leaves G3_UvaPER to the VU1
    static const bool s_uva = !(std::getenv("PS2X_RWNATIVE_UVA") && std::atoi(std::getenv("PS2X_RWNATIVE_UVA")) == 0);
    if (prog.uvTransform && !s_uva)
        return false;
    // PS2X_RWNATIVE_SKINUVA=0 leaves G3_SkinUvaPER to the VU1
    static const bool s_skinUva = !(std::getenv("PS2X_RWNATIVE_SKINUVA") && std::atoi(std::getenv("PS2X_RWNATIVE_SKINUVA")) == 0);
    if (prog.skin && !s_skinUva)
        return false;
    // an MSCAL 0, or an MSCNT after a batch of this program: pc at its end, vi15 = 39 for the JR to 0x138, a packet
    // buffer in vi14 (the continuation keeps the setup's registers)
    const bool continuation = startPC == prog.resumePc;
    if (startPC != 0u && !continuation)
        return false;
    uint32_t out = prog.out, other = prog.other;
    if (continuation)
    {
        if (m_state.vi[15] != 39 || m_state.branchPending)
            return false;
        out = static_cast<uint32_t>(m_state.vi[14]) & 0xFFFFu;
        other = static_cast<uint32_t>(m_state.vi[13]) & 0xFFFFu;
        if (!((out == prog.out && other == prog.other) || (out == prog.other && other == prog.out)))
            return false;
    }
    if (out + 1u + 3u * (itop & 0x3FFu) > dataSize / 16u)
        return false;

    const unsigned previousCsr = _mm_getcsr();
    _mm_setcsr((previousCsr & ~0x6000u) | 0x6000u | 0x8040u); // round to zero, FTZ, DAZ
    static thread_local uint8_t packet[16u * (1u + 3u * 0x100u)];
    static thread_local SideEffects fx;
    fx.judgements = 0;
    fx.clipHistory = 0;
    fx.storesTransformed = false;
    fx.clipPath = false;
    Reason why = ROther;
    Continuation regs;
    if (continuation)
    {
        regs.vf28 = _mm_loadu_ps(m_state.vf[28]);
        regs.vf29 = _mm_loadu_ps(m_state.vf[29]);
        regs.vf30 = _mm_loadu_ps(m_state.vf[30]);
        regs.vf31 = _mm_loadu_ps(m_state.vf[31]);
        regs.vf2 = _mm_loadu_ps(m_state.vf[2]);
    }
    // PS2X_RWNATIVE_CLIP=0 leaves the batches that need clipping to the VU1
    static const bool s_clip = !(std::getenv("PS2X_RWNATIVE_CLIP") && std::atoi(std::getenv("PS2X_RWNATIVE_CLIP")) == 0);
    static thread_local std::vector<uint8_t> clipPacket;
    // UvaPER's UV pass (0xd20): 4 vertices per iteration, so up to 3 slots after the batch are written too
    static thread_local V uvs[0x400 / 4 + 4];
    const uint32_t uvCount = prog.uvTransform ? ((itop & 0x3FFu) + 3u) & ~3u : 0u;
    for (uint32_t k = 0; k < uvCount; ++k)
    {
        const V uv = ld(vuData, ((top & 0x3FFu) + 4u * k + 1u) & 0x3FFu);
        V acc = mul(ld(vuData, 958u), _mm_set1_ps(1.0f));
        acc = madd(ld(vuData, 956u), bc(uv, 0), acc);
        uvs[k] = madd(ld(vuData, 957u), bc(uv, 1), acc);
    }
    // SkinUvaPER: its skinning pass first, into a copy of the vertices (written to memory if the batch is done here)
    static thread_local uint8_t skinned[16u * (0x400u + 4u)];
    const bool skinLit = (static_cast<uint32_t>(_mm_extract_epi32(ldi(vuData, 0x3d4), 3)) & 0xFFFFu) != 0u;
    const bool skinOk = !prog.skin || (lane(ld(vuData, 0x3fc), 3) == 0.0f && (itop & 0x3FFu) != 0u &&
                                       5u * (itop & 0x3FFu) + 5u <= 0x3c0u - (top & 0x3FFu));
    const auto progTimeStart = std::chrono::steady_clock::now();
    // PS2X_RWSKIN=2: a skinned token judged on its bounds, without the skinning pass and generic()
    static const bool s_skinBounds = std::getenv("PS2X_RWSKIN") && std::atoi(std::getenv("PS2X_RWSKIN")) >= 2 &&
                                     !(std::getenv("PS2X_RWSKIN_VERIFY") && std::atoi(std::getenv("PS2X_RWSKIN_VERIFY")) != 0);
    static thread_local std::vector<uint8_t> objPacket;
    if (prog.skin && skinOk && s_skinBounds && m != 2 && objectsWanted() && rwobj::g_meshSkin && rwobj::g_findMesh && !prog.uvTransform)
    {
        const TokenPlan plan = planSkinToken(prog, vuData, top & 0x3FFu, itop & 0x3FFu, skinLit, continuation ? &regs : nullptr, fx, objPacket);
        if (plan != TokenPlan::Run)
        {
            g_progStats[progIdx].ns.fetch_add(static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - progTimeStart).count()));
            _mm_setcsr(previousCsr);
            m_activeVuData = vuData;
            m_activeVuDataSize = dataSize;
            m_activeGs = &gs;
            m_activeMemory = memory;
            if (m_xgkick.active)
                advanceXgkickTo(m_xgkick.progressCycle + (1ull << 20));
            if (!m_xgkick.active)
            {
                m_cycle += 120u + 64u * (itop & 0x3FFu);
                m_state.cycles = m_cycle;
                if (plan == TokenPlan::Token)
                {
                    memory->submitGifPacket(GifPathId::Path1, objPacket.data(), static_cast<uint32_t>(objPacket.size()));
                    g_progStats[progIdx].drawn.fetch_add(1);
                    g_progStats[progIdx].verts.fetch_add(itop & 0x3FFu);
                    g_skinStats.boundsTokens.fetch_add(1, std::memory_order_relaxed);
                }
                else
                {
                    g_progStats[progIdx].culled.fetch_add(1);
                    g_skinStats.boundsCulled.fetch_add(1, std::memory_order_relaxed);
                }
                // as after a culled batch: nothing written to VU memory, the packet buffers stay
                applySetupState(*this, vuData, fx, false, out, other);
                if (continuation)
                    g_stats.continued.fetch_add(1);
                m_state.pc = prog.resumePc;
                m_state.ebit = false;
                m_state.haltAfterDelaySlot = false;
                m_state.branchPending = false;
                report();
                return true;
            }
            _mm_setcsr((previousCsr & ~0x6000u) | 0x6000u | 0x8040u);
        }
    }
    if (prog.skin && skinOk)
        skinGeneric(vuData, top & 0x3FFu, itop & 0x3FFu, skinLit, skinned, skinLit);
    const Outcome outcome = !skinOk ? Fallback
                          : generic(prog, vuData, top & 0x3FFu, itop & 0x3FFu, packet, fx, why, continuation ? &regs : nullptr,
                                    s_clip ? &clipPacket : nullptr, prog.uvTransform ? uvs : nullptr,
                                    prog.skin ? skinned : vuData, prog.skin ? 0u : (top & 0x3FFu));
    g_progStats[progIdx].ns.fetch_add(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - progTimeStart).count()));
    if (!skinOk)
        why = RMorph;
    // PS2X_RWCLIP=1: a clipped batch whose vertices are all inside the w planes goes as an object the GPU clips (FClip)
    static const bool s_gpuClip = std::getenv("PS2X_RWCLIP") && std::atoi(std::getenv("PS2X_RWCLIP")) != 0;
    float minW = 3.4e38f;
    for (uint32_t k = 0; outcome == Clipped && (fx.orFlags & 0x30u) && k < (itop & 0x3FFu); ++k)
        minW = std::min(minW, lane(fx.transformed[k], 3));
    const bool nearObject = outcome == Clipped && s_gpuClip && (fx.orFlags & 0x30u) && nearObjectsWanted(minW);
    const bool clipObject = outcome == Clipped && s_gpuClip && (!(fx.orFlags & 0x30u) || nearObject);
    const bool asObject = (outcome == Drawn || clipObject) && m != 2 && objectsWanted() &&
                          objectPacket(prog, vuData, top & 0x3FFu, itop & 0x3FFu, prog.skin ? skinned : vuData,
                                       prog.skin ? 0u : (top & 0x3FFu), prog.uvTransform ? uvs : nullptr, fx, objPacket, 0u,
                                       clipObject ? (nearObject ? rwobj::FClip | rwobj::FNear : rwobj::FClip) : 0u);
    checkExpected(outcome, asObject, objPacket); // PS2X_RWTOKEN_VERIFY: the batch a marker planned
    const auto skinStoresMatch = [&]()
    {
        for (uint32_t q = 0; prog.skin && q < 4u * (itop & 0x3FFu); ++q)
            // colours (qword 2) are overwritten by the lighting with lit ones, not reproduced (as for GenericPER)
            // positions (qword 0) are overwritten by the clip-test pass with transformed ones (compared on their own)
            if ((q & 3u) != 2u && (skinLit || (q & 3u) != 3u) && ((q & 3u) != 0u || !fx.storesTransformed) &&
                std::memcmp(vuData + (((top & 0x3FFu) + q) & 0x3FFu) * 16u, skinned + q * 16u, 16) != 0)
                return false;
        return true;
    };
    _mm_setcsr(previousCsr);
    // the UV pass's stores (xy of qword 1); in verify mode, compared with the VU1's instead
    const auto uvStoresMatch = [&]()
    {
        for (uint32_t k = 0; k < uvCount; ++k)
            if (std::memcmp(vuData + (((top & 0x3FFu) + 4u * k + 1u) & 0x3FFu) * 16u, &uvs[k], 8) != 0)
                return false;
        return true;
    };
    const uint32_t packetBytes = 16u * (1u + 3u * (itop & 0x3FFu));

    // PS2X_RWNATIVE_ONLY=mask (diagnosis): 1 switch-422 batches, 2 switch-608 batches, 4 culled batches, 8 clipped
    static const int s_only = std::getenv("PS2X_RWNATIVE_ONLY") ? std::atoi(std::getenv("PS2X_RWNATIVE_ONLY")) : 15;
    const uint32_t sw = *reinterpret_cast<const uint32_t *>(vuData + 0x3ff * 16) & 0xFFFFu;
    const int kind = outcome == Culled ? 4 : outcome == Clipped ? 8 : ((sw & 3u) == 0u ? 1 : 2);
    if (outcome != Fallback && !(s_only & kind))
        return false;
    if (outcome == Fallback)
    {
        g_stats.fallbackVertsBySwitch[sw & 0xFu].fetch_add(itop & 0x3FFu);
        if (why == RClip)
            g_stats.clipVerts.fetch_add(itop & 0x3FFu);
        g_stats.reasons[why].fetch_add(1);
        g_stats.fallback.fetch_add(1);
        g_progStats[progIdx].fallback.fetch_add(1);
        report();
        return false;
    }

    if (m == 2)
    {
        // verify: the VU1 runs the batch, its packet (left at 0x2fc) or its absence of kick is compared
        const uint64_t cycle0 = m_cycle;
        const uint32_t clip0 = m_workingClip;
        runVerified(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
        // startXgkick leaves sourceAddress and issueCycle set after the packet is sent
        const bool kicked = m_xgkick.sourceAddress == out * 16u && m_xgkick.issueCycle >= cycle0 && m_xgkick.issueCycle != 0u;
        if (outcome == Clipped)
        {
            // the clipper's packets and CLIP history are not reproduced: compare the registers a continuation reuses
            const bool swapped = m_state.vi[13] == static_cast<int32_t>(out) && m_state.vi[14] == static_cast<int32_t>(other);
            const bool kept = m_state.vi[13] == static_cast<int32_t>(other) && m_state.vi[14] == static_cast<int32_t>(out);
            if (swapped)
                g_stats.clipSwapped.fetch_add(1);
            const bool fxSame = (swapped || kept) && uvStoresMatch() && skinStoresMatch() && std::memcmp(m_state.vf[28], &fx.vf28, 16) == 0 &&
                                std::memcmp(m_state.vf[29], &fx.vf29, 16) == 0 && std::memcmp(m_state.vf[30], &fx.vf30, 16) == 0 &&
                                std::memcmp(m_state.vf[31], &fx.vf31, 16) == 0 && std::memcmp(m_state.vf[2], &fx.vf2, 12) == 0 &&
                                m_state.vi[12] == static_cast<int32_t>(fx.variant) && m_state.vi[15] == 39 &&
                                *reinterpret_cast<const uint32_t *>(vuData + 0x3ff * 16 + 4) == fx.variant;
            if (!fxSame && g_stats.clipFxMismatched.fetch_add(1) < 8)
                std::fprintf(stderr, "[rwnative] CLIPPED SIDE EFFECTS vi12..15=%d %d %d %d (out %u other %u) pc=%x\n", m_state.vi[12],
                             m_state.vi[13], m_state.vi[14], m_state.vi[15], out, other, m_state.pc);
            g_stats.clipped.fetch_add(1);
            g_stats.verified.fetch_add(1);
            g_progStats[progIdx].clipped.fetch_add(1);
            g_progStats[progIdx].verts.fetch_add(itop & 0x3FFu);
            if (continuation)
                g_stats.continued.fetch_add(1);
            report();
            return true;
        }
        {
            const uint32_t shift = std::min(fx.judgements, 4u) * 6u;
            const uint32_t expected = fx.judgements == 0u ? clip0 : ((shift >= 24u ? 0u : (clip0 << shift)) | fx.clipHistory) & 0xFFFFFFu;
            bool fxSame = (fx.clipPath || expected == m_workingClip) && uvStoresMatch() && skinStoresMatch();
            for (uint32_t k = 0; fxSame && fx.storesTransformed && k < (itop & 0x3FFu); ++k)
                fxSame = std::memcmp(vuData + ((top & 0x3FFu) + 4u * k) * 16u, &fx.transformed[k], 16) == 0;
            const bool drawnVu = kicked;
            fxSame = fxSame && std::memcmp(m_state.vf[28], &fx.vf28, 16) == 0 && std::memcmp(m_state.vf[29], &fx.vf29, 16) == 0 &&
                     std::memcmp(m_state.vf[30], &fx.vf30, 16) == 0 && std::memcmp(m_state.vf[31], &fx.vf31, 16) == 0 &&
                     std::memcmp(m_state.vf[2], &fx.vf2, 12) == 0 && m_state.vi[12] == static_cast<int32_t>(fx.variant) &&
                     m_state.vi[13] == static_cast<int32_t>(drawnVu ? out : other) &&
                     m_state.vi[14] == static_cast<int32_t>(drawnVu ? other : out) && m_state.vi[15] == 39 &&
                     *reinterpret_cast<const uint32_t *>(vuData + 0x3ff * 16 + 4) == fx.variant;
            if (!fxSame && g_stats.mismatched.fetch_add(1) < 8)
            {
                std::fprintf(stderr, "[rwnative] SIDE-EFFECT MISMATCH clip vu=%06x native=%06x (before %06x, %u judgements) vi12..15=%d %d %d %d q3ff.y=%u\n",
                             m_workingClip, expected, clip0, fx.judgements, m_state.vi[12], m_state.vi[13], m_state.vi[14], m_state.vi[15],
                             *reinterpret_cast<const uint32_t *>(vuData + 0x3ff * 16 + 4));
                for (int r : {2, 28, 29, 30, 31})
                    std::fprintf(stderr, "  vf%d vu %g %g %g %g\n", r, m_state.vf[r][0], m_state.vf[r][1], m_state.vf[r][2], m_state.vf[r][3]);
                std::fprintf(stderr, "  native vf28 %g %g %g %g vf31 %g %g %g %g\n", lane(fx.vf28, 0), lane(fx.vf28, 1), lane(fx.vf28, 2), lane(fx.vf28, 3),
                             lane(fx.vf31, 0), lane(fx.vf31, 1), lane(fx.vf31, 2), lane(fx.vf31, 3));
            }
        }
        bool same = outcome == Culled ? !kicked : kicked;
        if (same && outcome == Drawn)
        {
            const uint8_t *vu = vuData + out * 16u;
            same = std::memcmp(vu, packet, 16) == 0;
            for (uint32_t k = 0; same && k < (itop & 0x3FFu); ++k)
            {
                const uint8_t *a = vu + 16u + 48u * k, *b = packet + 16u + 48u * k;
                same = std::memcmp(a, b, 12) == 0 && std::memcmp(a + 16, b + 16, 32) == 0; // ST.w is not sent
            }
        }
        g_stats.verified.fetch_add(1);
        g_stats.vuCycles.fetch_add(m_cycle - cycle0);
        g_stats.vuVerts.fetch_add(itop & 0x3FFu);
        if (!same)
        {
            const uint64_t bad = g_stats.mismatched.fetch_add(1);
            if (bad < 8)
            {
                std::fprintf(stderr, "[rwnative] MISMATCH outcome=%s kicked=%d itop=%u sw=%x\n", outcome == Culled ? "culled" : "drawn",
                             kicked ? 1 : 0, itop & 0x3FFu, *reinterpret_cast<const uint32_t *>(vuData + 0x3ff * 16));
                if (outcome == Drawn && kicked)
                    for (uint32_t k = 0; k < std::min(4u, itop & 0x3FFu); ++k)
                    {
                        const uint32_t *a = reinterpret_cast<const uint32_t *>(vuData + out * 16u + 16u + 48u * k);
                        const uint32_t *b = reinterpret_cast<const uint32_t *>(packet + 16u + 48u * k);
                        std::fprintf(stderr, "  v%u vu  %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x\n", k, a[0], a[1], a[2], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]);
                        std::fprintf(stderr, "  v%u nat %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x\n", k, b[0], b[1], b[2], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11]);
                    }
            }
        }
        (outcome == Culled ? g_stats.culled : g_stats.drawn).fetch_add(1);
        (outcome == Culled ? g_progStats[progIdx].culled : g_progStats[progIdx].drawn).fetch_add(1);
        if (outcome == Drawn)
            g_progStats[progIdx].verts.fetch_add(itop & 0x3FFu);
        if (continuation)
            g_stats.continued.fetch_add(1);
        report();
        return true;
    }

    // native: finish the previous program's packet first, as the VU1 would at the start of this one
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;
    if (m_xgkick.active)
    {
        advanceXgkickTo(m_xgkick.progressCycle + (1ull << 20));
        if (m_xgkick.active)
        {
            g_stats.reasons[RKick].fetch_add(1);
            g_stats.fallback.fetch_add(1);
            g_progStats[progIdx].fallback.fetch_add(1);
            return false;
        }
    }
    for (uint32_t k = 0; k < uvCount; ++k)
        std::memcpy(vuData + (((top & 0x3FFu) + 4u * k + 1u) & 0x3FFu) * 16u, &uvs[k], 8);
    for (uint32_t q = 0; prog.skin && q < 4u * (itop & 0x3FFu); ++q)
        std::memcpy(vuData + (((top & 0x3FFu) + q) & 0x3FFu) * 16u, skinned + q * 16u, 16);
    // cost of the batch on the VU1, so that PATH1 and the VIF see similar timings (calibrated in verify mode)
    m_cycle += 120u + 64u * (itop & 0x3FFu);
    m_state.cycles = m_cycle;
    if (fx.judgements != 0u)
    {
        // the clip flag history the VU1 would leave (the next program's FCGET may read it), and the clip-test pass's
        // stores: transformed positions over the input and the tag's YZW in both output buffers
        const uint32_t shift = std::min(fx.judgements, 4u) * 6u;
        m_workingClip = ((shift >= 24u ? 0u : (m_workingClip << shift)) | fx.clipHistory) & 0xFFFFFFu;
        m_state.clip = m_workingClip;
        for (uint32_t k = 0; k < (itop & 0x3FFu); ++k)
            _mm_storeu_ps(reinterpret_cast<float *>(vuData + ((top & 0x3FFu) + 4u * k) * 16u), fx.transformed[k]);
        for (uint32_t buffer : {prog.other, prog.out})
            std::memcpy(vuData + buffer * 16u + 4u, vuData + 0x3fa * 16u + 4u, 12u);
    }
    if (outcome == Drawn)
    {
        if (asObject)
            memory->submitGifPacket(GifPathId::Path1, objPacket.data(), static_cast<uint32_t>(objPacket.size()));
        else
        {
            std::memcpy(vuData + out * 16u, packet, packetBytes);
            startXgkick(out);
            flushPipelines(); // as at the end of a VU1 program: PATH1 sends the whole packet before the VU1 is idle
        }
        g_stats.drawn.fetch_add(1);
        g_progStats[progIdx].drawn.fetch_add(1);
        g_progStats[progIdx].verts.fetch_add(itop & 0x3FFu);
    }
    else if (outcome == Clipped)
    {
        // straight to PATH1 (the clipped packet may not fit the VU1 buffer), as the end of an XGKICK would
        if (asObject)
            memory->submitGifPacket(GifPathId::Path1, objPacket.data(), static_cast<uint32_t>(objPacket.size()));
        else
            memory->submitGifPacket(GifPathId::Path1, clipPacket.data(), static_cast<uint32_t>(clipPacket.size()));
        g_stats.clipped.fetch_add(1);
        g_progStats[progIdx].clipped.fetch_add(1);
        g_progStats[progIdx].verts.fetch_add(itop & 0x3FFu);
    }
    else
    {
        g_stats.culled.fetch_add(1);
        g_progStats[progIdx].culled.fetch_add(1);
    }
    applySetupState(*this, vuData, fx, outcome != Culled, out, other);
    if (continuation)
        g_stats.continued.fetch_add(1);
    m_state.pc = prog.resumePc;
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.branchPending = false;
    report();
    return true;
}

// G3_GemGenericPER: GenericPER's batch (same lighting, projection, clip test and fog: its base pass packet is
// GenericPER's) plus an environment map pass, with three packet buffers (vi12, vi13, vi14 = A, B, C; 448 and 617/786
// or 563/678 after a setup). Each part of the batch (the whole batch, or for 646 two parts of 28 and itop - 26
// vertices) writes the base pass to C and the environment map positions to A, then kicks the fixed packet at 959, C,
// the fixed packet at 956 and A (environment map: ST = ((N.(q963..965) - q966) * -q966.zw * q, q), colour =
// min(colour * q965.w, 255)), the buffers turning by two (A, B, C -> C, A, B). Batches that need clipping, variant
// 970 and the others run on the VU1.
bool VU1Interpreter::runGemNative(const void *program, uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData,
                                  uint32_t dataSize, GS &gs, PS2Memory *memory, uint32_t startPC, uint32_t top,
                                  uint32_t itop, uint32_t maxCycles, int m)
{
    const Program &prog = *static_cast<const Program *>(program);
    const int progIdx = static_cast<int>(&prog - kPrograms);
    static const bool s_gem = !(std::getenv("PS2X_RWNATIVE_GEM") && std::atoi(std::getenv("PS2X_RWNATIVE_GEM")) == 0);
    if (!s_gem)
        return false;
    const bool continuation = startPC == prog.resumePc;
    if (startPC != 0u && !continuation)
        return false;
    if (continuation && (m_state.vi[15] != 40 || m_state.branchPending))
        return false;
    const uint32_t t = top & 0x3FFu, n = itop & 0x3FFu;
    if (n == 0u || t + 4u * n > 0x3c3u)
        return false;
    // G3_SkinGemGenericPER: its skinning pass first, into a copy of the vertices (5 qwords each, below buffer A)
    const uint32_t bufferA = prog.skin ? 360u : 448u;
    if (prog.skin && (lane(ld(vuData, 0x3fc), 3) != 0.0f || t + 5u * n + 5u > bufferA))
        return false;
    static thread_local uint8_t skinned[16u * (0x400u + 4u)];

    const unsigned previousCsr = _mm_getcsr();
    _mm_setcsr((previousCsr & ~0x6000u) | 0x6000u | 0x8040u);
    if (prog.skin)
        skinGeneric(vuData, t, n, true, skinned,
                    (static_cast<uint32_t>(_mm_extract_epi32(ldi(vuData, 0x3d4), 3)) & 0xFFFFu) != 0u);
    static thread_local uint8_t packet[16u * (1u + 3u * 0x100u)];
    static thread_local SideEffects fx;
    static thread_local V col[0x400 / 4];
    fx.judgements = 0;
    fx.clipHistory = 0;
    fx.storesTransformed = false;
    fx.clipPath = false;
    Reason why = ROther;
    Continuation regs;
    if (continuation)
    {
        regs.vf28 = _mm_loadu_ps(m_state.vf[28]);
        regs.vf29 = _mm_loadu_ps(m_state.vf[29]);
        regs.vf30 = _mm_loadu_ps(m_state.vf[30]);
        regs.vf31 = _mm_loadu_ps(m_state.vf[31]);
        regs.vf2 = _mm_loadu_ps(m_state.vf[2]);
    }
    const auto progTimeStart = std::chrono::steady_clock::now();
    const Outcome outcome = generic(prog, vuData, t, n, packet, fx, why, continuation ? &regs : nullptr, nullptr, nullptr,
                                    prog.skin ? skinned : vuData, prog.skin ? 0u : t, col);
    g_progStats[progIdx].ns.fetch_add(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - progTimeStart).count()));
    // PS2X_RWSKINGEM=2 with PS2X_RWCLIP=1 (voie V20): a SkinGem batch that needs clipping as objects the GPU clips (FClip;
    // FNear when it crosses a w plane and the vertex stage can cut it; the VU1 leaves the same buffers as unclipped).
    // Not exact: GemGenericPER's clipper draws otherwise (the same for GemGenericPER: 100 px > 8 on q2rw), so level 1
    // leaves these batches to the VU1
    static const bool s_gpuClip = std::getenv("PS2X_RWCLIP") && std::atoi(std::getenv("PS2X_RWCLIP")) != 0;
    uint16_t clipObject = 0u;
    if (outcome == Fallback && why == RClip && s_gpuClip && m != 2 && prog.skin && skinGemClipWanted() && fx.judgements == n + 1u)
    {
        float minW = 3.4e38f;
        for (uint32_t k = 0; (fx.orFlags & 0x30u) && k < n; ++k)
            minW = std::min(minW, lane(fx.transformed[k], 3));
        clipObject = !(fx.orFlags & 0x30u)   ? static_cast<uint16_t>(rwobj::FClip)
                     : nearObjectsWanted(minW) ? static_cast<uint16_t>(rwobj::FClip | rwobj::FNear)
                                               : 0u;
    }
    if (outcome == Fallback && !clipObject)
    {
        _mm_setcsr(previousCsr);
        g_stats.gemFallback.fetch_add(1);
        g_stats.reasons[why].fetch_add(1);
        g_progStats[progIdx].fallback.fetch_add(1);
        return false;
    }
    const bool is646 = fx.variant == 646u + static_cast<uint32_t>(prog.variantBase);
    // the three buffers
    uint32_t A, B, C;
    if (continuation)
    {
        A = static_cast<uint32_t>(m_state.vi[12]) & 0xFFFFu;
        B = static_cast<uint32_t>(m_state.vi[13]) & 0xFFFFu;
        C = static_cast<uint32_t>(m_state.vi[14]) & 0xFFFFu;
    }
    else
    {
        A = bufferA;
        B = prog.skin ? (is646 ? 436u : 473u) : is646 ? 563u : 617u;
        C = prog.skin ? (is646 ? 512u : 586u) : is646 ? 678u : 786u;
    }
    // the parts and their packets
    struct Part
    {
        uint32_t first, count, base, env;
    };
    Part parts[2];
    int partCount = 0;
    if (outcome == Drawn || clipObject)
    {
        // 646's parts: 28 vertices, the second from 26 (G3_SkinGemGenericPER's 722: 18, from 16)
        const uint32_t partMax = prog.skin ? 18u : 28u;
        if (is646 && n > partMax)
        {
            parts[0] = {0u, partMax, 0u, 0u};
            parts[1] = {partMax - 2u, n - (partMax - 2u), 0u, 0u};
            partCount = 2;
        }
        else
        {
            parts[0] = {0u, n, 0u, 0u};
            partCount = 1;
        }
    }
    static thread_local uint8_t basePackets[2][16u * (1u + 3u * 0x100u)], envPackets[2][16u * (1u + 3u * 0x100u)];
    uint32_t a = A, b = B, c = C;
    bool fits = true;
    for (int p = 0; p < partCount; ++p)
    {
        Part &part = parts[p];
        part.base = c;
        part.env = a;
        if (c + 1u + 3u * part.count > 1024u || a + 1u + 3u * part.count > 1024u)
            fits = false;
        // base pass: GenericPER's vertices of the part, its tag with NLOOP = count
        uint8_t *bp = basePackets[p], *ep = envPackets[p];
        std::memcpy(bp, packet, 16);
        const uint32_t tagX = 0x8000u | part.count;
        std::memcpy(bp, &tagX, 4);
        std::memcpy(bp + 16, packet + 16u * (1u + 3u * part.first), 48u * part.count);
        std::memcpy(ep, vuData + 962u * 16u, 16);
        std::memcpy(ep, &tagX, 4);
        const V one = _mm_set1_ps(1.0f), zero = _mm_setzero_ps();
        const V q963 = ld(vuData, 963u), q964 = ld(vuData, 964u), q965 = ld(vuData, 965u), q966 = ld(vuData, 966u);
        const V vf24 = _mm_setr_ps(lane(sub(zero, bc(q966, 2)), 0), lane(sub(zero, bc(q966, 3)), 0), 0.0f, 0.0f);
        for (uint32_t j = 0; j < part.count; ++j)
        {
            const uint32_t g = part.first + j;
            const V nrm = prog.skin ? ld(skinned, 4u * g + 3u) : mul(itof0(ldi(vuData, (t + 4u * g + 3u) & 0x3FFu)), _mm_set1_ps(0.0078125f));
            V acc = mul(q963, bc(nrm, 0));
            acc = madd(q964, bc(nrm, 1), acc);
            acc = madd(q965, bc(nrm, 2), acc);
            const uint8_t *bv = bp + 16u * (1u + 3u * j);
            V st = _mm_loadu_ps(reinterpret_cast<const float *>(bv));
            const V reflected = msub(q966, one, acc);
            st = _mm_blend_ps(st, reflected, 0x3);
            const V scale = mul(vf24, bc(st, 2));
            st = _mm_blend_ps(st, mul(st, scale), 0x3);
            V colour = mul(col[g], bc(q965, 3));
            colour = _mm_blend_ps(col[g], vmin(colour, _mm_set1_ps(255.0f)), 0x7);
            float cc[4];
            _mm_storeu_ps(cc, colour);
            const int32_t rgba[4] = {ftoi(cc[0], 1.0), ftoi(cc[1], 1.0), ftoi(cc[2], 1.0), ftoi(cc[3], 1.0)};
            uint8_t *ev = ep + 16u * (1u + 3u * j);
            st4(ev, st);
            std::memcpy(ev + 16, rgba, 16);
            std::memcpy(ev + 32, bv + 32, 16);
        }
        // the buffers turn by two
        const uint32_t na = c, nb = a, nc = b;
        a = na;
        b = nb;
        c = nc;
    }
    _mm_setcsr(previousCsr);
    const uint32_t fixed959 = gifPacketQwords(vuData, 959u), fixed956 = gifPacketQwords(vuData, 956u);
    if (!fits || (partCount && (fixed959 == 0u || fixed956 == 0u)))
    {
        g_stats.gemFallback.fetch_add(1);
        g_progStats[progIdx].fallback.fetch_add(1);
        return false;
    }

    if (m == 2)
    {
        // verify: the VU1 runs the batch; the GIF stream it kicks (ST.w aside) and the buffers it leaves are compared
        std::vector<uint8_t> captured;
        std::vector<uint8_t> *previous = m_gifCapture;
        const bool tool = previous != nullptr;
        if (!tool)
            m_gifCapture = &captured;
        const uint32_t clip0 = m_workingClip;
        runVerified(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
        if (!tool)
            m_gifCapture = nullptr;
        std::vector<uint8_t> expected;
        std::vector<uint8_t> ignore;
        const auto append = [&](const uint8_t *data, uint32_t qwords, bool vertices)
        {
            const size_t at = expected.size();
            expected.insert(expected.end(), data, data + 16u * qwords);
            ignore.resize(expected.size(), 0u);
            for (uint32_t v = 0; vertices && 1u + 3u * v < qwords; ++v)
                std::memset(&ignore[at + 16u * (1u + 3u * v) + 12u], 1, 4); // ST.w
        };
        // the fixed packets as the VU1 left them (they do not change)
        for (int p = 0; p < partCount; ++p)
        {
            append(vuData + 959u * 16u, fixed959, false);
            append(basePackets[p], 1u + 3u * parts[p].count, true);
            append(vuData + 956u * 16u, fixed956, false);
            append(envPackets[p], 1u + 3u * parts[p].count, true);
        }
        bool same = tool || captured.size() == expected.size();
        for (size_t i = 0; same && !tool && i < expected.size(); ++i)
            same = ignore[i] || captured[i] == expected[i];
        same = same && (m_state.vi[12] & 0xFFFF) == static_cast<int32_t>(a) && (m_state.vi[13] & 0xFFFF) == static_cast<int32_t>(b) &&
               (m_state.vi[14] & 0xFFFF) == static_cast<int32_t>(c) && m_state.vi[15] == 40;
        if (fx.judgements != 0u)
        {
            const uint32_t shift = std::min(fx.judgements, 4u) * 6u;
            const uint32_t clipExpected = ((shift >= 24u ? 0u : (clip0 << shift)) | fx.clipHistory) & 0xFFFFFFu;
            same = same && clipExpected == m_workingClip;
            for (uint32_t k = 0; same && k < n; ++k)
                same = std::memcmp(vuData + ((t + 4u * k) & 0x3FFu) * 16u, &fx.transformed[k], 16) == 0;
        }
        if (!same && g_stats.gemMismatched.fetch_add(1) < 8)
        {
            std::fprintf(stderr, "[rwnative] GEM MISMATCH %s variant=%u itop=%u parts=%d bytes vu=%zu native=%zu vi12..15=%d %d %d %d (expected %u %u %u)\n",
                         outcome == Culled ? "culled" : "drawn", fx.variant, n, partCount, captured.size(), expected.size(),
                         m_state.vi[12], m_state.vi[13], m_state.vi[14], m_state.vi[15], a, b, c);
            for (size_t i = 0; i < std::min(captured.size(), expected.size()); i += 16)
                if (std::memcmp(&captured[i], &expected[i], 16) != 0)
                {
                    const uint32_t *x = reinterpret_cast<const uint32_t *>(&captured[i]), *y = reinterpret_cast<const uint32_t *>(&expected[i]);
                    std::fprintf(stderr, "  at qword %zu vu %08x %08x %08x %08x native %08x %08x %08x %08x\n", i / 16, x[0], x[1], x[2], x[3], y[0], y[1], y[2], y[3]);
                    break;
                }
        }
        g_stats.gemVerified.fetch_add(1);
        report();
        return true;
    }

    // native: finish the previous program's packet first
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;
    if (m_xgkick.active)
    {
        advanceXgkickTo(m_xgkick.progressCycle + (1ull << 20));
        if (m_xgkick.active)
            return false;
    }
    // PS2X_RWGEM=1 (with PS2X_RWOBJ): the two passes as objects, from the input (before the transformed positions)
    static thread_local std::vector<uint8_t> baseObject, envObj;
    const unsigned objectCsr = _mm_getcsr();
    _mm_setcsr((objectCsr & ~0x6000u) | 0x6000u | 0x8040u);
    const bool asObjects = partCount && gemObjectsWanted() && objectsWanted() && gifPacketQwords(vuData, 959u) && gifPacketQwords(vuData, 956u) &&
                           objectPacket(prog, vuData, t, n, prog.skin ? skinned : vuData, prog.skin ? 0u : t, nullptr, fx, baseObject, 0u, clipObject) &&
                           envObject(vuData, baseObject, envObj, prog.skin ? 18u : 28u, prog.skin);
    _mm_setcsr(objectCsr);
    if (clipObject && !asObjects)
    {
        g_stats.gemFallback.fetch_add(1);
        g_progStats[progIdx].fallback.fetch_add(1);
        return false;
    }
    if (clipObject)
        g_progStats[progIdx].clipped.fetch_add(1);
    m_cycle += 120u + 96u * n;
    m_state.cycles = m_cycle;
    for (uint32_t q = 0; prog.skin && q < 4u * n; ++q)
        std::memcpy(vuData + ((t + q) & 0x3FFu) * 16u, skinned + q * 16u, 16);
    if (fx.judgements != 0u)
    {
        const uint32_t shift = std::min(fx.judgements, 4u) * 6u;
        m_workingClip = ((shift >= 24u ? 0u : (m_workingClip << shift)) | fx.clipHistory) & 0xFFFFFFu;
        m_state.clip = m_workingClip;
        for (uint32_t k = 0; k < n; ++k)
            _mm_storeu_ps(reinterpret_cast<float *>(vuData + ((t + 4u * k) & 0x3FFu) * 16u), fx.transformed[k]);
    }
    if (asObjects)
        submitGem(memory, vuData, baseObject, envObj);
    for (int p = 0; p < partCount && !asObjects; ++p)
    {
        std::memcpy(vuData + parts[p].base * 16u, basePackets[p], 16u * (1u + 3u * parts[p].count));
        std::memcpy(vuData + parts[p].env * 16u, envPackets[p], 16u * (1u + 3u * parts[p].count));
        for (uint32_t q : {959u, parts[p].base, 956u, parts[p].env})
        {
            startXgkick(q);
            flushPipelines();
        }
    }
    // the registers a continuation reuses
    _mm_storeu_ps(m_state.vf[28], fx.vf28);
    _mm_storeu_ps(m_state.vf[29], fx.vf29);
    _mm_storeu_ps(m_state.vf[30], fx.vf30);
    _mm_storeu_ps(m_state.vf[31], fx.vf31);
    _mm_storeu_ps(m_state.vf[2], fx.vf2);
    std::memcpy(vuData + 0x3ff * 16 + 4, &fx.variant, 4);
    m_state.vi[12] = static_cast<int32_t>(a);
    m_state.vi[13] = static_cast<int32_t>(b);
    m_state.vi[14] = static_cast<int32_t>(c);
    m_state.vi[15] = 40;
    m_state.pc = prog.resumePc;
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.branchPending = false;
    (outcome == Culled ? g_stats.gemCulled : g_stats.gemDrawn).fetch_add(1);
    (outcome == Culled ? g_progStats[progIdx].culled : g_progStats[progIdx].drawn).fetch_add(1);
    if (outcome == Drawn)
        g_progStats[progIdx].verts.fetch_add(n);
    report();
    return true;
}

// where the VU1 had stopped before the last MSCAL (ps2_vu1_core.cpp's execute): a G3xd marker resumes there
thread_local uint32_t g_rwNativeStopPc = 0;

// [rwnative] left on the VuWorker (voie V16): the programs the VU1 still runs (interpreter or JIT) after
// runRwNative declined them, by entry (start address, MSCNT continuation, FNV-1a of the 64 bytes of code there):
// runs, vertices (ITOP) and time. ps2_vu1_core.cpp calls it after each VU1 run; printed with the other counts.
void rwNativeLeftOnVu(const uint8_t *vuCode, uint32_t codeSize, uint32_t startPC, bool continuation, uint32_t itop, uint64_t ns)
{
    struct Entry
    {
        uint32_t pc = 0;
        bool continuation = false;
        uint64_t hash = 0, runs = 0, verts = 0, ns = 0;
    };
    static thread_local std::unordered_map<uint64_t, Entry> s_entries;
    static thread_local auto s_last = std::chrono::steady_clock::now();
    uint64_t hash = 0xCBF29CE484222325ull;
    for (uint32_t i = 0; i < 64u && startPC + i < codeSize; ++i)
        hash = (hash ^ vuCode[startPC + i]) * 0x100000001B3ull;
    Entry &e = s_entries[hash ^ (static_cast<uint64_t>(startPC) << 1) ^ (continuation ? 1u : 0u)];
    // PS2X_RWLEFT_DUMP=1: the microcode of each new entry to rwleft_<pc>_<hash>.bin (tools/rwnative/rwident.py names it)
    static const bool s_dump = std::getenv("PS2X_RWLEFT_DUMP") && std::atoi(std::getenv("PS2X_RWLEFT_DUMP")) != 0;
    if (s_dump && e.runs == 0u)
    {
        char name[64];
        std::snprintf(name, sizeof(name), "rwleft_%s%04x_%04llx.bin", continuation ? "c" : "", startPC,
                      static_cast<unsigned long long>(hash & 0xFFFFu));
        if (FILE *f = std::fopen(name, "wb"))
        {
            std::fwrite(vuCode, 1, codeSize, f);
            std::fclose(f);
        }
    }
    e.pc = startPC, e.continuation = continuation, e.hash = hash;
    ++e.runs, e.verts += itop & 0x3FFu, e.ns += ns;
    static const int s_every = std::getenv("PS2X_RWNATIVE_REPORT") ? std::atoi(std::getenv("PS2X_RWNATIVE_REPORT")) : 10;
    const auto now = std::chrono::steady_clock::now();
    if (now - s_last < std::chrono::seconds(s_every))
        return;
    s_last = now;
    std::vector<const Entry *> top;
    uint64_t runs = 0, verts = 0, total = 0;
    for (const auto &[key, x] : s_entries)
        top.push_back(&x), runs += x.runs, verts += x.verts, total += x.ns;
    std::sort(top.begin(), top.end(), [](const Entry *a, const Entry *b) { return a->ns > b->ns; });
    char line[1024];
    int n = 0;
    for (size_t i = 0; i < top.size() && i < 12u; ++i)
        n += std::snprintf(line + n, sizeof(line) - n, " %s%04x/%04llx:%llu/%llu/%llums", top[i]->continuation ? "+" : "", top[i]->pc,
                           static_cast<unsigned long long>(top[i]->hash & 0xFFFFu), static_cast<unsigned long long>(top[i]->runs),
                           static_cast<unsigned long long>(top[i]->verts), static_cast<unsigned long long>(top[i]->ns / 1000000ull));
    std::fprintf(stderr, "[rwnative] left on the VuWorker: %llu runs, %llu vertices, %llu ms; by entry (+: MSCNT, pc/hash:runs/vertices/ms):%s\n",
                 static_cast<unsigned long long>(runs), static_cast<unsigned long long>(verts),
                 static_cast<unsigned long long>(total / 1000000ull), line);
}
