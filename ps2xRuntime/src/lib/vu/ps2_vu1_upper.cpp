#include "runtime/ps2_vu1.h"
#include "ps2_vu1_detail.h"

#include <cmath>
#include <immintrin.h>
#include <cstring>
#include <limits>

namespace
{
    int32_t vuFloatToInt(float value, float scale)
    {
        const double scaled = static_cast<double>(value) * static_cast<double>(scale);
        if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()))
            return std::numeric_limits<int32_t>::max();
        if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()))
            return std::numeric_limits<int32_t>::min();
        return static_cast<int32_t>(scaled);
    }

    // buzz-native fast FMAC path: what each upper opcode computes (see execUpper's switch)
    enum FastKind : uint8_t
    {
        FastNone = 0,
        FastAdd,
        FastSub,
        FastMul,
        FastMadd,
        FastMsub,
        FastMax,
        FastMini
    };
    enum FastSrc : uint8_t
    {
        SrcBc = 0,
        SrcQ,
        SrcI,
        SrcVt
    };
    struct FastOp
    {
        FastKind kind = FastNone;
        FastSrc src = SrcBc;
    };
    struct FastTables
    {
        FastOp standard[0x30];
        FastOp special[0x80];
        FastTables()
        {
            for (uint32_t bc = 0; bc < 4u; ++bc)
            {
                standard[0x00 + bc] = {FastAdd, SrcBc};
                standard[0x04 + bc] = {FastSub, SrcBc};
                standard[0x08 + bc] = {FastMadd, SrcBc};
                standard[0x0C + bc] = {FastMsub, SrcBc};
                standard[0x10 + bc] = {FastMax, SrcBc};
                standard[0x14 + bc] = {FastMini, SrcBc};
                standard[0x18 + bc] = {FastMul, SrcBc};
                special[0x00 + bc] = {FastAdd, SrcBc};
                special[0x04 + bc] = {FastSub, SrcBc};
                special[0x08 + bc] = {FastMadd, SrcBc};
                special[0x0C + bc] = {FastMsub, SrcBc};
                special[0x18 + bc] = {FastMul, SrcBc};
            }
            standard[0x1C] = special[0x1C] = {FastMul, SrcQ};
            standard[0x1D] = {FastMax, SrcI};
            standard[0x1E] = special[0x1E] = {FastMul, SrcI};
            standard[0x1F] = {FastMini, SrcI};
            standard[0x20] = special[0x20] = {FastAdd, SrcQ};
            standard[0x21] = special[0x21] = {FastMadd, SrcQ};
            standard[0x22] = special[0x22] = {FastAdd, SrcI};
            standard[0x23] = special[0x23] = {FastMadd, SrcI};
            standard[0x24] = special[0x24] = {FastSub, SrcQ};
            standard[0x25] = special[0x25] = {FastMsub, SrcQ};
            standard[0x26] = special[0x26] = {FastSub, SrcI};
            standard[0x27] = special[0x27] = {FastMsub, SrcI};
            standard[0x28] = special[0x28] = {FastAdd, SrcVt};
            standard[0x29] = special[0x29] = {FastMadd, SrcVt};
            standard[0x2A] = special[0x2A] = {FastMul, SrcVt};
            standard[0x2B] = {FastMax, SrcVt};
            standard[0x2C] = special[0x2C] = {FastSub, SrcVt};
            standard[0x2D] = special[0x2D] = {FastMsub, SrcVt};
            standard[0x2F] = {FastMini, SrcVt};
        }
    };
    const FastTables kFastTables;

    // Lanes (movemask order: bit 0 = x) whose operand normalizeOperand would change: denormals and Inf/NaN.
    inline int abnormalOperandLanes(__m128 value)
    {
        const __m128i magnitude = _mm_and_si128(_mm_castps_si128(value), _mm_set1_epi32(0x7FFFFFFF));
        const __m128i denormal = _mm_andnot_si128(_mm_cmpeq_epi32(magnitude, _mm_setzero_si128()),
                                                  _mm_cmplt_epi32(magnitude, _mm_set1_epi32(0x00800000)));
        const __m128i special = _mm_cmpgt_epi32(magnitude, _mm_set1_epi32(0x7F7FFFFF));
        return _mm_movemask_ps(_mm_castsi128_ps(_mm_or_si128(denormal, special)));
    }
    // Lanes whose exponent is outside [2, 253] (the range where normalizeFmacResult only reports the sign).
    inline int outOfRangeLanes(__m128 value)
    {
        const __m128i exponent = _mm_srli_epi32(_mm_and_si128(_mm_castps_si128(value), _mm_set1_epi32(0x7F800000)), 23);
        const __m128i biased = _mm_sub_epi32(exponent, _mm_set1_epi32(2));
        const __m128i bad = _mm_or_si128(_mm_cmplt_epi32(biased, _mm_setzero_si128()),
                                         _mm_cmpgt_epi32(biased, _mm_set1_epi32(251)));
        return _mm_movemask_ps(_mm_castsi128_ps(bad));
    }
    inline bool abnormalScalar(float value)
    {
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        const uint32_t magnitude = bits & 0x7FFFFFFFu;
        return (magnitude != 0u && magnitude < 0x00800000u) || magnitude > 0x7F7FFFFFu;
    }
    // dest (x = bit 3) -> movemask lane bits (x = bit 0)
    constexpr uint8_t kDestLanes[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
}

