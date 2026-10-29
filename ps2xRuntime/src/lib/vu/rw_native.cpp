// buzz-native: native version of RenderWare's G3_GenericPER VU1 micro-program (sky2 PDS pipeline, the most used one
// in Buzz). Each batch is an MSCAL 0 of that program: it lights the vertices uploaded at TOP, transforms them, writes a
// GIF packet at 0x2fc and XGKICKs it, then stops (E bit at 0x2a98). The native version reproduces, operation by
// operation and with the loose VU arithmetic (round to zero, DAZ/FTZ, fused MADD, clamped operands), the paths whose
// output it can match exactly:
//   - lighting: no light, or a list of ambient (2), directional (1) and point (128) lights; no morphing (q3fc.w == 0)
//   - transform: switch 422 (no clipping, no fog), switches 608 and 987 when every vertex is inside the guard band
//     (fog) or when the whole batch is culled (their clipping paths differ and stay on the VU1)
// Everything else runs on the VU1. Reference model and microcode walk-through: tools/rwnative/generic_ref.py.
// PS2X_RWNATIVE=1 enables it, 2 also runs the VU1 and compares every packet (counts printed every 10 s).
#pragma GCC optimize("fp-contract=off")
#include "runtime/ps2_vu1.h"
#include "runtime/ps2_memory.h"
#include "runtime/gs/gs_frontend.h"

