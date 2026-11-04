// buzz-native: recompiled VU1 micro-program blocks.
//
// tools/vu1recomp turns the blocks the game runs (recorded with PS2X_VU1_BLOCK_DUMP) into C++ functions. A block
// is a straight run of instruction pairs from a pc up to a branch or E bit and its delay slot. Each generated
// function does, pair by pair, exactly what VU1Interpreter::run does in its fast mode (same pipelines, stalls,
// flags and cycle count) with the decoding, the operand registers and the hazard lists fixed at generation time.
// Blocks are found by (pc, hash of their words), so a changed micro memory simply falls back to the interpreter.
#ifndef PS2_VU1_JIT_H
#define PS2_VU1_JIT_H

#include "runtime/ps2_vu1.h"
#include "ps2_vu1_detail.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "runtime/ps2_simd.h"
#include <limits>

class GS;
class PS2Memory;

struct Vu1BlockCtx
{
    uint64_t budgetEnd = 0;
    uint8_t *vuData = nullptr;
    uint32_t dataSize = 0;
    GS *gs = nullptr;
    PS2Memory *memory = nullptr;
    uint64_t pairs = 0;
    bool programEnded = false;
};

using Vu1BlockFn = bool (*)(VU1Interpreter &, Vu1BlockCtx &); // false: not run (interpret it)

struct Vu1BlockEntry
{
    uint32_t pc;
    uint32_t pairs;
    uint64_t hash;
    Vu1BlockFn fn;
};

// the generated table (ps2_vu1_blocks_none.cpp when no blocks were generated)
extern const Vu1BlockEntry g_buzzVu1Blocks[];
extern const size_t g_buzzVu1BlockCount;

inline uint32_t vu1Word(const uint8_t *code, uint32_t offset)
{
    uint32_t word;
    std::memcpy(&word, code + offset, sizeof(word));
    return word;
}

// FNV-1a over the pc and the block's words
inline uint64_t vu1BlockHash(const uint8_t *code, uint32_t pc, uint32_t pairs)
{
    uint64_t hash = 0xcbf29ce484222325ull;
    const auto mix = [&](uint32_t value)
    {
        hash ^= value;
        hash *= 0x100000001b3ull;
    };
    mix(pc);
    for (uint32_t i = 0; i < pairs * 2u; ++i)
        mix(vu1Word(code, pc + i * 4u));
    return hash;
}

inline bool vu1LowerIsBranch(uint32_t upper, uint32_t lower)
{
    if ((upper & 0x80000000u) != 0u) // I bit: the lower word is an immediate
        return false;
    const uint32_t op = (lower >> 25) & 0x7Fu;
    return op == 0x20u || op == 0x21u || op == 0x24u || op == 0x25u || op == 0x28u || op == 0x29u ||
           (op >= 0x2Cu && op <= 0x2Fu);
}

// Number of pairs of the block starting at pc (0: not recompilable, run by the interpreter). The block ends after
// the delay slot of its first branch or E bit; a pair with a D/T bit, a branch or E bit in a delay slot, or the end
// of micro memory end it before (those pairs stay with the interpreter).
inline uint32_t vu1ScanBlock(const uint8_t *code, uint32_t codeSize, uint32_t pc)
{
    constexpr uint32_t kMaxPairs = 1024u;
    const auto special = [&](uint32_t at, bool &branch, bool &ebit, bool &dt)
    {
        const uint32_t lower = vu1Word(code, at), upper = vu1Word(code, at + 4u);
        branch = vu1LowerIsBranch(upper, lower);
        ebit = (upper & 0x40000000u) != 0u;
        dt = (upper & 0x18000000u) != 0u;
    };
    for (uint32_t i = 0; i < kMaxPairs; ++i)
    {
        const uint32_t at = pc + i * 8u;
        if (at + 8u > codeSize)
            return i;
        bool branch, ebit, dt;
        special(at, branch, ebit, dt);
        if (dt || (branch && ebit))
            return i;
        if (branch || ebit)
        {
            if (at + 16u > codeSize)
                return i;
            bool branch2, ebit2, dt2;
            special(at + 8u, branch2, ebit2, dt2);
            if (branch2 || ebit2 || dt2)
                return i;
            return i + 2u;
        }
    }
    return kMaxPairs;
}

namespace vu1fast
{
    // Lanes (movemask order: bit 0 = x) whose operand normalizeOperand would change: denormals and Inf/NaN.
    inline int abnormalOperandLanes(__m128 value)
    {
        const __m128i magnitude = _mm_and_si128(_mm_castps_si128(value), _mm_set1_epi32(0x7FFFFFFF));
        // Unsigned range [0x00800000, 0x7F7FFFFF], expressed as one signed
        // comparison after subtracting its lower bound and flipping the sign.
        const __m128i biased = _mm_add_epi32(magnitude, _mm_set1_epi32(0x7F800000));
        const __m128i outside = _mm_cmpgt_epi32(biased, _mm_set1_epi32(-0x01000001));
        const __m128i nonzero = _mm_andnot_si128(_mm_cmpeq_epi32(magnitude, _mm_setzero_si128()), outside);
        return _mm_movemask_ps(_mm_castsi128_ps(nonzero));
    }
    // normalizeOperand on four lanes: denormals become zeros of their sign, Inf/NaN become +-FLT_MAX
    inline __m128 normalizeLanes(__m128 value)
    {
        const __m128i bits = _mm_castps_si128(value);
        const __m128i exponent = _mm_and_si128(bits, _mm_set1_epi32(0x7F800000));
        const __m128i sign = _mm_and_si128(bits, _mm_set1_epi32(static_cast<int>(0x80000000u)));
        __m128i result = _mm_blendv_epi8(bits, sign, _mm_cmpeq_epi32(exponent, _mm_setzero_si128()));
        result = _mm_blendv_epi8(result, _mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF)),
                                 _mm_cmpeq_epi32(exponent, _mm_set1_epi32(0x7F800000)));
        return _mm_castsi128_ps(result);
    }
    // Lanes whose exponent is outside [2, 253] (the range where normalizeFmacResult only reports the sign).
    inline int outOfRangeLanes(__m128 value)
    {
        // Exponents [2, 253] cover magnitudes [0x01000000, 0x7EFFFFFF].
        const __m128i magnitude = _mm_and_si128(_mm_castps_si128(value), _mm_set1_epi32(0x7FFFFFFF));
        const __m128i biased = _mm_add_epi32(magnitude, _mm_set1_epi32(0x7F000000));
        const __m128i bad = _mm_cmpgt_epi32(biased, _mm_set1_epi32(-0x02000001));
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
}

#define VU1_JIT_INLINE inline __attribute__((always_inline))

struct Vu1Jit
{
    using V = VU1Interpreter;

    // ---- lazy commits (generated blocks only) ----
    // Inside a generated block, flag entries and stores are not committed at their ready cycle but when something
    // can observe them: a lower instruction reading the flags or VU memory, PATH1 reading VU memory, a generic
    // call, a full queue, the commit of another pipeline, or the block's exit. They are then applied in issue order,
    // all those ready at the current cycle, which is what the per-cycle commits would have produced by then.
    // m_nextCommitCycle only tracks the other pipelines meanwhile; exit() restores the interpreter's invariant.

