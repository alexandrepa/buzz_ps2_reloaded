// Unit test of the PS2Recomp MMI (128-bit integer) helpers against reference implementations written from the
// EE Core Instruction Set Manual. Build/run: tests/run_test_mmi.sh
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "runtime/ps2_simd.h"

#include "ps2_runtime_macros.h"

struct Q
{
    uint32_t w[4];
    uint16_t h(int i) const { uint16_t v; std::memcpy(&v, reinterpret_cast<const uint8_t *>(w) + 2 * i, 2); return v; }
    uint8_t b(int i) const { return reinterpret_cast<const uint8_t *>(w)[i]; }
};

static Q fromVec(__m128i v) { Q q; std::memcpy(q.w, &v, 16); return q; }
static __m128i toVec(const Q &q) { __m128i v; std::memcpy(&v, q.w, 16); return v; }
static Q halves(const uint16_t (&h)[8]) { Q q; std::memcpy(q.w, h, 16); return q; }
static Q bytes(const uint8_t (&b)[16]) { Q q; std::memcpy(q.w, b, 16); return q; }

static int g_fail = 0;
static void check(const char *name, __m128i got, const Q &want)
{
    const Q g = fromVec(got);
    if (std::memcmp(g.w, want.w, 16) != 0)
    {
        ++g_fail;
        std::printf("FAIL %-8s got %08x %08x %08x %08x want %08x %08x %08x %08x\n", name, g.w[0], g.w[1], g.w[2],
                    g.w[3], want.w[0], want.w[1], want.w[2], want.w[3]);
    }
    else
        std::printf("ok   %s\n", name);
}

int main()
{
    const Q rs{{0x13121110u, 0x17161514u, 0x1B1A1918u, 0x1F1E1D1Cu}};
    const Q rt{{0x23222120u, 0x27262524u, 0x2B2A2928u, 0x2F2E2D2Cu}};
    const __m128i S = toVec(rs), T = toVec(rt);

    // word exchanges / rotations (words listed 0..3)
    check("PEXEW", PS2_PEXEW(T), Q{{rt.w[2], rt.w[1], rt.w[0], rt.w[3]}});
    check("PROT3W", PS2_PROT3W(T), Q{{rt.w[1], rt.w[2], rt.w[0], rt.w[3]}});
    check("PEXCW", _mm_shuffle_epi32(T, _MM_SHUFFLE(3, 1, 2, 0)), Q{{rt.w[0], rt.w[2], rt.w[1], rt.w[3]}});
    // halfword exchanges, per doubleword
    {
        uint16_t e[8], c[8], r[8];
        for (int d = 0; d < 2; ++d)
        {
            const int o = 4 * d;
            e[o + 0] = rt.h(o + 2); e[o + 1] = rt.h(o + 1); e[o + 2] = rt.h(o + 0); e[o + 3] = rt.h(o + 3);
            c[o + 0] = rt.h(o + 0); c[o + 1] = rt.h(o + 2); c[o + 2] = rt.h(o + 1); c[o + 3] = rt.h(o + 3);
            r[o + 0] = rt.h(o + 3); r[o + 1] = rt.h(o + 2); r[o + 2] = rt.h(o + 1); r[o + 3] = rt.h(o + 0);
        }
        check("PEXEH", PS2_PEXEH(T), halves(e));
        check("PEXCH", _mm_shufflelo_epi16(_mm_shufflehi_epi16(T, _MM_SHUFFLE(3, 1, 2, 0)), _MM_SHUFFLE(3, 1, 2, 0)), halves(c));
        check("PREVH", _mm_shuffle_epi8(T, _mm_setr_epi8(6, 7, 4, 5, 2, 3, 0, 1, 14, 15, 12, 13, 10, 11, 8, 9)), halves(r));
    }
    // interleaves / extends
    {
        uint16_t pinth[8], pinteh[8];
        for (int i = 0; i < 4; ++i)
        {
            pinth[2 * i] = rt.h(i); pinth[2 * i + 1] = rs.h(4 + i);
            pinteh[2 * i] = rt.h(2 * i); pinteh[2 * i + 1] = rs.h(2 * i);
        }
        check("PINTH", PS2_PINTH(S, T), halves(pinth));
        check("PINTEH", PS2_PINTEH(S, T), halves(pinteh));
    }
    check("PEXTLW", PS2_PEXTLW(S, T), Q{{rt.w[0], rs.w[0], rt.w[1], rs.w[1]}});
    check("PEXTUW", PS2_PEXTUW(S, T), Q{{rt.w[2], rs.w[2], rt.w[3], rs.w[3]}});
    {
        uint16_t l[8], u[8];
        for (int i = 0; i < 4; ++i)
        {
            l[2 * i] = rt.h(i); l[2 * i + 1] = rs.h(i);
            u[2 * i] = rt.h(4 + i); u[2 * i + 1] = rs.h(4 + i);
        }
        check("PEXTLH", PS2_PEXTLH(S, T), halves(l));
        check("PEXTUH", PS2_PEXTUH(S, T), halves(u));
        uint8_t lb[16], ub[16];
        for (int i = 0; i < 8; ++i)
        {
            lb[2 * i] = rt.b(i); lb[2 * i + 1] = rs.b(i);
            ub[2 * i] = rt.b(8 + i); ub[2 * i + 1] = rs.b(8 + i);
        }
        check("PEXTLB", PS2_PEXTLB(S, T), bytes(lb));
        check("PEXTUB", PS2_PEXTUB(S, T), bytes(ub));
    }
    // packs
    check("PPACW", PS2_PPACW(S, T), Q{{rt.w[0], rt.w[2], rs.w[0], rs.w[2]}});
    {
        uint16_t h[8];
        for (int i = 0; i < 4; ++i)
        {
            h[i] = rt.h(2 * i); h[4 + i] = rs.h(2 * i);
        }
        check("PPACH", PS2_PPACH(S, T), halves(h));
        uint8_t b[16];
        for (int i = 0; i < 8; ++i)
        {
            b[i] = rt.b(2 * i); b[8 + i] = rs.b(2 * i);
        }
        check("PPACB", PS2_PPACB(S, T), bytes(b));
    }
    // doubleword copies
    check("PCPYLD", PS2_PCPYLD(S, T), Q{{rt.w[0], rt.w[1], rs.w[0], rs.w[1]}});
    check("PCPYUD", _mm_unpackhi_epi64(S, T), Q{{rs.w[2], rs.w[3], rt.w[2], rt.w[3]}});
    std::printf(g_fail ? "%d FAILED\n" : "all passed\n", g_fail);
    return g_fail != 0;
}