#include <immintrin.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace
{
    // FNV-1a of the code the program runs (0..0x2b00) in the G3_GenericPER image Buzz uploads
    constexpr uint64_t kGenericPerHash = 0xa5c4a0d6584f1c03ull;
    constexpr uint32_t kGenericPerSpan = 0x2b00u;
    constexpr uint32_t kOutBuffer = 764u; // vi14: qword of the packet the program kicks

    int mode()
    {
        static const int s_mode = std::getenv("PS2X_RWNATIVE") ? std::atoi(std::getenv("PS2X_RWNATIVE")) : 0;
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
        std::atomic<uint64_t> reasons[8]{};
        std::atomic<uint64_t> fallbackVertsBySwitch[16]{}; // vertices of the batches left to the VU1, by switch & 0xF
        std::atomic<uint64_t> clipVerts{0};
    };
    Stats g_stats;
    const char *kReasonNames[8] = {"morph", "switch", "light", "clip", "bounds", "kick", "nonfinite", "other"};
    enum Reason { RMorph, RSwitch, RLight, RClip, RBounds, RKick, RNonFinite, ROther };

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
        std::fprintf(stderr, "[rwnative] drawn=%llu culled=%llu fallback=%llu (%s ) verified=%llu mismatched=%llu vu-cycles/vertex=%.1f\n",
                     static_cast<unsigned long long>(g_stats.drawn.load()), static_cast<unsigned long long>(g_stats.culled.load()),
                     static_cast<unsigned long long>(g_stats.fallback.load()), reasons,
                     static_cast<unsigned long long>(g_stats.verified.load()), static_cast<unsigned long long>(g_stats.mismatched.load()),
                     verts ? static_cast<double>(g_stats.vuCycles.load()) / verts : 0.0);
    }

    enum Outcome { Fallback, Culled, Drawn };

    // Runs the batch; on Drawn, writes the packet (1 + 3 * itop qwords) to packet.
    struct SideEffects
    {
        uint32_t clipHistory = 0;   // CLIP judgements of the clip-test pass, newest in the low 6 bits
        uint32_t judgements = 0;    // how many (0: no CLIP ran)
        V transformed[0x400 / 4];   // what the clip-test pass stores over each vertex position
        bool storesTransformed = false;
        V vf28, vf29, vf30, vf31, vf2; // setup registers an MSCNT continuation (0x138) reuses
        uint32_t variant = 0;          // vi12, also stored to q3ff.y by the setup
    };

    Outcome generic(const uint8_t *d, uint32_t top, uint32_t itop, uint8_t *packet, SideEffects &fx, Reason &why)
    {
        const uint32_t sw = static_cast<uint32_t>(_mm_cvtsi128_si32(ldi(d, 0x3ff))) & 0xFFFFu;
        if (itop == 0u || top + 4u * itop > 0x3c3u)
        {
            why = RBounds;
            return Fallback;
        }
        int variant;
        if ((sw & 3u) == 0u)
            variant = 422;
        else if ((sw & 0xEu) == 0xAu)
            variant = 608;
        else if ((sw & 0xEu) == 0xEu)
            variant = 987; // same clip test and unclipped loop as 608 (its UV load keeps W, which GIF ST ignores)
        else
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
            pos[k] = ld(d, top + 4u * k);

        // ---- lighting (0x190..0x0d20)
        const V scale = ld(d, 0x3fb);
        const uint32_t firstType = static_cast<uint32_t>(_mm_extract_epi32(ldi(d, 0x3d4), 3)) & 0xFFFFu;
        if (firstType == 0u)
        {
            for (uint32_t k = 0; k < itop; ++k)
                col[k] = mul(itof0(ldi(d, top + 4u * k + 2u)), scale);
        }
        else
        {
            const V inv128 = _mm_set1_ps(0.0078125f);
            for (uint32_t k = 0; k < itop; ++k)
            {
                col[k] = itof0(ldi(d, top + 4u * k + 2u));
                nrm[k] = mul(itof0(ldi(d, top + 4u * k + 3u)), inv128);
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

        // ---- transform (setup 0x0000..0x0130)
        const V cam = ld(d, 0x3f7);
        V m0 = setLane(ld(d, 0x3f0), 2, 0.0f), m1 = setLane(ld(d, 0x3f1), 2, 0.0f), m2 = setLane(ld(d, 0x3f2), 2, 0.0f);
        V m3 = setLane(ld(d, 0x3f3), 2, 1.0f);
        const V half = _mm_set1_ps(0.5f);
        const V h0 = mul(bc(m0, 3), half), h1 = mul(bc(m1, 3), half), h2 = mul(bc(m2, 3), half), h3 = mul(bc(m3, 3), half);
        m0 = _mm_blend_ps(m0, mul(sub(m0, h0), cam), 0x3);
        m1 = _mm_blend_ps(m1, mul(sub(m1, h1), cam), 0x3);
        m2 = _mm_blend_ps(m2, mul(sub(m2, h2), cam), 0x3);
        m3 = _mm_blend_ps(m3, sub(m3, h3), 0x3);
        m3 = _mm_blend_ps(m3, mul(m3, cam), 0x7);
        V off = ld(d, 0x3f8);
        off = _mm_blend_ps(off, add(off, ld(d, 0x3f9)), 0x3);
        off = setLane(off, 3, 0.0f);
        const V one = _mm_set1_ps(1.0f);
        fx.vf28 = m0;
        fx.vf29 = m1;
        fx.vf30 = m2;
        fx.vf31 = m3;
        fx.vf2 = off;
        fx.variant = static_cast<uint32_t>(variant);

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
            const V uv = ld(d, top + 4u * k + 1u);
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
        for (uint32_t k = 0; k < itop; ++k)
        {
            V v3 = transform(k);
            v3 = setLane(v3, 2, 0.0f);
            tr[k] = v3;
            V c = mul(v3, cs);
            c = setLane(c, 2, lane(madd(bc(cs, 2), bc(v3, 3), _mm_set1_ps(lane(fd, 2))), 0));
            const uint32_t f = clipFlags(c);
            andFlags &= f;
            orFlags |= f;
            fx.clipHistory = ((fx.clipHistory << 6) | f) & 0xFFFFFFu;
            fx.transformed[k] = v3;
        }
        {
            // the pipelined loop also judges the slot after the last vertex (not part of the cull/clip decision)
            V acc = mul(m3, one);
            const V p = ld(d, top + 4u * itop);
            acc = _mm_blend_ps(acc, madd(m0, bc(p, 0), acc), 0xB);
            acc = _mm_blend_ps(acc, madd(m1, bc(p, 1), acc), 0xB);
            V v3 = setLane(madd(m2, bc(p, 2), acc), 2, 0.0f);
            V c = mul(v3, cs);
            c = setLane(c, 2, lane(madd(bc(cs, 2), bc(v3, 3), _mm_set1_ps(lane(fd, 2))), 0));
            fx.clipHistory = ((fx.clipHistory << 6) | clipFlags(c)) & 0xFFFFFFu;
        }
        fx.judgements = itop + 1u;
        fx.storesTransformed = true;
        if (andFlags != 0u)
            return Culled;
        if (orFlags != 0u)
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
        return Drawn;
    }
}

// the registers and memory the program leaves for a later MSCNT, which resumes at 0x138 without the setup
#define applySetupState(vu, vuData, fx, drawn)                                                                          \
    do                                                                                                                  \
    {                                                                                                                   \
        _mm_storeu_ps((vu).m_state.vf[28], (fx).vf28);                                                                  \
        _mm_storeu_ps((vu).m_state.vf[29], (fx).vf29);                                                                  \
        _mm_storeu_ps((vu).m_state.vf[30], (fx).vf30);                                                                  \
        _mm_storeu_ps((vu).m_state.vf[31], (fx).vf31);                                                                  \
        _mm_storeu_ps((vu).m_state.vf[2], (fx).vf2);                                                                    \
        (vu).m_state.vi[12] = static_cast<int32_t>((fx).variant);                                                      \
        (vu).m_state.vi[13] = (drawn) ? 764 : 552;                                                                      \
        (vu).m_state.vi[14] = (drawn) ? 552 : 764;                                                                      \
        (vu).m_state.vi[15] = 39;                                                                                       \
        const uint32_t v12 = (fx).variant;                                                                              \
        std::memcpy((vuData) + 0x3ff * 16 + 4, &v12, 4);                                                                \
    } while (0)

bool VU1Interpreter::runRwNative(uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize, GS &gs,
                                 PS2Memory *memory, uint32_t startPC, uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    const int m = mode();
    if (m == 0 || m_unit != Unit::VU1 || startPC != 0u || codeSize != 0x4000u || dataSize != 0x4000u || !memory || m_reference)
        return false;
    static const bool s_loose = !(std::getenv("PS2X_VU1_STRICT") && std::atoi(std::getenv("PS2X_VU1_STRICT")) != 0);
    if (!s_loose)
        return false;
    // identify the program once per code upload
    static uint64_t s_generation = ~0ull;
    static bool s_isGeneric = false;
    const uint64_t generation = memory->getVU1CodeGeneration();
    if (generation != s_generation)
    {
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = 0; i < kGenericPerSpan; ++i)
            h = (h ^ vuCode[i]) * 1099511628211ull;
        s_isGeneric = h == kGenericPerHash;
        s_generation = generation;
    }
    if (!s_isGeneric)
        return false;

    const unsigned previousCsr = _mm_getcsr();
    _mm_setcsr((previousCsr & ~0x6000u) | 0x6000u | 0x8040u); // round to zero, FTZ, DAZ
    static thread_local uint8_t packet[16u * (1u + 3u * 0x100u)];
    static thread_local SideEffects fx;
    fx.judgements = 0;
    fx.clipHistory = 0;
    fx.storesTransformed = false;
    Reason why = ROther;
    const Outcome outcome = generic(vuData, top & 0x3FFu, itop & 0x3FFu, packet, fx, why);
    _mm_setcsr(previousCsr);
    const uint32_t packetBytes = 16u * (1u + 3u * (itop & 0x3FFu));

    // PS2X_RWNATIVE_ONLY=mask (diagnosis): 1 switch-422 batches, 2 switch-608 batches, 4 culled batches
    static const int s_only = std::getenv("PS2X_RWNATIVE_ONLY") ? std::atoi(std::getenv("PS2X_RWNATIVE_ONLY")) : 7;
    const uint32_t sw = *reinterpret_cast<const uint32_t *>(vuData + 0x3ff * 16) & 0xFFFFu;
    const int kind = outcome == Culled ? 4 : ((sw & 3u) == 0u ? 1 : 2);
    if (outcome != Fallback && !(s_only & kind))
        return false;
    if (outcome == Fallback)
    {
        g_stats.fallbackVertsBySwitch[sw & 0xFu].fetch_add(itop & 0x3FFu);
        if (why == RClip)
            g_stats.clipVerts.fetch_add(itop & 0x3FFu);
        g_stats.reasons[why].fetch_add(1);
        g_stats.fallback.fetch_add(1);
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
        const bool kicked = m_xgkick.sourceAddress == kOutBuffer * 16u && m_xgkick.issueCycle >= cycle0 && m_xgkick.issueCycle != 0u;
        {
            const uint32_t shift = std::min(fx.judgements, 4u) * 6u;
            const uint32_t expected = fx.judgements == 0u ? clip0 : ((shift >= 24u ? 0u : (clip0 << shift)) | fx.clipHistory) & 0xFFFFFFu;
            bool fxSame = expected == m_workingClip;
            for (uint32_t k = 0; fxSame && fx.storesTransformed && k < (itop & 0x3FFu); ++k)
                fxSame = std::memcmp(vuData + ((top & 0x3FFu) + 4u * k) * 16u, &fx.transformed[k], 16) == 0;
            const bool drawnVu = kicked;
            fxSame = fxSame && std::memcmp(m_state.vf[28], &fx.vf28, 16) == 0 && std::memcmp(m_state.vf[29], &fx.vf29, 16) == 0 &&
                     std::memcmp(m_state.vf[30], &fx.vf30, 16) == 0 && std::memcmp(m_state.vf[31], &fx.vf31, 16) == 0 &&
                     std::memcmp(m_state.vf[2], &fx.vf2, 12) == 0 && m_state.vi[12] == static_cast<int32_t>(fx.variant) &&
                     m_state.vi[13] == (drawnVu ? 764 : 552) && m_state.vi[14] == (drawnVu ? 552 : 764) && m_state.vi[15] == 39 &&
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
            const uint8_t *vu = vuData + kOutBuffer * 16u;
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
                        const uint32_t *a = reinterpret_cast<const uint32_t *>(vuData + kOutBuffer * 16u + 16u + 48u * k);
                        const uint32_t *b = reinterpret_cast<const uint32_t *>(packet + 16u + 48u * k);
                        std::fprintf(stderr, "  v%u vu  %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x\n", k, a[0], a[1], a[2], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]);
                        std::fprintf(stderr, "  v%u nat %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x\n", k, b[0], b[1], b[2], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11]);
                    }
            }
        }
        (outcome == Culled ? g_stats.culled : g_stats.drawn).fetch_add(1);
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
            return false;
        }
    }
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
        for (uint32_t buffer : {552u, kOutBuffer})
            std::memcpy(vuData + buffer * 16u + 4u, vuData + 0x3fa * 16u + 4u, 12u);
    }
    if (outcome == Drawn)
    {
        std::memcpy(vuData + kOutBuffer * 16u, packet, packetBytes);
        startXgkick(kOutBuffer);
        flushPipelines(); // as at the end of a VU1 program: PATH1 sends the whole packet before the VU1 is idle
        g_stats.drawn.fetch_add(1);
    }
    else
        g_stats.culled.fetch_add(1);
    applySetupState(*this, vuData, fx, outcome == Drawn);
    m_state.pc = 0x2aa8u;
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.branchPending = false;
    report();
    return true;
}
