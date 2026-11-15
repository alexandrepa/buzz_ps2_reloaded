#pragma once
// buzz-native, chantier 2, étape R2: the recompiled game rewritten by tools/r2/r2pass.py (port/r2_fns) keeps the guest
// registers and pc in local variables. They are loaded at entry; the ones a function may have changed go back to the
// R5900Context before a call, a runtime helper that takes the context, and each exit; after a call or such a helper,
// every local is loaded again (no assumption on what the callee preserves).
#include "ps2_runtime.h"

#include <cstdint>
#include <cstring>

namespace buzz
{
    extern uint64_t g_checkpointTransfers;
    // direct jal calls through the function table off (PS2X_R2_DIRECT=0, PS2X_RECOMP_STAT, dispatch history,
    // PS2X_RWCPU_VERIFY): every call goes through dispatchGuestBranch
    extern bool g_r2DirectOff;
    // EeScheduler::kGuestDispatchCycles (checked in ps2_runtime.cpp)
    constexpr uint32_t kR2DispatchCycles = 8u;
    bool r2ReturnSlow(PS2Runtime *runtime, R5900Context *ctx, uint32_t target, uint32_t ret, uint64_t transfersBefore);

    inline uint64_t r2lo(const R5900Context *c, int reg)
    {
        uint64_t v;
        std::memcpy(&v, &c->r[reg], 8);
        return v;
    }
    inline uint64_t r2hi(const R5900Context *c, int reg)
    {
        uint64_t v;
        std::memcpy(&v, reinterpret_cast<const uint8_t *>(&c->r[reg]) + 8, 8);
        return v;
    }

    // a jal to a known address: the function table's slot (a hook installed there still runs), same checkpoint
    // charge and same test of the return as dispatchGuestBranch
    inline bool r2Direct(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t target, uint32_t source,
                         uint32_t ret)
    {
        const uint32_t slot = (target - g_ps2RecompiledFunctionTableBase) >> 2;
        PS2Runtime::RecompiledFunction fn =
            slot < g_ps2RecompiledFunctionTableSlotCount ? g_ps2RecompiledFunctionTable[slot] : nullptr;
        if (g_r2DirectOff || !fn || (target & 3u)) [[unlikely]]
            return runtime->dispatchGuestBranch(rdram, ctx, target, source, ret,
                                                PS2Runtime::GuestBranchKind::DirectCall, "JAL");
        ctx->pc = target;
        if (runtime->eeCheckpointDue(kR2DispatchCycles)) [[unlikely]]
            return false;
        const uint64_t transfersBefore = g_checkpointTransfers;
        fn(rdram, ctx, runtime);
        if (ctx->pc == ret) [[likely]]
            return true;
        return r2ReturnSlow(runtime, ctx, target, ret, transfersBefore);
    }
}

#define R2I(n) rg##n = buzz::r2lo(ctx, n);
#define R2IV(n) rg##n = buzz::r2lo(ctx, n), rh##n = buzz::r2hi(ctx, n);
#define R2O(n) std::memcpy(&ctx->r[n], &rg##n, 8);
#define R2OV(n) ctx->r[n] = _mm_set_epi64x((int64_t)rh##n, (int64_t)rg##n);
#define R2G_U32(n) ((uint32_t)rg##n)
#define R2G_S32(n) ((int32_t)rg##n)
#define R2G_U64(n) (rg##n)
#define R2G_S64(n) ((int64_t)rg##n)
#define R2G_VEC(n) (_mm_set_epi64x((int64_t)rh##n, (int64_t)rg##n))
#define R2S_U32(n, v) (rg##n = (uint64_t)(int64_t)(int32_t)(v))
#define R2S_S32(n, v) (rg##n = (uint64_t)(int64_t)(int32_t)(v))
#define R2S_ZE32(n, v) (rg##n = (uint64_t)(uint32_t)(v))
#define R2S_U64(n, v) (rg##n = (uint64_t)(v))
#define R2S_S64(n, v) (rg##n = (uint64_t)(v))
#define R2S_VEC(n, v)                                                    \
    do                                                                   \
    {                                                                    \
        const __m128i _r2v = (v);                                        \
        rg##n = (uint64_t)_mm_cvtsi128_si64(_r2v);                       \
        rh##n = (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(_r2v, _r2v)); \
    } while (0)

// calls (R2_RELOAD is defined by each rewritten function): a false return leaves the context as the runtime set it
#define R2DCALL(flush, target, source, ret) ({                                      \
    flush;                                                                          \
    if (!buzz::r2Direct(runtime, rdram, ctx, target, source, ret)) [[unlikely]]     \
        return;                                                                     \
    R2_RELOAD                                                                       \
    true; })
#define R2CALL(flush, ...) ({                                                       \
    flush;                                                                          \
    ctx->pc = pcv;                                                                  \
    if (!runtime->dispatchGuestBranch(rdram, ctx, __VA_ARGS__))                     \
        return;                                                                     \
    R2_RELOAD                                                                       \
    true; })