// buzz-native: decode-time classification for execUpperFast (kind 0 = generic path)
void buzzClassifyFastUpper(uint32_t instr, uint8_t &kind, uint8_t &src, uint8_t &bc, bool &toAcc)
{
    const uint8_t op6 = static_cast<uint8_t>(instr & 0x3Fu);
    toAcc = op6 >= 0x3Cu;
    const uint8_t specialOp = static_cast<uint8_t>((instr & 0x3u) | ((instr >> 4) & 0x7Cu));
    const FastOp fast = op6 < 0x30u ? kFastTables.standard[op6] : (toAcc ? kFastTables.special[specialOp] : FastOp{});
    kind = static_cast<uint8_t>(fast.kind);
    src = static_cast<uint8_t>(fast.src);
    bc = static_cast<uint8_t>((toAcc ? specialOp : op6) & 3u);
}

// buzz-native fast path for the arithmetic FMAC ops: four lanes at once, same results and flags as the generic
// code in execUpper (PS2X_VU1_VERIFY compares); returns false (nothing done) when an operand or result needs the
// generic handling.
bool VU1Interpreter::execUpperFast(const DecodedInstructionPair &decoded)
{
    const uint32_t instr = decoded.upper;
    m_currentUpperInstruction = instr;
    const FastKind kind = static_cast<FastKind>(decoded.fastKind);
    const FastSrc srcKind = static_cast<FastSrc>(decoded.fastSrc);
    const bool toAcc = decoded.fastToAcc;
    const uint8_t dest = DEST(instr);
    if (dest == 0u)
        return true;
    const int lanes = kDestLanes[dest];
    const __m128 vs = _mm_loadu_ps(m_state.vf[FS(instr)]);
    if ((abnormalOperandLanes(vs) & lanes) != 0)
        return false;
    __m128 src;
    if (srcKind == SrcVt)
    {
        src = _mm_loadu_ps(m_state.vf[FT(instr)]);
        if ((abnormalOperandLanes(src) & lanes) != 0)
            return false;
    }
    else
    {
        const float scalar = srcKind == SrcBc ? m_state.vf[FT(instr)][decoded.fastBc] : srcKind == SrcQ ? m_state.q : m_state.i;
        if (abnormalScalar(scalar))
            return false;
        src = _mm_set1_ps(scalar);
    }
    __m128 acc = _mm_setzero_ps();
    const bool productSum = kind == FastMadd || kind == FastMsub;
    if (productSum)
    {
        acc = _mm_loadu_ps(m_state.acc);
        if ((abnormalOperandLanes(acc) & lanes) != 0)
            return false;
    }
    __m128 result;
    switch (kind)
    {
    case FastAdd: result = _mm_add_ps(vs, src); break;
    case FastSub: result = _mm_sub_ps(vs, src); break;
    case FastMul: result = _mm_mul_ps(vs, src); break;
    case FastMadd: result = _mm_fmadd_ps(vs, src, acc); break; // the generic loops compile to FMA
    case FastMsub: result = _mm_fnmadd_ps(vs, src, acc); break;
    case FastMax: result = _mm_max_ps(vs, src); break;
    default: result = _mm_min_ps(vs, src); break;
    }
    float *target = toAcc ? m_state.acc : m_state.vf[FD(instr)];
    const __m128 laneMask = _mm_castsi128_ps(_mm_set_epi32((lanes & 8) ? -1 : 0, (lanes & 4) ? -1 : 0,
                                                           (lanes & 2) ? -1 : 0, (lanes & 1) ? -1 : 0));
    if (kind == FastMax || kind == FastMini)
    {
        _mm_storeu_ps(target, _mm_blendv_ps(_mm_loadu_ps(target), result, laneMask));
        return true;
    }

    const auto zeroMask = [](__m128 value)
    {
        return _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(
            _mm_and_si128(_mm_castps_si128(value), _mm_set1_epi32(0x7FFFFFFF)), _mm_setzero_si128())));
    };
    int bad = outOfRangeLanes(result) & lanes;
    int zeroLanes = 0;
    const int zeroOperand = (zeroMask(vs) | zeroMask(src)) & lanes; // lanes where vs*src is exactly zero
    if (bad != 0)
    {
        zeroLanes = zeroMask(result) & lanes;
        int exactZero = 0;
        if (kind == FastAdd || kind == FastSub)
            exactZero = zeroLanes; // a float sum of normal operands is zero exactly when the exact one is
        else if (kind == FastMul)
            exactZero = zeroLanes & zeroOperand; // otherwise the product underflowed
        else
        {
            // fused acc +- vs*src is correctly rounded: zero means exact zero when every nonzero exact value is
            // >= 2^-149, i.e. the product's ulp is (biased exponent sum >= 151) or the product is 0
            const __m128i expMask = _mm_set1_epi32(0x7F800000);
            const __m128i expSum = _mm_add_epi32(_mm_srli_epi32(_mm_and_si128(_mm_castps_si128(vs), expMask), 23),
                                                 _mm_srli_epi32(_mm_and_si128(_mm_castps_si128(src), expMask), 23));
            const int fine = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(expSum, _mm_set1_epi32(150))));
            exactZero = zeroLanes & (zeroOperand | fine);
        }
        zeroLanes = exactZero;
        bad &= ~exactZero;
    }
    uint32_t extraSticky = 0u;
    if (bad == 0 && productSum)
    {
        const __m128 product = _mm_mul_ps(vs, src);
        // zero products (zero operand) report Z (and S when negative) into the sticky flags
        if ((outOfRangeLanes(product) & lanes & ~zeroOperand) != 0 || (zeroMask(product) & lanes & ~zeroOperand) != 0)
            bad = 1;
        else
        {
            if ((_mm_movemask_ps(product) & lanes) != 0)
                extraSticky |= 0x2u;
            if (zeroOperand != 0)
                extraSticky |= 0x1u;
        }
    }
    if (bad != 0)
    {
        alignas(16) float out[4];
        _mm_store_ps(out, result);
        if (toAcc)
            applyFmacDestAcc(out, dest);
        else
            applyFmacDest(target, out, dest);
        return true;
    }
    // MAC: Z bits 0-3 and S bits 4-7 with x in bit 3 (kDestLanes maps the movemask order both ways)
    const int signLanes = _mm_movemask_ps(result) & lanes;
    FlagPipelineEntry *entry = allocFlagEntry();
    if (!entry)
    {
        reportReservedInstruction(true, 0xFFFFFFFFu);
        return true;
    }
    entry->mac = static_cast<uint32_t>(kDestLanes[zeroLanes]) | (static_cast<uint32_t>(kDestLanes[signLanes]) << 4);
    entry->status = (zeroLanes != 0 ? 0x1u : 0u) | (signLanes != 0 ? 0x2u : 0u);
    entry->extraSticky = extraSticky;
    entry->writesMac = true;
    entry->writesStatus = true;
    _mm_storeu_ps(target, _mm_blendv_ps(_mm_loadu_ps(target), result, laneMask));
    return true;
}