    static VU1_JIT_INLINE void applyFlag(V &vu, const V::FlagPipelineEntry &entry)
    {
        if (entry.writesMac)
            vu.m_state.mac = entry.mac;
        if (entry.writesStatus)
        {
            const uint32_t current = entry.status & 0xFu;
            vu.m_state.status = (vu.m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
        }
        if (entry.writesSticky)
            vu.m_state.status = (vu.m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
        if (entry.writesClip)
            vu.m_state.clip = entry.clip;
    }

    // the due entries applied in order, as applyFlag does, with MAC, status and CLIP kept in registers meanwhile
    // (one entry's status read-modify-write no longer waits for the previous entry's store)
    static VU1_JIT_INLINE void flushFlags(V &vu)
    {
        uint32_t count = vu.m_flagCount;
        uint32_t head = vu.m_flagHead;
        if (count == 0u || vu.m_flagPipeline[head].readyCycle > vu.m_cycle)
            return;
        uint32_t mac = vu.m_state.mac, status = vu.m_state.status, clip = vu.m_state.clip, mask = vu.m_flagMask;
        do
        {
            V::FlagPipelineEntry &entry = vu.m_flagPipeline[head];
            if (entry.writesMac)
                mac = entry.mac;
            if (entry.writesStatus)
            {
                const uint32_t current = entry.status & 0xFu;
                status = (status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
            }
            if (entry.writesSticky)
                status = (status & 0x03Fu) | (entry.status & 0xFC0u);
            if (entry.writesClip)
                clip = entry.clip;
            entry.valid = false;
            mask &= ~(1u << head);
            head = (head + 1u) % V::kMaxFlagEntries;
            --count;
        } while (count != 0u && vu.m_flagPipeline[head].readyCycle <= vu.m_cycle);
        vu.m_state.mac = mac;
        vu.m_state.status = status;
        vu.m_state.clip = clip;
        vu.m_flagMask = mask;
        vu.m_flagHead = static_cast<uint8_t>(head);
        vu.m_flagCount = static_cast<uint8_t>(count);
    }

    // ready stores in issue order (all have latency 1, so ready order is issue order)
    static VU1_JIT_INLINE void flushStores(V &vu)
    {
        while (vu.m_storeMask != 0u)
        {
            int best = -1;
            for (uint32_t bits = vu.m_storeMask; bits != 0u; bits &= bits - 1u)
            {
                const int index = __builtin_ctz(bits);
                const V::PendingStore &store = vu.m_storePipeline[index];
                if (store.readyCycle <= vu.m_cycle &&
                    (best < 0 || store.readyCycle < vu.m_storePipeline[best].readyCycle))
                    best = index;
            }
            if (best < 0)
                return;
            V::PendingStore &store = vu.m_storePipeline[best];
            if (vu.m_activeVuData && store.address + 16u <= vu.m_activeVuDataSize)
            {
                uint32_t words[4];
                std::memcpy(words, vu.m_activeVuData + store.address, sizeof(words));
                if (store.laneMask & 0x8u)
                    words[0] = store.words[0];
                if (store.laneMask & 0x4u)
                    words[1] = store.words[1];
                if (store.laneMask & 0x2u)
                    words[2] = store.words[2];
                if (store.laneMask & 0x1u)
                    words[3] = store.words[3];
                std::memcpy(vu.m_activeVuData + store.address, words, sizeof(words));
            }
            store = {};
            vu.m_storeMask &= ~(1u << best);
        }
    }

    // earliest ready cycle of the pipelines committed eagerly (all but flags and stores)
    static VU1_JIT_INLINE uint64_t eagerNext(const V &vu)
    {
        uint64_t next = UINT64_MAX;
        if (vu.m_fdiv.valid)
            next = std::min(next, vu.m_fdiv.readyCycle);
        for (const V::ScalarPipelineEntry &entry : vu.m_efu)
            if (entry.valid)
                next = std::min(next, entry.readyCycle);
        for (uint32_t bits = vu.m_vfMask; bits != 0u; bits &= bits - 1u)
            next = std::min(next, vu.m_vfWritePipeline[__builtin_ctz(bits)].readyCycle);
        for (uint32_t bits = vu.m_viMask; bits != 0u; bits &= bits - 1u)
            next = std::min(next, vu.m_viWritePipeline[__builtin_ctz(bits)].readyCycle);
        for (uint32_t bits = vu.m_accMask; bits != 0u; bits &= bits - 1u)
            next = std::min(next, vu.m_accWritePipeline[__builtin_ctz(bits)].readyCycle);
        return next;
    }

    // a pipeline other than flags/stores is due (or a generic call queued something): commit as the interpreter
    // does, flags first, then the rest
    static __attribute__((noinline)) void commitDue(V &vu)
    {
        flushFlags(vu);
        flushStores(vu);
        vu.commitReadyPipelines();
        vu.m_nextCommitCycle = eagerNext(vu);
    }

    // before a generic instruction (it may read or queue anything)
    static VU1_JIT_INLINE void flushAll(V &vu)
    {
        flushFlags(vu);
        flushStores(vu);
    }

    // leaving the block: overdue entries applied, m_nextCommitCycle covering every pipeline again
    static __attribute__((noinline)) void exit(V &vu)
    {
        flushFlags(vu);
        flushStores(vu);
        uint64_t next = vu.m_nextCommitCycle;
        if (vu.m_flagCount != 0u)
            next = std::min(next, vu.m_flagPipeline[vu.m_flagHead].readyCycle);
        for (uint32_t bits = vu.m_storeMask; bits != 0u; bits &= bits - 1u)
            next = std::min(next, vu.m_storePipeline[__builtin_ctz(bits)].readyCycle);
        vu.m_nextCommitCycle = next;
    }

    // entering the block: overdue entries were committed by the run loop; stop tracking flags and stores
    static VU1_JIT_INLINE void enter(V &vu) { vu.m_nextCommitCycle = eagerNext(vu); }

    // VU1Interpreter::allocFlagEntry without the commit scheduling (lazy)
    static VU1_JIT_INLINE V::FlagPipelineEntry *allocFlag(V &vu)
    {
        if (vu.m_flagCount >= V::kMaxFlagEntries)
        {
            flushFlags(vu);
            if (vu.m_flagCount >= V::kMaxFlagEntries)
                return nullptr;
        }
        const uint32_t slot = (vu.m_flagHead + vu.m_flagCount) % V::kMaxFlagEntries;
        ++vu.m_flagCount;
        vu.m_flagMask |= 1u << slot;
        V::FlagPipelineEntry &entry = vu.m_flagPipeline[slot];
        entry = {};
        entry.valid = true;
        entry.issueCycle = vu.m_cycle;
        entry.readyCycle = vu.m_cycle + V::kFmacLatency;
        return &entry;
    }

    // VU1Interpreter::queueStore without the commit scheduling (lazy)
    static VU1_JIT_INLINE void queueStore(V &vu, uint32_t address, const uint32_t words[4], uint8_t laneMask)
    {
        if (vu.m_storeMask == 0xFFu)
            flushStores(vu);
        for (uint32_t index = 0; index < V::kMaxPendingStores; ++index)
        {
            if ((vu.m_storeMask & (1u << index)) == 0u)
            {
                V::PendingStore &store = vu.m_storePipeline[index];
                store.valid = true;
                vu.m_storeMask |= 1u << index;
                store.readyCycle = vu.m_cycle + 1u;
                store.address = address;
                store.laneMask = laneMask;
                std::copy(words, words + 4, store.words.begin());
                return;
            }
        }
        vu.queueStore(address, words, laneMask); // full: reported as the interpreter does
    }

    // the fast FMAC path (VU1Interpreter::execUpperFast calls it with decoded values, generated blocks with
    // constants): four lanes at once, same results and flags as execUpper; false when an operand or result needs
    // the generic handling (nothing done then).
    // Mode: FlagsInterp (VU1Interpreter, flag entry through allocFlagEntry), FlagsLive (generated block: entry
    // issued at cycle, collecting the sticky bits of the dead entries before it), FlagsDead (generated block: the
    // entry can never be observed before a later one replaces it, only its sticky bits are kept, in stickyAcc).
    enum : int
    {
        FlagsInterp = 0,
        FlagsLive = 2,
        FlagsDead = 3
    };
    enum : uint8_t { NormalVs = 1u, NormalSrc = 2u, NormalAcc = 4u };
    // the loose FMAC (VU1Interpreter::m_loose): the arithmetic of upperFast without its operand and range checks
    template <int Mode, uint8_t NormalInputs>
    static VU1_JIT_INLINE bool upperLoose(V &vu, uint32_t instr, vu1fast::FastKind kind, vu1fast::FastSrc srcKind,
                                          uint8_t bc, bool toAcc, uint8_t dest, uint64_t cycle, uint32_t *stickyAcc)
    {
        using namespace vu1fast;
        const int lanes = kDestLanes[dest];
        // exponent 255 (an ordinary huge value on the VU, Inf/NaN on the host) -> sign | FLT_MAX, as normalizeOperand:
        // a signed minimum bounds the positive values, an unsigned one the negative values (PCSX2's clamp)
        const auto clamp = [](__m128 value)
        {
            __m128i bits = _mm_min_epi32(_mm_castps_si128(value), _mm_set1_epi32(0x7F7FFFFF));
            bits = _mm_min_epu32(bits, _mm_set1_epi32(static_cast<int>(0xFF7FFFFFu)));
            return _mm_castsi128_ps(bits);
        };
        // (operands written by an FMAC of the block, NormalInputs, are finite already)
        __m128 vs = _mm_loadu_ps(vu.m_state.vf[FS(instr)]);
        if (!(NormalInputs & NormalVs))
            vs = clamp(vs);
        __m128 src = srcKind == SrcVt ? _mm_loadu_ps(vu.m_state.vf[FT(instr)])
                                      : _mm_set1_ps(srcKind == SrcBc ? vu.m_state.vf[FT(instr)][bc]
                                                    : srcKind == SrcQ ? vu.m_state.q : vu.m_state.i);
        if (!(NormalInputs & NormalSrc))
            src = clamp(src);
        __m128 acc = _mm_setzero_ps();
        if (kind == FastMadd || kind == FastMsub)
        {
            acc = _mm_loadu_ps(vu.m_state.acc);
            if (!(NormalInputs & NormalAcc))
                acc = clamp(acc);
        }
        __m128 result;
        switch (kind)
        {
        case FastAdd: result = _mm_add_ps(vs, src); break;
        case FastSub: result = _mm_sub_ps(vs, src); break;
        case FastMul: result = _mm_mul_ps(vs, src); break;
        case FastMadd: result = _mm_fmadd_ps(vs, src, acc); break;
        case FastMsub: result = _mm_fnmadd_ps(vs, src, acc); break;
        case FastMax: result = _mm_max_ps(vs, src); break;
        default: result = _mm_min_ps(vs, src); break;
        }
        float *target = toAcc ? vu.m_state.acc : vu.m_state.vf[FD(instr)];
        const __m128 laneMask = _mm_castsi128_ps(_mm_set_epi32((lanes & 8) ? -1 : 0, (lanes & 4) ? -1 : 0,
                                                               (lanes & 2) ? -1 : 0, (lanes & 1) ? -1 : 0));
        _mm_storeu_ps(target, _mm_blendv_ps(_mm_loadu_ps(target), result, laneMask));
        if (kind == FastMax || kind == FastMini)
            return true;
        const int zeroLanes = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(
                                  _mm_and_si128(_mm_castps_si128(result), _mm_set1_epi32(0x7FFFFFFF)), _mm_setzero_si128()))) & lanes;
        const int signLanes = _mm_movemask_ps(result) & lanes;
        // MAC only (Buzz's microcode reads MAC, never the status), unless no reader can see it before the next one
        if (Mode == FlagsLive)
        {
            const uint32_t slot = vu.m_macHead++ & 3u;
            if (vu.m_macReady[slot] <= cycle) // replaced while due (four younger writers pending): MAC holds it now
            {
                if (vu.m_flagCount != 0u)
                {
                    vu.m_cycle = cycle; // the ring's older entries first
                    flushFlags(vu);
                }
                vu.m_state.mac = vu.m_macValue[slot];
            }
            vu.m_macReady[slot] = cycle + V::kFmacLatency;
            vu.m_macValue[slot] = static_cast<uint16_t>(kDestLanes[zeroLanes] | (kDestLanes[signLanes] << 4));
        }
        return true;
    }
    // loose mode: MAC as a reader at cycle sees it (after the ring's due entries, which are older)
    static VU1_JIT_INLINE void applyMac(V &vu, uint64_t cycle)
    {
        for (uint32_t k = 1; k <= 4u; ++k)
        {
            const uint32_t slot = (vu.m_macHead - k) & 3u;
            if (vu.m_macReady[slot] <= cycle)
            {
                vu.m_state.mac = vu.m_macValue[slot];
                return;
            }
        }
    }
    // loose mode: the MAC history back into the flag ring (due values applied, pending ones queued), before code
    // that uses the ring itself
    static __attribute__((noinline)) void materializeMacSlow(V &vu, uint64_t cycle)
    {
        vu.m_cycle = cycle;
        flushFlags(vu);
        applyMac(vu, cycle);
        for (uint32_t k = 4; k >= 1u; --k)
        {
            const uint32_t slot = (vu.m_macHead - k) & 3u;
            const uint64_t ready = vu.m_macReady[slot];
            if (ready != UINT64_MAX && ready > cycle)
                if (V::FlagPipelineEntry *entry = allocFlagAt(vu, ready - V::kFmacLatency))
                {
                    entry->mac = vu.m_macValue[slot];
                    entry->writesMac = true;
                }
            vu.m_macReady[slot] = UINT64_MAX;
        }
        vu.m_cycle = cycle;
    }
    static VU1_JIT_INLINE void materializeMac(V &vu, uint64_t cycle)
    {
        if (vu.m_macReady[(vu.m_macHead - 1u) & 3u] != UINT64_MAX)
            materializeMacSlow(vu, cycle);
    }
    template <int Mode, uint8_t NormalInputs = 0u>
    static VU1_JIT_INLINE bool upperFast(V &vu, uint32_t instr, uint8_t kindValue, uint8_t srcValue, uint8_t bc,
                                         bool toAcc, uint64_t cycle = 0, uint32_t *stickyAcc = nullptr)
    {
        using namespace vu1fast;
        vu.m_currentUpperInstruction = instr;
        const FastKind kind = static_cast<FastKind>(kindValue);
        const FastSrc srcKind = static_cast<FastSrc>(srcValue);
        const uint8_t dest = DEST(instr);
        if (dest == 0u)
            return true;
        if (Mode != FlagsInterp && vu.m_loose)
            return upperLoose<Mode, NormalInputs>(vu, instr, kind, srcKind, bc, toAcc, dest, cycle, stickyAcc);
        const int lanes = kDestLanes[dest];
        __m128 vs = _mm_loadu_ps(vu.m_state.vf[FS(instr)]);
        if (!(NormalInputs & NormalVs))
            vs = normalizeLanes(vs); // as execUpper does first (a no-op on normal values and zeros)
        __m128 src;
        if (srcKind == SrcVt)
        {
            src = _mm_loadu_ps(vu.m_state.vf[FT(instr)]);
            if (!(NormalInputs & NormalSrc))
                src = normalizeLanes(src);
        }
        else
        {
            float scalar = srcKind == SrcBc ? vu.m_state.vf[FT(instr)][bc] : srcKind == SrcQ ? vu.m_state.q : vu.m_state.i;
            if (!(NormalInputs & NormalSrc) && abnormalScalar(scalar))
                scalar = vu.normalizeOperand(scalar);
            src = _mm_set1_ps(scalar);
        }
        __m128 acc = _mm_setzero_ps();
        const bool productSum = kind == FastMadd || kind == FastMsub;
        if (productSum)
        {
            acc = _mm_loadu_ps(vu.m_state.acc);
            if (!(NormalInputs & NormalAcc))
                acc = normalizeLanes(acc);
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
        float *target = toAcc ? vu.m_state.acc : vu.m_state.vf[FD(instr)];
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
        int zeroOperand = 0; // lanes where vs*src is exactly zero: only needed below
        if (bad != 0 || productSum)
            zeroOperand = (zeroMask(vs) | zeroMask(src)) & lanes;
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
                // fused acc +- vs*src is correctly rounded: zero means exact zero when every nonzero exact value
                // is >= 2^-149, i.e. the product's ulp is (biased exponent sum >= 151) or the product is 0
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
            if (Mode != FlagsInterp)
                beforeGenericFlags(vu, cycle, *stickyAcc); // the generic code allocates through allocFlagEntry
            if (toAcc)
                vu.applyFmacDestAcc(out, dest);
            else
                vu.applyFmacDest(target, out, dest);
            return true;
        }
        // MAC: Z bits 0-3 and S bits 4-7 with x in bit 3 (kDestLanes maps the movemask order both ways)
        const int signLanes = _mm_movemask_ps(result) & lanes;
        const uint32_t current = (zeroLanes != 0 ? 0x1u : 0u) | (signLanes != 0 ? 0x2u : 0u);
        if (Mode == FlagsDead)
        {
            *stickyAcc |= current | extraSticky;
            _mm_storeu_ps(target, _mm_blendv_ps(_mm_loadu_ps(target), result, laneMask));
            return true;
        }
        V::FlagPipelineEntry *entry = Mode == FlagsInterp ? vu.allocFlagEntry() : allocFlagAt(vu, cycle);
        if (!entry)
        {
            vu.reportReservedInstruction(true, 0xFFFFFFFFu);
            return true;
        }
        entry->mac = static_cast<uint32_t>(kDestLanes[zeroLanes]) | (static_cast<uint32_t>(kDestLanes[signLanes]) << 4);
        entry->status = current;
        entry->extraSticky = extraSticky;
        if (Mode == FlagsLive)
        {
            entry->extraSticky |= *stickyAcc;
            *stickyAcc = 0u;
        }
        entry->writesMac = true;
        entry->writesStatus = true;
        _mm_storeu_ps(target, _mm_blendv_ps(_mm_loadu_ps(target), result, laneMask));
        return true;
    }

    // ---- register-timed blocks (tools/vu1recomp) ----
    // A generated block keeps its issue cycles in locals (offsets from the entry cycle c0): each pair issues at
    // max(previous + 1, its operands' ready offsets), the operands written earlier in the block resolved at
    // generation time, the others read once at entry from m_vfReady/m_viReady/m_accReady. The tables, m_cycle and
    // the pc are written back at exit; the ticks in between only advance PATH1. Stores are written at issue (they
    // are only read from the next cycle on: by a later pair or by PATH1 after the tick), flag entries go to the ring
    // with their issue cycle and are applied lazily as above; FDIV/EFU commit when something reads Q, P or the
    // status. A block runs whole: it is only entered when its worst case fits in the time slice.

    static VU1_JIT_INLINE int64_t rel(uint64_t ready, uint64_t c0) { return static_cast<int64_t>(ready - c0); }

    // max over lanes of a VF register's ready cycle, relative to c0
    static VU1_JIT_INLINE int64_t vfLate(const V &vu, uint8_t reg, uint8_t lanes, uint64_t c0)
    {
        if (vu.m_vfRegReady[reg] <= c0)
            return 0;
        const auto &l = vu.m_vfReady[reg];
        uint64_t ready = c0;
        if (lanes & 0x8u)
            ready = std::max(ready, l[0]);
        if (lanes & 0x4u)
            ready = std::max(ready, l[1]);
        if (lanes & 0x2u)
            ready = std::max(ready, l[2]);
        if (lanes & 0x1u)
            ready = std::max(ready, l[3]);
        return rel(ready, c0);
    }
    static VU1_JIT_INLINE int64_t accLate(const V &vu, uint8_t lanes, uint64_t c0)
    {
        uint64_t ready = c0;
        if (lanes & 0x8u)
            ready = std::max(ready, vu.m_accReady[0]);
        if (lanes & 0x4u)
            ready = std::max(ready, vu.m_accReady[1]);
        if (lanes & 0x2u)
            ready = std::max(ready, vu.m_accReady[2]);
        if (lanes & 0x1u)
            ready = std::max(ready, vu.m_accReady[3]);
        return rel(ready, c0);
    }
    static VU1_JIT_INLINE int64_t waitPLate(const V &vu, uint64_t c0)
    {
        uint64_t ready = c0;
        for (const V::ScalarPipelineEntry &entry : vu.m_efu)
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
        return rel(ready, c0);
    }

    // The regular instruction path keeps PATH1 current. During an idle span
    // its source memory is unchanged, so qwords can be copied together.
    static VU1_JIT_INLINE void ticks(V &vu, uint64_t cycle, int64_t n)
    {
        if (vu.m_xgkick.active)
        {
            if (n > 1 && vu.m_xgkickEvents)
            {
                vu.m_xgkick.progressCycle = cycle - n;
                vu.advanceXgkickTo(cycle);
                return;
            }
            for (int64_t i = 0; i < n && vu.m_xgkick.active; ++i)
                vu.progressXgkick();
        }
    }
    static VU1_JIT_INLINE void prepareKick(V &vu, uint64_t cycle)
    {
        vu.m_xgkick.progressCycle = cycle;
        const uint32_t qwords = vu.m_xgkick.currentTagEnd == 0u ? 1u :
            (vu.m_xgkick.currentTagEnd - vu.m_xgkick.copiedBytes) / 16u;
        vu.m_xgkick.nextEventCycle = cycle + qwords * 2ull - vu.m_xgkick.cycleCredit;
    }
    // XGKICK cannot issue while PATH1 is busy. No pair executes while waiting.
    static VU1_JIT_INLINE void waitXgkick(V &vu, uint64_t c0, int64_t &o)
    {
        if (vu.m_xgkickEvents && vu.m_xgkick.active)
            prepareKick(vu, c0 + o);
        while (vu.m_xgkick.active)
        {
            if (vu.m_xgkickEvents)
            {
                o = static_cast<int64_t>(vu.m_xgkick.nextEventCycle - c0);
                vu.advanceXgkickTo(c0 + o);
            }
            else
            {
                ++o;
                vu.progressXgkick();
            }
        }
    }

    // flag entry issued at cycle (no commit scheduling: lazy)
    static VU1_JIT_INLINE V::FlagPipelineEntry *allocFlagAt(V &vu, uint64_t cycle)
    {
        if (vu.m_flagCount >= V::kMaxFlagEntries)
        {
            vu.m_cycle = cycle;
            flushFlags(vu);
            if (vu.m_flagCount >= V::kMaxFlagEntries)
                return nullptr;
        }
        const uint32_t slot = (vu.m_flagHead + vu.m_flagCount) % V::kMaxFlagEntries;
        ++vu.m_flagCount;
        vu.m_flagMask |= 1u << slot;
        V::FlagPipelineEntry &entry = vu.m_flagPipeline[slot];
        entry.readyCycle = cycle + V::kFmacLatency;
        entry.issueCycle = cycle;
        entry.mac = 0u;
        entry.status = 0u;
        entry.extraSticky = 0u;
        entry.clip = 0u;
        entry.valid = true;
        entry.writesMac = false;
        entry.writesStatus = false;
        entry.writesSticky = false;
        entry.writesClip = false;
        return &entry;
    }

    // before generic code that allocates flag entries itself (allocFlagEntry at m_cycle): the dead entries' sticky
    // bits go first, in an entry of the same cycle (its current bits are replaced by the next entry's at once)
    static VU1_JIT_INLINE void beforeGenericFlags(V &vu, uint64_t cycle, uint32_t &stickyAcc)
    {
        materializeMac(vu, cycle);
        vu.m_cycle = cycle;
        flushFlags(vu);
        if (stickyAcc != 0u)
        {
            if (V::FlagPipelineEntry *entry = allocFlagAt(vu, cycle))
            {
                entry->extraSticky = stickyAcc;
                entry->writesStatus = true;
            }
            stickyAcc = 0u;
        }
    }
    static VU1_JIT_INLINE void upperGenericAt(V &vu, uint32_t upper, uint64_t cycle, uint32_t &stickyAcc)
    {
        beforeGenericFlags(vu, cycle, stickyAcc);
        vu.execUpper(upper);
    }
    // a generic lower instruction at cycle: everything due by then is committed first (it may read Q, P, flags)
    static VU1_JIT_INLINE void lowerGenericAt(V &vu, Vu1BlockCtx &c, uint32_t lower, uint32_t upper, uint64_t cycle,
                                              uint32_t pc)
    {
        materializeMac(vu, cycle);
        vu.m_cycle = cycle;
        vu.m_state.pc = pc;
        commitDue(vu);
        vu.execLower(lower, c.vuData, c.dataSize, *c.gs, c.memory, upper);
    }
    // A lower instruction at cycle that reads only VF/VI registers, Q or the flags. lowerGenericAt commits every
    // pipeline first; m_nextCommitCycle bounds the eager ones (FDIV, EFU, VF/VI/ACC writes) from below, so when it
    // is later than cycle only flag entries and stores can be due. Stores are not read here, and flag entries are
    // applied in order whenever they are flushed: their MAC, CLIP and status bits do not overlap FDIV's D/I bits.
    static VU1_JIT_INLINE void commitEagerAt(V &vu, uint64_t cycle)
    {
        vu.m_cycle = cycle;
        if (vu.m_nextCommitCycle <= cycle && !commitFdivOnly(vu, cycle))
            commitDue(vu);
    }
    // the flag registers as a reader at cycle sees them
    static VU1_JIT_INLINE void flagsAt(V &vu, uint64_t cycle)
    {
        commitEagerAt(vu, cycle);
        flushFlags(vu);
    }
    // FDIV is often the only eager pipeline in use (a DIV or RSQRT a vertex): its result is then committed alone,
    // as commitReadyPipelines would, and the bound becomes exact again
    static VU1_JIT_INLINE bool fdivOnly(const V &vu)
    {
        return (vu.m_vfMask | vu.m_viMask | vu.m_accMask) == 0u && !vu.m_efu[0].valid && !vu.m_efu[1].valid;
    }
    static VU1_JIT_INLINE bool commitFdivOnly(V &vu, uint64_t cycle)
    {
        if (!fdivOnly(vu))
            return false;
        commitQ(vu, cycle);
        vu.m_nextCommitCycle = vu.m_fdiv.valid ? vu.m_fdiv.readyCycle : UINT64_MAX;
        return true;
    }
    // FCEQ, FCAND, FCOR, FCGET, FSEQ, FSAND, FSOR, FMEQ, FMAND, FMOR as execLower does them
    static VU1_JIT_INLINE void flagReadAt(V &vu, uint32_t instr, uint64_t cycle)
    {
        flagsAt(vu, cycle);
        applyMac(vu, cycle);
        const uint8_t it = VIT(instr), is = VIS(instr);
        const uint32_t imm24 = instr & 0xFFFFFFu;
        const uint32_t imm12 = (((instr >> 21) & 0x1u) << 11) | (instr & 0x7FFu);
        const uint32_t status = vu.m_state.status & 0xFFFu;
        switch ((instr >> 25) & 0x7Fu)
        {
        case 0x10: vu.m_state.vi[1] = (vu.m_state.clip & 0xFFFFFFu) == imm24 ? 1 : 0; break;
        case 0x12: vu.m_state.vi[1] = (vu.m_state.clip & imm24) != 0u ? 1 : 0; break;
        case 0x13: vu.m_state.vi[1] = (vu.m_state.clip | imm24) == 0xFFFFFFu ? 1 : 0; break;
        case 0x14: if (it != 0) vu.m_state.vi[it] = status == imm12 ? 1 : 0; break;
        case 0x16: if (it != 0) vu.m_state.vi[it] = static_cast<int32_t>(status & imm12); break;
        case 0x17: if (it != 0) vu.m_state.vi[it] = static_cast<int32_t>(status | imm12); break;
        case 0x18:
            if (it != 0)
                vu.m_state.vi[it] = (vu.m_state.mac & 0xFFFFu) == static_cast<uint16_t>(vu.m_state.vi[is]) ? 1 : 0;
            break;
        case 0x1A:
            if (it != 0)
                vu.m_state.vi[it] = static_cast<int32_t>(vu.m_state.mac & static_cast<uint16_t>(vu.m_state.vi[is]));
            break;
        case 0x1B:
            if (it != 0)
                vu.m_state.vi[it] = static_cast<int32_t>(vu.m_state.mac | static_cast<uint16_t>(vu.m_state.vi[is]));
            break;
        case 0x1C: if (it != 0) vu.m_state.vi[it] = static_cast<int32_t>(vu.m_state.clip & 0x0FFFu); break;
        default: break;
        }
    }
    // DIV, SQRT, RSQRT as execLower does them, issued at cycle
    static VU1_JIT_INLINE void divAt(V &vu, uint8_t vfS, uint8_t fsf, uint8_t vfT, uint8_t ftf, uint64_t cycle)
    {
        commitEagerAt(vu, cycle);
        const float num = vu.normalizeOperand(vu.m_state.vf[vfS][fsf]);
        const float den = vu.normalizeOperand(vu.m_state.vf[vfT][ftf]);
        uint32_t statusDi = 0u;
        float result;
        if (den == 0.0f)
        {
            statusDi = num == 0.0f ? 0x10u : 0x20u;
            result = std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max()
                                                            : std::numeric_limits<float>::max();
        }
        else
            result = num / den;
        uint32_t ignoredFlags = 0u;
        result = vu.normalizeResult(result, ignoredFlags);
        vu.queueQ(result, 7u, statusDi);
    }
    static VU1_JIT_INLINE void sqrtAt(V &vu, uint8_t vfT, uint8_t ftf, uint64_t cycle)
    {
        commitEagerAt(vu, cycle);
        const float val = vu.normalizeOperand(vu.m_state.vf[vfT][ftf]);
        vu.queueQ(std::sqrt(std::fabs(val)), 7u, val < 0.0f ? 0x10u : 0u);
    }
    static VU1_JIT_INLINE void rsqrtAt(V &vu, uint8_t vfS, uint8_t fsf, uint8_t vfT, uint8_t ftf, uint64_t cycle)
    {
        commitEagerAt(vu, cycle);
        const float num = vu.normalizeOperand(vu.m_state.vf[vfS][fsf]);
        const float radicand = vu.normalizeOperand(vu.m_state.vf[vfT][ftf]);
        const float den = std::sqrt(std::fabs(radicand));
        uint32_t statusDi = radicand < 0.0f ? 0x10u : 0u;
        float result;
        if (den != 0.0f)
            result = num / den;
        else
        {
            statusDi = num == 0.0f ? 0x10u : 0x20u;
            result = std::signbit(num) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        }
        uint32_t ignoredFlags = 0u;
        result = vu.normalizeResult(result, ignoredFlags);
        vu.queueQ(result, 13u, statusDi);
    }

    // CLIP as execUpper does it, its entry issued at cycle. It writes no MAC or status, so the sticky bits of the
    // dead FMAC entries before it stay in stickyAcc for the next FMAC entry.
    static VU1_JIT_INLINE void clipAt(V &vu, uint32_t instr, uint64_t cycle)
    {
        vu.m_currentUpperInstruction = instr;
        uint32_t wBits;
        std::memcpy(&wBits, &vu.m_state.vf[FT(instr)][3], sizeof(wBits));
        const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
        int32_t bits[3];
        std::memcpy(bits, vu.m_state.vf[FS(instr)], sizeof(bits));
        uint32_t flags = 0u;
        for (int c = 0; c < 3; ++c)
        {
            if (bits[c] > limit)
                flags |= 1u << (2 * c);
            if (static_cast<int32_t>(static_cast<uint32_t>(bits[c]) ^ 0x80000000u) > limit)
                flags |= 2u << (2 * c);
        }
        vu.m_workingClip = ((vu.m_workingClip << 6) | flags) & 0xFFFFFFu;
        if (V::FlagPipelineEntry *entry = allocFlagAt(vu, cycle))
        {
            entry->clip = vu.m_workingClip;
            entry->writesClip = true;
        }
        else
            vu.reportReservedInstruction(true, 0xFFFFFFFDu);
    }

    // ITOF0/4/12/15 and FTOI0/4/12/15 as execUpper does them; they write no flags, so the sticky bits of earlier dead
    // FMAC entries stay in stickyAcc for the next FMAC entry
    static VU1_JIT_INLINE void itof(V &vu, uint32_t instr)
    {
        static constexpr float kScale[4] = {1.0f, 1.0f / 16.0f, 1.0f / 4096.0f, 1.0f / 32768.0f};
        vu.m_currentUpperInstruction = instr;
        const uint8_t dest = DEST(instr);
        // int -> float rounds in the VU rounding mode as static_cast does; the power-of-two scaling is exact
        const __m128 value = _mm_mul_ps(_mm_cvtepi32_ps(_mm_loadu_si128(reinterpret_cast<const __m128i *>(vu.m_state.vf[FS(instr)]))),
                                        _mm_set1_ps(kScale[instr & 3u]));
        const __m128 laneMask = _mm_castsi128_ps(_mm_set_epi32((dest & 1) ? -1 : 0, (dest & 2) ? -1 : 0,
                                                               (dest & 4) ? -1 : 0, (dest & 8) ? -1 : 0));
        float *target = vu.m_state.vf[FT(instr)];
        _mm_storeu_ps(target, _mm_blendv_ps(_mm_loadu_ps(target), value, laneMask));
    }
    static VU1_JIT_INLINE void ftoi(V &vu, uint32_t instr)
    {
        static constexpr double kScale[4] = {1.0, 16.0, 4096.0, 32768.0};
        vu.m_currentUpperInstruction = instr;
        const uint8_t dest = DEST(instr);
        const double scale = kScale[instr & 3u];
        float result[4];
        for (int c = 0; c < 4; ++c)
        {
            const double scaled = static_cast<double>(vu.normalizeOperand(vu.m_state.vf[FS(instr)][c])) * scale;
            const int32_t iv = scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()) ? std::numeric_limits<int32_t>::max()
                             : scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()) ? std::numeric_limits<int32_t>::min()
                                                                                                  : static_cast<int32_t>(scaled);
            std::memcpy(&result[c], &iv, 4);
        }
        float *target = vu.m_state.vf[FT(instr)];
        if (dest & 0x8u) target[0] = result[0];
        if (dest & 0x4u) target[1] = result[1];
        if (dest & 0x2u) target[2] = result[2];
        if (dest & 0x1u) target[3] = result[3];
    }

    // an upper instruction reading Q at cycle: FDIV's result is visible from its ready cycle on
    static VU1_JIT_INLINE void commitQ(V &vu, uint64_t cycle)
    {
        if (vu.m_fdiv.valid && vu.m_fdiv.readyCycle <= cycle)
        {
            vu.m_state.q = vu.m_fdiv.value;
            const uint32_t currentDi = vu.m_fdiv.statusDi & 0x30u;
            vu.m_state.status = (vu.m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
            vu.m_fdiv = {};
        }
    }

    // stores written at issue
    static VU1_JIT_INLINE void storeNow(Vu1BlockCtx &c, const float *src, uint8_t dest, uint32_t qword)
    {
        uint32_t addr = qword * 16u;
        addr &= (c.dataSize - 1);
        if (addr + 16 <= c.dataSize)
        {
            uint32_t words[4];
            std::memcpy(words, c.vuData + addr, sizeof(words));
            if (dest & 0x8u)
                std::memcpy(&words[0], &src[0], 4);
            if (dest & 0x4u)
                std::memcpy(&words[1], &src[1], 4);
            if (dest & 0x2u)
                std::memcpy(&words[2], &src[2], 4);
            if (dest & 0x1u)
                std::memcpy(&words[3], &src[3], 4);
            std::memcpy(c.vuData + addr, words, sizeof(words));
        }
    }
    static VU1_JIT_INLINE void storeViNow(V &vu, Vu1BlockCtx &c, uint8_t viT, uint8_t dest, uint32_t qword)
    {
        uint32_t addr = qword * 16u;
        addr &= (c.dataSize - 1);
        if (addr + 16 <= c.dataSize)
        {
            const uint32_t val = static_cast<uint32_t>(static_cast<uint16_t>(vu.m_state.vi[viT] & 0xFFFF));
            uint32_t words[4];
            std::memcpy(words, c.vuData + addr, sizeof(words));
            if (dest & 0x8u)
                words[0] = val;
            if (dest & 0x4u)
                words[1] = val;
            if (dest & 0x2u)
                words[2] = val;
            if (dest & 0x1u)
                words[3] = val;
            std::memcpy(c.vuData + addr, words, sizeof(words));
        }
    }
    static VU1_JIT_INLINE void loadNow(V &vu, Vu1BlockCtx &c, uint8_t vfT, uint8_t dest, uint32_t qword)
    {
        uint32_t addr = qword * 16u;
        addr &= (c.dataSize - 1);
        if (addr + 16 <= c.dataSize)
        {
            float tmp[4];
            std::memcpy(tmp, c.vuData + addr, 16);
            applyDest(vu.m_state.vf[vfT], tmp, dest);
        }
    }
    static VU1_JIT_INLINE void ilwNow(V &vu, Vu1BlockCtx &c, uint8_t viT, uint8_t dest, uint32_t qword)
    {
        uint32_t addr = qword * 16u;
        addr &= (c.dataSize - 1);
        if (addr + 16 <= c.dataSize)
        {
            uint32_t v;
            std::memcpy(&v, c.vuData + addr + loadComponent(dest) * 4, 4);
            if (viT != 0)
                vu.m_state.vi[viT] = static_cast<int32_t>(static_cast<int16_t>(v & 0xFFFF));
        }
    }
    static VU1_JIT_INLINE uint32_t qwordAt(const V &vu, uint8_t vi, int16_t imm)
    {
        return static_cast<uint32_t>(static_cast<int32_t>(vu.m_state.vi[vi] + imm));
    }
    static VU1_JIT_INLINE uint32_t qwordOf(const V &vu, uint8_t vi)
    {
        return static_cast<uint32_t>(static_cast<uint16_t>(vu.m_state.vi[vi]));
    }
    static VU1_JIT_INLINE void viInc(V &vu, uint8_t vi, int delta)
    {
        if (vi != 0)
            vu.m_state.vi[vi] = static_cast<int16_t>(vu.m_state.vi[vi] + delta);
    }

    // entering: the run loop committed what was due; stores never stay pending past their cycle
    static VU1_JIT_INLINE void enterR(V &vu)
    {
        if (vu.m_storeMask != 0u)
            flushStores(vu);
    }
    // leaving a block for the next one of the chain (VU1Interpreter::run calls exitR when the chain stops): the
    // state stays as lazy as between two pairs of a block, which every block handles (flag entries applied when
    // read, FDIV/EFU results committed by their readers, m_nextCommitCycle a lower bound of FDIV and EFU only)
    static VU1_JIT_INLINE void leaveR(V &vu, uint64_t cycle)
    {
        vu.m_cycle = cycle;
        vu.m_state.cycles = cycle;
    }
    // leaving at cycle: m_cycle, overdue flag entries, the commit schedule
    static VU1_JIT_INLINE void exitR(V &vu, uint64_t cycle)
    {
        materializeMac(vu, cycle);
        vu.m_cycle = cycle;
        vu.m_state.cycles = cycle;
        flushFlags(vu);
        uint64_t next;
        if (fdivOnly(vu))
        {
            commitQ(vu, cycle);
            next = vu.m_fdiv.valid ? vu.m_fdiv.readyCycle : UINT64_MAX;
        }
        else
        {
            if (eagerNext(vu) <= cycle) // FDIV/EFU results due by now, as the per-cycle commits would have done
                commitDue(vu);
            next = eagerNext(vu);
        }
        if (vu.m_flagCount != 0u)
            next = std::min(next, vu.m_flagPipeline[vu.m_flagHead].readyCycle);
        for (uint32_t bits = vu.m_storeMask; bits != 0u; bits &= bits - 1u)
            next = std::min(next, vu.m_storePipeline[__builtin_ctz(bits)].readyCycle);
        vu.m_nextCommitCycle = next;
    }
    static VU1_JIT_INLINE void setVfReady(V &vu, uint8_t reg, uint8_t lanes, uint64_t ready)
    {
        setVf(vu, reg, lanes, ready);
    }

    // ---- the run loop's per-pair steps ----

    // stall until the pair's operands are ready (VU1Interpreter::run); false: the time slice ended
    template <class Ready>
    static VU1_JIT_INLINE bool stall(V &vu, Vu1BlockCtx &c, uint64_t readyCycle, Ready ready)
    {
        while (readyCycle > vu.m_cycle)
        {
            if (readyCycle >= c.budgetEnd)
            {
                advanceTo(vu, c.budgetEnd);
                break;
            }
            advanceTo(vu, readyCycle);
            readyCycle = ready();
        }
        return vu.m_cycle < c.budgetEnd;
    }

    static VU1_JIT_INLINE void tick(V &vu)
    {
        ++vu.m_cycle;
        vu.m_state.cycles = vu.m_cycle;
        if (vu.m_cycle >= vu.m_nextCommitCycle)
            commitDue(vu);
        if (vu.m_xgkick.active)
        {
            flushStores(vu); // PATH1 reads VU memory after this cycle's commits
            vu.progressXgkick();
        }
    }

    // advanceTo for the stall loop: the same cycles through tick
    static VU1_JIT_INLINE void advanceTo(V &vu, uint64_t target)
    {
        while (vu.m_cycle < target)
            tick(vu);
    }

    static VU1_JIT_INLINE void branchStep(V &vu)
    {
        if (vu.m_state.branchPending)
        {
            if (vu.m_state.branchDelay == 0u)
            {
                vu.m_state.pc = vu.m_state.branchTarget & 0x3FFFu;
                vu.m_state.branchPending = false;
            }
            else
                --vu.m_state.branchDelay;
        }
    }

    static VU1_JIT_INLINE void resetZero(V &vu)
    {
        vu.m_state.vf[0][0] = 0.0f;
        vu.m_state.vf[0][1] = 0.0f;
        vu.m_state.vf[0][2] = 0.0f;
        vu.m_state.vf[0][3] = 1.0f;
        vu.m_state.vi[0] = 0;
    }

    static VU1_JIT_INLINE void setVf(V &vu, uint8_t reg, uint8_t lanes, uint64_t ready)
    {
        if (lanes & 0x8u)
            vu.m_vfReady[reg][0] = ready;
        if (lanes & 0x4u)
            vu.m_vfReady[reg][1] = ready;
        if (lanes & 0x2u)
            vu.m_vfReady[reg][2] = ready;
        if (lanes & 0x1u)
            vu.m_vfReady[reg][3] = ready;
        vu.m_vfRegReady[reg] = std::max(vu.m_vfRegReady[reg], ready);
    }

    static VU1_JIT_INLINE uint64_t vfReady(const V &vu, uint8_t reg, uint8_t lanes, uint64_t ready)
    {
        if (vu.m_vfRegReady[reg] <= ready)
            return ready;
        const auto &l = vu.m_vfReady[reg];
        if (lanes & 0x8u)
            ready = std::max(ready, l[0]);
        if (lanes & 0x4u)
            ready = std::max(ready, l[1]);
        if (lanes & 0x2u)
            ready = std::max(ready, l[2]);
        if (lanes & 0x1u)
            ready = std::max(ready, l[3]);
        return ready;
    }

    static VU1_JIT_INLINE uint64_t accReady(const V &vu, uint8_t lanes, uint64_t ready)
    {
        if (lanes & 0x8u)
            ready = std::max(ready, vu.m_accReady[0]);
        if (lanes & 0x4u)
            ready = std::max(ready, vu.m_accReady[1]);
        if (lanes & 0x2u)
            ready = std::max(ready, vu.m_accReady[2]);
        if (lanes & 0x1u)
            ready = std::max(ready, vu.m_accReady[3]);
        return ready;
    }

    static VU1_JIT_INLINE uint64_t waitP(const V &vu, uint64_t ready)
    {
        for (const V::ScalarPipelineEntry &entry : vu.m_efu)
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
        return ready;
    }

    // ---- lower instructions (same code as VU1Interpreter::execLower, operands fixed) ----

    static VU1_JIT_INLINE void applyDest(float *dst, const float *src, uint8_t dest)
    {
        if (dest & 0x8u)
            dst[0] = src[0];
        if (dest & 0x4u)
            dst[1] = src[1];
        if (dest & 0x2u)
            dst[2] = src[2];
        if (dest & 0x1u)
            dst[3] = src[3];
    }

    static VU1_JIT_INLINE void loadQ(V &vu, Vu1BlockCtx &c, uint8_t vfT, uint8_t dest, uint32_t qword)
    {
        flushStores(vu);
        uint32_t addr = qword * 16u;
        addr &= (c.dataSize - 1);
        if (addr + 16 <= c.dataSize)
        {
            float tmp[4];
            std::memcpy(tmp, c.vuData + addr, 16);
            applyDest(vu.m_state.vf[vfT], tmp, dest);
        }
    }
    static VU1_JIT_INLINE void storeQ(V &vu, Vu1BlockCtx &c, uint8_t vfS, uint8_t dest, uint32_t qword)
    {
        uint32_t addr = qword * 16u;
        addr &= (c.dataSize - 1);
        if (addr + 16 <= c.dataSize)
        {
            uint32_t words[4];
            std::memcpy(words, vu.m_state.vf[vfS], sizeof(words));
            queueStore(vu, addr, words, dest);
        }
    }
    // LQ / SQ: the address is (VI + imm) as a 32-bit value, in qwords
    static VU1_JIT_INLINE void lq(V &vu, Vu1BlockCtx &c, uint8_t vfT, uint8_t viS, uint8_t dest, int16_t imm)
    {
        loadQ(vu, c, vfT, dest, static_cast<uint32_t>(static_cast<int32_t>(vu.m_state.vi[viS] + imm)));
    }
    static VU1_JIT_INLINE void sq(V &vu, Vu1BlockCtx &c, uint8_t vfS, uint8_t viT, uint8_t dest, int16_t imm)
    {
        storeQ(vu, c, vfS, dest, static_cast<uint32_t>(static_cast<int32_t>(vu.m_state.vi[viT] + imm)));
    }
    static VU1_JIT_INLINE void lqi(V &vu, Vu1BlockCtx &c, uint8_t vfT, uint8_t viS, uint8_t dest)
    {
        loadQ(vu, c, vfT, dest, static_cast<uint32_t>(static_cast<uint16_t>(vu.m_state.vi[viS])));
        if (viS != 0)
            vu.m_state.vi[viS] = static_cast<int16_t>(vu.m_state.vi[viS] + 1);
    }
    static VU1_JIT_INLINE void sqi(V &vu, Vu1BlockCtx &c, uint8_t vfS, uint8_t viT, uint8_t dest)
    {
        storeQ(vu, c, vfS, dest, static_cast<uint32_t>(static_cast<uint16_t>(vu.m_state.vi[viT])));
        if (viT != 0)
            vu.m_state.vi[viT] = static_cast<int16_t>(vu.m_state.vi[viT] + 1);
    }
    static VU1_JIT_INLINE void lqd(V &vu, Vu1BlockCtx &c, uint8_t vfT, uint8_t viS, uint8_t dest)
    {
        if (viS != 0)
            vu.m_state.vi[viS] = static_cast<int16_t>(vu.m_state.vi[viS] - 1);
        loadQ(vu, c, vfT, dest, static_cast<uint32_t>(static_cast<uint16_t>(vu.m_state.vi[viS])));
    }
    static VU1_JIT_INLINE void sqd(V &vu, Vu1BlockCtx &c, uint8_t vfS, uint8_t viT, uint8_t dest)
    {
        if (viT != 0)
            vu.m_state.vi[viT] = static_cast<int16_t>(vu.m_state.vi[viT] - 1);
        storeQ(vu, c, vfS, dest, static_cast<uint32_t>(static_cast<uint16_t>(vu.m_state.vi[viT])));
    }
    static VU1_JIT_INLINE int loadComponent(uint8_t dest)
    {
        return (dest & 0x8) ? 0 : (dest & 0x4) ? 1 : (dest & 0x2) ? 2 : 3;
    }
    static VU1_JIT_INLINE void ilwAt(V &vu, Vu1BlockCtx &c, uint8_t viT, uint8_t dest, uint32_t qword)
    {
        flushStores(vu);
        uint32_t addr = qword * 16u;
        addr &= (c.dataSize - 1);
        if (addr + 16 <= c.dataSize)
        {
            uint32_t v;
            std::memcpy(&v, c.vuData + addr + loadComponent(dest) * 4, 4);
            if (viT != 0)
                vu.m_state.vi[viT] = static_cast<int32_t>(static_cast<int16_t>(v & 0xFFFF));
        }
    }
    static VU1_JIT_INLINE void iswAt(V &vu, Vu1BlockCtx &c, uint8_t viT, uint8_t dest, uint32_t qword)
    {
        uint32_t addr = qword * 16u;
        addr &= (c.dataSize - 1);
        if (addr + 16 <= c.dataSize)
        {
            const uint32_t val = static_cast<uint32_t>(static_cast<uint16_t>(vu.m_state.vi[viT] & 0xFFFF));
            const uint32_t words[4] = {val, val, val, val};
            queueStore(vu, addr, words, dest);
        }
    }
    static VU1_JIT_INLINE void ilw(V &vu, Vu1BlockCtx &c, uint8_t viT, uint8_t viS, uint8_t dest, int16_t imm)
    {
        ilwAt(vu, c, viT, dest, static_cast<uint32_t>(static_cast<int32_t>(vu.m_state.vi[viS] + imm)));
    }
    static VU1_JIT_INLINE void isw(V &vu, Vu1BlockCtx &c, uint8_t viT, uint8_t viS, uint8_t dest, int16_t imm)
    {
        iswAt(vu, c, viT, dest, static_cast<uint32_t>(static_cast<int32_t>(vu.m_state.vi[viS] + imm)));
    }
    static VU1_JIT_INLINE void branchTo(V &vu, uint32_t target)
    {
        vu.m_state.branchPending = true;
        vu.m_state.branchTarget = target;
        vu.m_state.branchDelay = 1;
    }
    static VU1_JIT_INLINE void move(V &vu, uint8_t vfT, uint8_t vfS, uint8_t dest)
    {
        float tmp[4];
        std::memcpy(tmp, vu.m_state.vf[vfS], 16);
        applyDest(vu.m_state.vf[vfT], tmp, dest);
    }
    static VU1_JIT_INLINE void mr32(V &vu, uint8_t vfT, uint8_t vfS, uint8_t dest)
    {
        const float tmp[4] = {vu.m_state.vf[vfS][1], vu.m_state.vf[vfS][2], vu.m_state.vf[vfS][3], vu.m_state.vf[vfS][0]};
        applyDest(vu.m_state.vf[vfT], tmp, dest);
    }
    static VU1_JIT_INLINE void mtir(V &vu, uint8_t viT, uint8_t vfS, uint32_t comp)
    {
        uint32_t fval;
        std::memcpy(&fval, &vu.m_state.vf[vfS][comp], 4);
        if (viT != 0)
            vu.m_state.vi[viT] = static_cast<int32_t>(static_cast<int16_t>(fval & 0xFFFF));
    }
    static VU1_JIT_INLINE void mfir(V &vu, uint8_t vfT, uint8_t viS, uint8_t dest)
    {
        float result[4];
        const int32_t val = static_cast<int32_t>(static_cast<int16_t>(vu.m_state.vi[viS] & 0xFFFF));
        std::memcpy(&result[0], &val, 4);
        result[1] = result[0];
        result[2] = result[0];
        result[3] = result[0];
        applyDest(vu.m_state.vf[vfT], result, dest);
    }
    static VU1_JIT_INLINE void lowerGeneric(V &vu, Vu1BlockCtx &c, uint32_t lower, uint32_t upper)
    {
        flushAll(vu);
        vu.execLower(lower, c.vuData, c.dataSize, *c.gs, c.memory, upper);
    }
    static VU1_JIT_INLINE void upperGeneric(V &vu, uint32_t upper)
    {
        flushFlags(vu); // it may allocate flag entries through allocFlagEntry (no lazy flush there)
        vu.execUpper(upper);
    }
    static VU1_JIT_INLINE void setI(V &vu, uint32_t bits)
    {
        float immediate;
        std::memcpy(&immediate, &bits, sizeof(immediate));
        vu.m_state.i = vu.normalizeOperand(immediate);
    }
    static VU1_JIT_INLINE void recordViForBranch(V &vu, uint8_t reg, int32_t oldValue) { vu.recordViWriteForBranch(reg, oldValue); }
    static VU1_JIT_INLINE int32_t branchVi(const V &vu, uint8_t reg) { return vu.readBranchVi(reg); }
};

#endif
