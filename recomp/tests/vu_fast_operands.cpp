// The fast FMAC path normalizes denormal, infinite and NaN operands itself, as execUpper does, instead of handing the
// instruction to the generic code. Compare both on random FMAC instructions whose operands mix those values with
// zeros, values near FLT_MAX and ordinary numbers: VF, ACC, MAC, status and the flag entries must match.
#define private public
#include "runtime/ps2_vu1.h"
#undef private
#include "ps2_vu1_jit.h"
#include <cfenv>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace
{
    uint32_t g_seed = 0x55386u;
    uint32_t next()
    {
        g_seed = g_seed * 1664525u + 1013904223u;
        return g_seed;
    }
    uint32_t operandBits()
    {
        static const uint32_t special[] = {0x00000001u, 0x007FFFFFu, 0x00400000u, 0x7F800000u, 0x7FC00000u, 0x7F800001u,
                                           0x7FFFFFFFu, 0x00000000u, 0x7F7FFFFFu, 0x7F000000u, 0x00800000u, 0x01000000u,
                                           0x3F800000u, 0x40490FDBu, 0x3DCCCCCDu};
        const uint32_t sign = next() & 0x80000000u;
        switch (next() % 4u)
        {
        case 0: return sign | special[next() % (sizeof(special) / sizeof(special[0]))];
        case 1: return sign | (next() & 0x007FFFFFu);                                   // denormal (or zero)
        case 2: return sign | (0x3C000000u + (next() & 0x07FFFFFFu));                   // ordinary
        default: return next();                                                        // anything
        }
    }
    void fill(float *lanes)
    {
        for (int c = 0; c < 4; ++c)
        {
            const uint32_t bits = operandBits();
            std::memcpy(&lanes[c], &bits, 4);
        }
    }
    // upper opcodes with a fast kind: standard 0x00-0x2F, special (op 0x3C-0x3F) by (special & 3, special >> 2)
    uint32_t randomUpper()
    {
        const uint32_t fields = (next() & 0x01FFFFC0u) & ~(0x1Fu << 6); // dest, ft, fs
        const uint32_t fd = (next() % 31u + 1u) << 6;
        if (next() & 1u)
            return fields | fd | (next() % 0x30u);
        static const uint8_t accOps[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C,
                                         0x0D, 0x0E, 0x0F, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1E, 0x20, 0x21, 0x22, 0x23,
                                         0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x2C, 0x2D};
        const uint32_t special = accOps[next() % sizeof(accOps)];
        return fields | 0x3Cu | (special & 3u) | ((special >> 2) << 6);
    }
    bool sameState(const VU1Interpreter &a, const VU1Interpreter &b)
    {
        return std::memcmp(a.m_state.vf, b.m_state.vf, sizeof(a.m_state.vf)) == 0 &&
               std::memcmp(a.m_state.acc, b.m_state.acc, sizeof(a.m_state.acc)) == 0 && a.m_state.mac == b.m_state.mac &&
               a.m_state.status == b.m_state.status && a.m_flagCount == b.m_flagCount;
    }
}

int main()
{
    std::fesetround(FE_TOWARDZERO); // the VU rounding mode, as VU1Interpreter::run sets it
    std::vector<uint8_t> code(0x4000u, 0u);
    auto base = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
    uint64_t compared = 0, fast = 0, abnormal = 0;
    for (uint32_t n = 0; n < 400000u; ++n)
    {
        const uint32_t upper = randomUpper();
        const uint32_t lower = 0x8000033Cu; // NOP
        std::memcpy(code.data(), &lower, 4);
        std::memcpy(code.data() + 4, &upper, 4);
        const VU1Interpreter::DecodedInstructionPair decoded = base->decodeInstructionPair(code.data(), 0u);
        if (decoded.fastKind == 0u)
            continue;
        base->reset();
        for (int r = 1; r < 32; ++r)
            fill(base->m_state.vf[r]);
        fill(base->m_state.acc);
        float scalars[4];
        fill(scalars);
        base->m_state.q = scalars[0];
        base->m_state.i = scalars[1];

        auto generic = std::make_unique<VU1Interpreter>(*base);
        auto quick = std::make_unique<VU1Interpreter>(*base);
        generic->execUpper(upper);
        const bool done = Vu1Jit::upperFast<Vu1Jit::FlagsInterp>(*quick, upper, decoded.fastKind, decoded.fastSrc,
                                                                  decoded.fastBc, decoded.fastToAcc);
        if (!done)
            quick->execUpper(upper);
        fast += done;
        abnormal += vu1fast::abnormalOperandLanes(_mm_loadu_ps(base->m_state.vf[FS(upper)])) != 0;
        for (auto *vu : {generic.get(), quick.get()})
        {
            vu->m_cycle += 8u;
            vu->m_nextCommitCycle = 0u;
            vu->commitReadyPipelines();
        }
        ++compared;
        if (!sameState(*generic, *quick))
        {
            std::fprintf(stderr, "mismatch: upper %08x (kind %u, src %u)\n", upper, decoded.fastKind, decoded.fastSrc);
            return 1;
        }
    }
    std::printf("VU fast FMAC operands: %llu instructions match execUpper (%llu on the fast path, %llu with an abnormal fs)\n",
                (unsigned long long)compared, (unsigned long long)fast, (unsigned long long)abnormal);
    return 0;
}