// ============================================================================
// Upper instructions (FMAC pipeline)
// ============================================================================
void VU1Interpreter::execUpper(uint32_t instr)
{
    m_currentUpperInstruction = instr;
    uint8_t dest = DEST(instr);
    uint8_t ft = FT(instr);
    uint8_t fs = FS(instr);
    uint8_t fd = FD(instr);
    uint8_t op = instr & 0x3F;

    float *vd = m_state.vf[fd];
    float normalizedVs[4];
    float normalizedVt[4];
    float normalizedAcc[4];
    for (uint32_t component = 0; component < 4u; ++component)
    {
        normalizedVs[component] = normalizeOperand(m_state.vf[fs][component]);
        normalizedVt[component] = normalizeOperand(m_state.vf[ft][component]);
        normalizedAcc[component] = normalizeOperand(m_state.acc[component]);
    }
    const float *vs = normalizedVs;
    const float *vt = normalizedVt;
    const float *acc = normalizedAcc;
    const float q = normalizeOperand(m_state.q);
    const float i = normalizeOperand(m_state.i);
    float result[4];

    // Upper opcode decoding (bits 5:0 of upper word)
    switch (op)
    {
    case 0x00:
    case 0x01:
    case 0x02:
    case 0x03: // ADDbc
    {
        float bc = broadcast(vt, op & 3);
        for (int c = 0; c < 4; c++)
            result[c] = vs[c] + bc;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x04:
    case 0x05:
    case 0x06:
    case 0x07: // SUBbc
    {
        float bc = broadcast(vt, op & 3);
        for (int c = 0; c < 4; c++)
            result[c] = vs[c] - bc;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x08:
    case 0x09:
    case 0x0A:
    case 0x0B: // MADDbc
    {
        float bc = broadcast(vt, op & 3);
        for (int c = 0; c < 4; c++)
            result[c] = acc[c] + vs[c] * bc;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x0C:
    case 0x0D:
    case 0x0E:
    case 0x0F: // MSUBbc
    {
        float bc = broadcast(vt, op & 3);
        for (int c = 0; c < 4; c++)
            result[c] = acc[c] - vs[c] * bc;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x10:
    case 0x11:
    case 0x12:
    case 0x13: // MAXbc
    {
        float bc = broadcast(vt, op & 3);
        for (int c = 0; c < 4; c++)
            result[c] = (vs[c] > bc) ? vs[c] : bc;
        applyDest(vd, result, dest);
        return;
    }
    case 0x14:
    case 0x15:
    case 0x16:
    case 0x17: // MINIbc
    {
        float bc = broadcast(vt, op & 3);
        for (int c = 0; c < 4; c++)
            result[c] = (vs[c] < bc) ? vs[c] : bc;
        applyDest(vd, result, dest);
        return;
    }
    case 0x18:
    case 0x19:
    case 0x1A:
    case 0x1B: // MULbc
    {
        float bc = broadcast(vt, op & 3);
        for (int c = 0; c < 4; c++)
            result[c] = vs[c] * bc;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x1C: // MULq
        for (int c = 0; c < 4; c++)
            result[c] = vs[c] * q;
        applyFmacDest(vd, result, dest);
        return;
    case 0x1D: // MAXi
        for (int c = 0; c < 4; c++)
            result[c] = (vs[c] > i) ? vs[c] : i;
        applyDest(vd, result, dest);
        return;
    case 0x1E: // MULi
        for (int c = 0; c < 4; c++)
            result[c] = vs[c] * i;
        applyFmacDest(vd, result, dest);
        return;
    case 0x1F: // MINIi
        for (int c = 0; c < 4; c++)
            result[c] = (vs[c] < i) ? vs[c] : i;
        applyDest(vd, result, dest);
        return;
    case 0x20: // ADDq
        for (int c = 0; c < 4; c++)
            result[c] = vs[c] + q;
        applyFmacDest(vd, result, dest);
        return;
    case 0x21: // MADDq
        for (int c = 0; c < 4; c++)
            result[c] = acc[c] + vs[c] * q;
        applyFmacDest(vd, result, dest);
        return;
    case 0x22: // ADDi
        for (int c = 0; c < 4; c++)
            result[c] = vs[c] + i;
        applyFmacDest(vd, result, dest);
        return;
    case 0x23: // MADDi
        for (int c = 0; c < 4; c++)
            result[c] = acc[c] + vs[c] * i;
        applyFmacDest(vd, result, dest);
        return;
    case 0x24: // SUBq
        for (int c = 0; c < 4; c++)
            result[c] = vs[c] - q;
        applyFmacDest(vd, result, dest);
        return;
    case 0x25: // MSUBq
        for (int c = 0; c < 4; c++)
            result[c] = acc[c] - vs[c] * q;
        applyFmacDest(vd, result, dest);
        return;
    case 0x26: // SUBi
        for (int c = 0; c < 4; c++)
            result[c] = vs[c] - i;
        applyFmacDest(vd, result, dest);
        return;
    case 0x27: // MSUBi
        for (int c = 0; c < 4; c++)
            result[c] = acc[c] - vs[c] * i;
        applyFmacDest(vd, result, dest);
        return;
    case 0x28: // ADD
        for (int c = 0; c < 4; c++)
            result[c] = vs[c] + vt[c];
        applyFmacDest(vd, result, dest);
        return;
    case 0x29: // MADD
        for (int c = 0; c < 4; c++)
            result[c] = acc[c] + vs[c] * vt[c];
        applyFmacDest(vd, result, dest);
        return;
    case 0x2A: // MUL
        for (int c = 0; c < 4; c++)
            result[c] = vs[c] * vt[c];
        applyFmacDest(vd, result, dest);
        return;
    case 0x2B: // MAX
        for (int c = 0; c < 4; c++)
            result[c] = (vs[c] > vt[c]) ? vs[c] : vt[c];
        applyDest(vd, result, dest);
        return;
    case 0x2C: // SUB
        for (int c = 0; c < 4; c++)
            result[c] = vs[c] - vt[c];
        applyFmacDest(vd, result, dest);
        return;
    case 0x2D: // MSUB
        for (int c = 0; c < 4; c++)
            result[c] = acc[c] - vs[c] * vt[c];
        applyFmacDest(vd, result, dest);
        return;
    case 0x2E: // OPMSUB
        result[0] = acc[0] - vs[1] * vt[2];
        result[1] = acc[1] - vs[2] * vt[0];
        result[2] = acc[2] - vs[0] * vt[1];
        result[3] = 0.0f;
        applyFmacDest(vd, result, dest);
        return;
    case 0x2F: // MINI
        for (int c = 0; c < 4; c++)
            result[c] = (vs[c] < vt[c]) ? vs[c] : vt[c];
        applyDest(vd, result, dest);
        return;

    // Upper special group (low op 0x3C..0x3F).
    // Like lower1 special, the real selector is not just bits 5:0.  Dobie decodes:
    //   op = (instr & 0x3) | ((instr >> 4) & 0x7C)
    // Several instructions in this group also use FT as the destination, not FD.
    case 0x3C:
    case 0x3D:
    case 0x3E:
    case 0x3F:
    {
        const uint8_t specialOp = static_cast<uint8_t>((instr & 0x3u) | ((instr >> 4) & 0x7Cu));
        float *vtDest = m_state.vf[ft];

        switch (specialOp)
        {
        case 0x00:
        case 0x01:
        case 0x02:
        case 0x03: // ADDAbc
        {
            float bc = broadcast(vt, specialOp & 3);
            for (int c = 0; c < 4; c++)
                result[c] = vs[c] + bc;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x04:
        case 0x05:
        case 0x06:
        case 0x07: // SUBAbc
        {
            float bc = broadcast(vt, specialOp & 3);
            for (int c = 0; c < 4; c++)
                result[c] = vs[c] - bc;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x08:
        case 0x09:
        case 0x0A:
        case 0x0B: // MADDAbc
        {
            float bc = broadcast(vt, specialOp & 3);
            for (int c = 0; c < 4; c++)
                result[c] = acc[c] + vs[c] * bc;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x0C:
        case 0x0D:
        case 0x0E:
        case 0x0F: // MSUBAbc
        {
            float bc = broadcast(vt, specialOp & 3);
            for (int c = 0; c < 4; c++)
                result[c] = acc[c] - vs[c] * bc;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x10: // ITOF0
            for (int c = 0; c < 4; c++)
            {
                int32_t iv;
                std::memcpy(&iv, &m_state.vf[fs][c], 4);
                result[c] = static_cast<float>(iv);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x11: // ITOF4
            for (int c = 0; c < 4; c++)
            {
                int32_t iv;
                std::memcpy(&iv, &m_state.vf[fs][c], 4);
                result[c] = static_cast<float>(iv) / 16.0f;
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x12: // ITOF12
            for (int c = 0; c < 4; c++)
            {
                int32_t iv;
                std::memcpy(&iv, &m_state.vf[fs][c], 4);
                result[c] = static_cast<float>(iv) / 4096.0f;
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x13: // ITOF15
            for (int c = 0; c < 4; c++)
            {
                int32_t iv;
                std::memcpy(&iv, &m_state.vf[fs][c], 4);
                result[c] = static_cast<float>(iv) / 32768.0f;
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x14: // FTOI0
            for (int c = 0; c < 4; c++)
            {
                int32_t iv = vuFloatToInt(vs[c], 1.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x15: // FTOI4
            for (int c = 0; c < 4; c++)
            {
                int32_t iv = vuFloatToInt(vs[c], 16.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x16: // FTOI12
            for (int c = 0; c < 4; c++)
            {
                int32_t iv = vuFloatToInt(vs[c], 4096.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x17: // FTOI15
            for (int c = 0; c < 4; c++)
            {
                int32_t iv = vuFloatToInt(vs[c], 32768.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x18:
        case 0x19:
        case 0x1A:
        case 0x1B: // MULAbc
        {
            float bc = broadcast(vt, specialOp & 3);
            for (int c = 0; c < 4; c++)
                result[c] = vs[c] * bc;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x1C: // MULAq
            for (int c = 0; c < 4; c++)
                result[c] = vs[c] * q;
            applyFmacDestAcc(result, dest);
            return;
        case 0x1D: // ABS
            for (int c = 0; c < 4; c++)
                result[c] = std::fabs(vs[c]);
            applyDest(vtDest, result, dest);
            return;
        case 0x1E: // MULAi
            for (int c = 0; c < 4; c++)
                result[c] = vs[c] * i;
            applyFmacDestAcc(result, dest);
            return;
        case 0x1F: // CLIP
        {
            uint32_t wBits = 0u;
            std::memcpy(&wBits, &m_state.vf[ft][3], sizeof(wBits));
            const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;

            const auto exceedsClipPlane = [limit](float value, uint32_t signMask)
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                bits ^= signMask;
                int32_t orderedBits = 0;
                std::memcpy(&orderedBits, &bits, sizeof(orderedBits));
                return orderedBits > limit;
            };

            uint32_t flags = 0u;
            if (exceedsClipPlane(m_state.vf[fs][0], 0x00000000u))
                flags |= 0x01u;
            if (exceedsClipPlane(m_state.vf[fs][0], 0x80000000u))
                flags |= 0x02u;
            if (exceedsClipPlane(m_state.vf[fs][1], 0x00000000u))
                flags |= 0x04u;
            if (exceedsClipPlane(m_state.vf[fs][1], 0x80000000u))
                flags |= 0x08u;
            if (exceedsClipPlane(m_state.vf[fs][2], 0x00000000u))
                flags |= 0x10u;
            if (exceedsClipPlane(m_state.vf[fs][2], 0x80000000u))
                flags |= 0x20u;
            queueClip(flags);
            return;
        }
        case 0x20: // ADDAq
            for (int c = 0; c < 4; c++)
                result[c] = vs[c] + q;
            applyFmacDestAcc(result, dest);
            return;
        case 0x21: // MADDAq
            for (int c = 0; c < 4; c++)
                result[c] = acc[c] + vs[c] * q;
            applyFmacDestAcc(result, dest);
            return;
        case 0x22: // ADDAi
            for (int c = 0; c < 4; c++)
                result[c] = vs[c] + i;
            applyFmacDestAcc(result, dest);
            return;
        case 0x23: // MADDAi
            for (int c = 0; c < 4; c++)
                result[c] = acc[c] + vs[c] * i;
            applyFmacDestAcc(result, dest);
            return;
        case 0x24: // SUBAq
            for (int c = 0; c < 4; c++)
                result[c] = vs[c] - q;
            applyFmacDestAcc(result, dest);
            return;
        case 0x25: // MSUBAq
            for (int c = 0; c < 4; c++)
                result[c] = acc[c] - vs[c] * q;
            applyFmacDestAcc(result, dest);
            return;
        case 0x26: // SUBAi
            for (int c = 0; c < 4; c++)
                result[c] = vs[c] - i;
            applyFmacDestAcc(result, dest);
            return;
        case 0x27: // MSUBAi
            for (int c = 0; c < 4; c++)
                result[c] = acc[c] - vs[c] * i;
            applyFmacDestAcc(result, dest);
            return;
        case 0x28: // ADDA
            for (int c = 0; c < 4; c++)
                result[c] = vs[c] + vt[c];
            applyFmacDestAcc(result, dest);
            return;
        case 0x29: // MADDA
            for (int c = 0; c < 4; c++)
                result[c] = acc[c] + vs[c] * vt[c];
            applyFmacDestAcc(result, dest);
            return;
        case 0x2A: // MULA
            for (int c = 0; c < 4; c++)
                result[c] = vs[c] * vt[c];
            applyFmacDestAcc(result, dest);
            return;
        case 0x2C: // SUBA
            for (int c = 0; c < 4; c++)
                result[c] = vs[c] - vt[c];
            applyFmacDestAcc(result, dest);
            return;
        case 0x2D: // MSUBA
            for (int c = 0; c < 4; c++)
                result[c] = acc[c] - vs[c] * vt[c];
            applyFmacDestAcc(result, dest);
            return;
        case 0x2E: // OPMULA
            result[0] = vs[1] * vt[2];
            result[1] = vs[2] * vt[0];
            result[2] = vs[0] * vt[1];
            result[3] = 0.0f;
            applyFmacDestAcc(result, dest);
            return;
        case 0x2F:
        case 0x30: // NOP
            return;
        default:
            reportReservedInstruction(true, instr);
            return;
        }
    }

    case 0x30:
    case 0x31:
    case 0x32:
    case 0x33:
    default:
        reportReservedInstruction(true, instr);
        return;
    }
}
