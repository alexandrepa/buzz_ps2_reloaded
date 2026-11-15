// buzz-native: native versions of the hottest guest functions of the GameThread, see rw_cpu.h.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O2")
#endif
#include "rw_cpu.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"

#include <array>
#include <atomic>
#include <chrono>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#define RWCPU_TICKS() __rdtsc()
#else
#define RWCPU_TICKS() ((uint64_t)std::chrono::steady_clock::now().time_since_epoch().count())
#endif

namespace buzz { extern uint64_t g_checkpointTransfers; extern bool g_r2DirectOff; }

namespace
{
    // the registers a recompiled body touches, as members of the same names (the macros index ctx->r, ctx->f, ...)
    struct CtxTail
    {
        float f[32];
        uint32_t pc, fcr31, sa;
        uint64_t hi, lo, hi1, lo1;
        float f_acc;
        bool in_delay_slot;
        uint32_t branch_pc;
        uint32_t cop0_status;
        // VU0 in macro mode (RenderWare's matrix code)
        __m128 vu0_vf[32];
        __m128 vu0_acc, vu0_r;
        uint16_t vi[16];
        float vu0_q, vu0_p, vu0_i;
        uint16_t vu0_status;
        uint32_t vu0_mac_flags, vu0_clip_flags, vu0_clip_flags2;
    };
    struct alignas(16) NCtx : CtxTail
    {
        __m128i r[32];
    };
    // chantier 2, étape R (prototype): the low 64 bits of each register as a scalar the compiler keeps in a host
    // integer register; the high half apart, only for the registers a body uses as 128-bit values
    struct alignas(16) SCtx : CtxTail
    {
        uint64_t rl[32];
        uint64_t rh[32];
    };

    inline uint64_t regLo(const NCtx *ctx, int reg) { return static_cast<uint64_t>(PS2_EXTRACT_EPI64_0(ctx->r[reg])); }
    inline uint64_t regLo(const SCtx *ctx, int reg) { return ctx->rl[reg]; }
    // the runtime's own context too (the verification code below uses the same macros)
    inline uint64_t regLo(const R5900Context *ctx, int reg) { return static_cast<uint64_t>(PS2_EXTRACT_EPI64_0(ctx->r[reg])); }
    inline __m128i regVec(const R5900Context *ctx, int reg) { return ctx->r[reg]; }
    inline void setRegVec(R5900Context *ctx, int reg, __m128i v) { ctx->r[reg] = v; }
    inline void setRegLo(R5900Context *ctx, int reg, uint64_t low)
    {
        ctx->r[reg] = _mm_castpd_si128(_mm_move_sd(_mm_castsi128_pd(ctx->r[reg]), _mm_castsi128_pd(_mm_cvtsi64_si128((int64_t)low))));
    }
    inline void setRegLo(NCtx *ctx, int reg, uint64_t low)
    {
        ctx->r[reg] = _mm_castpd_si128(_mm_move_sd(_mm_castsi128_pd(ctx->r[reg]), _mm_castsi128_pd(_mm_cvtsi64_si128((int64_t)low))));
    }
    inline void setRegLo(SCtx *ctx, int reg, uint64_t low) { ctx->rl[reg] = low; }
    inline __m128i regVec(const NCtx *ctx, int reg) { return ctx->r[reg]; }
    inline __m128i regVec(const SCtx *ctx, int reg) { return _mm_set_epi64x((int64_t)ctx->rh[reg], (int64_t)ctx->rl[reg]); }
    inline void setRegVec(NCtx *ctx, int reg, __m128i v) { ctx->r[reg] = v; }
    inline void setRegVec(SCtx *ctx, int reg, __m128i v)
    {
        ctx->rl[reg] = static_cast<uint64_t>(_mm_cvtsi128_si64(v));
        ctx->rh[reg] = static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_unpackhi_epi64(v, v)));
    }
    // copies between the runtime's context and the local one (gen.py: NATIVE_FLUSH_*)
    inline void regIn(NCtx &l, const R5900Context *c, int reg) { l.r[reg] = c->r[reg]; }
    inline void regOut(const NCtx &l, R5900Context *c, int reg) { c->r[reg] = l.r[reg]; }
    inline void regIn(SCtx &l, const R5900Context *c, int reg) { std::memcpy(&l.rl[reg], &c->r[reg], 8); }
    inline void regOut(const SCtx &l, R5900Context *c, int reg) { std::memcpy(&c->r[reg], &l.rl[reg], 8); }
    inline void regInV(SCtx &l, const R5900Context *c, int reg) { setRegVec(&l, reg, c->r[reg]); }
    inline void regOutV(const SCtx &l, R5900Context *c, int reg) { c->r[reg] = regVec(&l, reg); }

    // guest memory: inline fast path, the runtime for I/O addresses. LogMem (verification) also logs what a RAM or
    // scratchpad write replaces, and the I/O accesses with their values, replayed to the recompiled run
    struct Undo
    {
        uint32_t addr, size;
        bool scratch;
        uint8_t old[16];
    };
    struct IoOp
    {
        bool write;
        uint32_t bytes, addr;
        uint64_t lo, hi;
    };
    thread_local std::vector<Undo> t_undo;
    thread_local std::vector<IoOp> t_io;
    const uint8_t *g_spr = nullptr; // the scratchpad, for inline reads

    struct FastMem
    {
        static constexpr bool kLog = false;
    };
    struct LogMem
    {
        static constexpr bool kLog = true;
    };

    inline bool isScratch(uint32_t addr) { return (addr & 0xFFFFC000u) == PS2_SCRATCHPAD_BASE; }

    template <class Mem>
    inline void logWrite(uint8_t *rdram, uint32_t addr, uint32_t size)
    {
        if constexpr (Mem::kLog)
        {
            Undo u{addr, size, false, {}};
            for (uint32_t i = 0; i < size; ++i)
                u.old[i] = rdram[(addr + i) & PS2_RAM_MASK];
            t_undo.push_back(u);
        }
    }
    inline void ioParts(uint64_t v, uint64_t &lo, uint64_t &hi) { lo = v, hi = 0; }
    inline void ioParts(__m128i v, uint64_t &lo, uint64_t &hi)
    {
        alignas(16) uint64_t p[2];
        _mm_store_si128(reinterpret_cast<__m128i *>(p), v);
        lo = p[0], hi = p[1];
    }
    // a write through the runtime: scratchpad (logged for undo) or I/O (recorded)
    template <class Mem, class T>
    inline void logSpecialWrite(uint32_t addr, uint32_t size, T value)
    {
        if constexpr (Mem::kLog)
        {
            if (isScratch(addr))
            {
                Undo u{addr, size, true, {}};
                if (const uint8_t *spr = ps2GetScratchpadHostPtr())
                    for (uint32_t i = 0; i < size; ++i)
                        u.old[i] = spr[(addr + i) & (PS2_SCRATCHPAD_SIZE - 1u)];
                t_undo.push_back(u);
                return;
            }
            IoOp op{true, size, addr, 0, 0};
            ioParts(value, op.lo, op.hi);
            t_io.push_back(op);
        }
    }
    template <class Mem, class T>
    inline T logSpecialRead(uint32_t addr, T value)
    {
        if constexpr (Mem::kLog)
        {
            IoOp op{false, (uint32_t)sizeof(T), addr, 0, 0};
            ioParts(value, op.lo, op.hi);
            t_io.push_back(op);
        }
        return value;
    }

    // replay of the recorded I/O accesses to the recompiled run (PS2Runtime::Load* / Store*)
    thread_local const std::vector<IoOp> *t_ioReplay = nullptr;
    thread_local size_t t_ioPos = 0;
    thread_local char t_ioWhy[96] = "";

    bool ioHook(bool write, uint32_t bytes, uint32_t addr, uint64_t &lo, uint64_t &hi)
    {
        if (!t_ioReplay || isScratch(addr))
            return false;
        const IoOp *op = t_ioPos < t_ioReplay->size() ? &(*t_ioReplay)[t_ioPos] : nullptr;
        ++t_ioPos;
        if (!op || op->write != write || op->bytes != bytes || op->addr != addr ||
            (write && (op->lo != lo || op->hi != hi)))
        {
            if (!t_ioWhy[0])
                std::snprintf(t_ioWhy, sizeof(t_ioWhy), "E/S %zu : %s %08x/%08x", t_ioPos - 1, write ? "écriture" : "lecture",
                              addr, op ? op->addr : 0u);
            lo = hi = 0;
            return true;
        }
        if (!write)
            lo = op->lo, hi = op->hi;
        return true;
    }

    // replays t_io to the recompiled function (no I/O done twice); false with why on a divergence
    bool runReplayingIo(PS2Runtime::RecompiledFunction original, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                        const std::vector<IoOp> &io, char *why, size_t n)
    {
        t_ioReplay = &io;
        t_ioPos = 0;
        t_ioWhy[0] = 0;
        original(rdram, ctx, runtime);
        t_ioReplay = nullptr;
        if (t_ioWhy[0])
            return std::snprintf(why, n, "%s", t_ioWhy), false;
        if (t_ioPos != io.size())
            return std::snprintf(why, n, "E/S : %zu sur %zu", t_ioPos, io.size()), false;
        return true;
    }

    // verification of a function that calls others: the native run records each call it makes (registers before and
    // after, bytes the callee changed in RAM and scratchpad), the recompiled run gets them replayed instead of calling
    struct Change
    {
        uint32_t offset;
        bool scratch;
        std::vector<uint8_t> bytes;
    };
    struct CallRecord
    {
        uint32_t target;
        bool ok;
        R5900Context *pre, *post;
        std::vector<Change> changes;
    };
    thread_local std::vector<CallRecord> *t_record = nullptr;
    thread_local std::vector<CallRecord> *t_replay = nullptr;
    thread_local size_t t_replayPos = 0;
    thread_local char t_replayWhy[96] = "";
    thread_local bool t_inVerify = false;

    std::vector<uint8_t> g_callBefore; // RAM + scratchpad before a recorded call

    void snapshot(const uint8_t *rdram, std::vector<uint8_t> &out)
    {
        out.resize(PS2_RAM_SIZE + PS2_SCRATCHPAD_SIZE);
        std::memcpy(out.data(), rdram, PS2_RAM_SIZE);
        if (const uint8_t *spr = ps2GetScratchpadHostPtr())
            std::memcpy(out.data() + PS2_RAM_SIZE, spr, PS2_SCRATCHPAD_SIZE);
    }
    void restore(uint8_t *rdram, const std::vector<uint8_t> &in)
    {
        std::memcpy(rdram, in.data(), PS2_RAM_SIZE);
        if (uint8_t *spr = ps2GetScratchpadHostPtr())
            std::memcpy(spr, in.data() + PS2_RAM_SIZE, PS2_SCRATCHPAD_SIZE);
    }
    // first differing byte between memory and a snapshot, or -1
    int64_t firstDifference(const uint8_t *rdram, const std::vector<uint8_t> &snap)
    {
        constexpr size_t kChunk = 4096;
        for (size_t o = 0; o < PS2_RAM_SIZE; o += kChunk)
            if (std::memcmp(rdram + o, snap.data() + o, kChunk) != 0)
                for (size_t i = o;; ++i)
                    if (rdram[i] != snap[i])
                        return (int64_t)i;
        if (const uint8_t *spr = ps2GetScratchpadHostPtr())
            for (size_t i = 0; i < PS2_SCRATCHPAD_SIZE; ++i)
                if (spr[i] != snap[PS2_RAM_SIZE + i])
                    return (int64_t)(0x70000000u + i);
        return -1;
    }
    void changesSince(const uint8_t *rdram, const std::vector<uint8_t> &before, std::vector<Change> &out)
    {
        constexpr size_t kChunk = 64;
        for (size_t o = 0; o < PS2_RAM_SIZE; o += kChunk)
            if (std::memcmp(rdram + o, before.data() + o, kChunk) != 0)
                out.push_back({(uint32_t)o, false, std::vector<uint8_t>(rdram + o, rdram + o + kChunk)});
        if (const uint8_t *spr = ps2GetScratchpadHostPtr())
            for (size_t o = 0; o < PS2_SCRATCHPAD_SIZE; o += kChunk)
                if (std::memcmp(spr + o, before.data() + PS2_RAM_SIZE + o, kChunk) != 0)
                    out.push_back({(uint32_t)o, true, std::vector<uint8_t>(spr + o, spr + o + kChunk)});
    }

    template <class Mem>
    bool ndispatch(PS2Runtime *runtime, uint8_t *rdram, R5900Context *rctx, uint32_t target, uint32_t source,
                   uint32_t fallthrough, PS2Runtime::GuestBranchKind kind, const char *name)
    {
        if constexpr (Mem::kLog)
        {
            if (t_record)
            {
                CallRecord rec{target, false, new R5900Context(*rctx), nullptr, {}};
                snapshot(rdram, g_callBefore);
                rec.ok = runtime->dispatchGuestBranch(rdram, rctx, target, source, fallthrough, kind, name);
                rec.post = new R5900Context(*rctx);
                changesSince(rdram, g_callBefore, rec.changes);
                t_record->push_back(std::move(rec));
                return rec.ok;
            }
        }
        return runtime->dispatchGuestBranch(rdram, rctx, target, source, fallthrough, kind, name);
    }

    bool sameRegisters(const R5900Context &a, const R5900Context &b, char *why, size_t n);

    // dispatchGuestBranch's hook while the recompiled function runs against the record
    bool replayHook(uint8_t *rdram, R5900Context *ctx, uint32_t target, bool &result)
    {
        if (!t_replay)
            return false;
        result = false; // a divergence ends the recompiled run, whose result is then dropped
        if (t_replayPos >= t_replay->size())
        {
            std::snprintf(t_replayWhy, sizeof(t_replayWhy), "appel en trop vers %08x", target);
            t_replay = nullptr;
            return true;
        }
        const CallRecord &rec = (*t_replay)[t_replayPos++];
        char why[80] = "";
        R5900Context now = *ctx;
        now.pc = rec.pre->pc;
        if (rec.target != target || !sameRegisters(now, *rec.pre, why, sizeof(why)))
        {
            std::snprintf(t_replayWhy, sizeof(t_replayWhy), "appel %zu vers %08x/%08x : %s", t_replayPos - 1, target,
                          rec.target, why);
            t_replay = nullptr;
            return true;
        }
        uint8_t *spr = ps2GetScratchpadHostPtr();
        for (const Change &c : rec.changes)
            std::memcpy((c.scratch ? spr : rdram) + c.offset, c.bytes.data(), c.bytes.size());
        *ctx = *rec.post;
        result = rec.ok;
        return true;
    }
}

#undef GPR_U32
#undef GPR_S32
#undef GPR_U64
#undef GPR_S64
#undef GPR_VEC
#undef SET_GPR_U32
#undef SET_GPR_ZE32
#undef SET_GPR_S32
#undef SET_GPR_U64
#undef SET_GPR_S64
#undef SET_GPR_VEC
#define GPR_U32(c, n) ((n == 0) ? 0U : static_cast<uint32_t>(regLo(c, n)))
#define GPR_S32(c, n) ((n == 0) ? 0 : static_cast<int32_t>(regLo(c, n)))
#define GPR_U64(c, n) ((n == 0) ? 0ULL : regLo(c, n))
#define GPR_S64(c, n) ((n == 0) ? 0LL : static_cast<int64_t>(regLo(c, n)))
#define GPR_VEC(c, n) ((n == 0) ? _mm_setzero_si128() : regVec(c, n))
#define NSET_LO(c, n, v)                    \
    do                                      \
    {                                       \
        if ((n) != 0)                       \
            setRegLo(c, n, (uint64_t)(v));  \
    } while (0)
#define SET_GPR_U32(c, n, v) NSET_LO(c, n, (int64_t)(int32_t)(v))
#define SET_GPR_ZE32(c, n, v) NSET_LO(c, n, (int64_t)(uint32_t)(v))
#define SET_GPR_S32(c, n, v) NSET_LO(c, n, (int64_t)(int32_t)(v))
#define SET_GPR_U64(c, n, v) NSET_LO(c, n, (int64_t)(v))
#define SET_GPR_S64(c, n, v) SET_GPR_U64(c, n, v)
#define SET_GPR_VEC(c, n, v)       \
    do                             \
    {                              \
        if ((n) != 0)              \
            setRegVec(c, n, (v));  \
    } while (0)

#undef READ8
#undef READ16
#undef READ32
#undef READ64
#undef READ128
#undef WRITE8
#undef WRITE16
#undef WRITE32
#undef WRITE64
#undef WRITE128
// scratchpad reads inline too (aligned ones: an unaligned read is an address error, left to the runtime); its writes
// stay with the runtime, which drains the finished DMAC handlers after each
// prototype R (SCtx bodies): plain RAM below 32 MiB is one compare and a load; everything else (mirrors, scratchpad,
// I/O, wrap at the end of RAM) goes through one cold out-of-line call, so the hot path stays a few instructions
constexpr bool directRam(const NCtx *) { return false; }
constexpr bool directRam(const SCtx *) { return true; }
#define NREAD_SLOW(bits, T, _a)                                                                        \
    (!Ps2IsSpecialAddress(_a)                                                                         \
         ? (T)Ps2FastRead##bits(rdram, _a)                                                            \
         : (logSpecialRead<Mem>(_a, (T)runtime->Load##bits(rdram, rctx, _a))))
#define NREAD(bits, T, addr) ({                                                                      \
    const uint32_t _a = (uint32_t)(addr);                                                             \
    T _v;                                                                                             \
    if (directRam(ctx))                                                                               \
    {                                                                                                 \
        if (_a <= PS2_RAM_SIZE - sizeof(T)) [[likely]]                                                \
            std::memcpy(&_v, rdram + _a, sizeof(T));                                                  \
        else if ((_a & 0xFFFFC000u) == PS2_SCRATCHPAD_BASE && (_a & (sizeof(T) - 1u)) == 0u && g_spr) \
            std::memcpy(&_v, g_spr + (_a & (PS2_SCRATCHPAD_SIZE - 1u)), sizeof(T));                  \
        else                                                                                          \
            _v = [=]() __attribute__((noinline, cold)) -> T { return NREAD_SLOW(bits, T, _a); }();    \
    }                                                                                                 \
    else if (!Ps2IsSpecialAddress(_a))                                                                \
        _v = (T)Ps2FastRead##bits(rdram, _a);                                                         \
    else if ((_a & 0xFFFFC000u) == PS2_SCRATCHPAD_BASE && (_a & (sizeof(T) - 1u)) == 0u && g_spr)    \
        std::memcpy(&_v, g_spr + (_a & (PS2_SCRATCHPAD_SIZE - 1u)), sizeof(T));                      \
    else                                                                                              \
        _v = logSpecialRead<Mem>(_a, (T)runtime->Load##bits(rdram, rctx, _a));                       \
    _v; })
#define READ8(addr) NREAD(8, uint8_t, addr)
#define READ16(addr) NREAD(16, uint16_t, addr)
#define READ32(addr) NREAD(32, uint32_t, addr)
#define READ64(addr) NREAD(64, uint64_t, addr)
#define READ128(addr) NREAD(128, __m128i, addr)
#define NWRITE(bits, bytes, T, addr, val)                    \
    do                                                       \
    {                                                        \
        const uint32_t _a = (uint32_t)(addr);                \
        if (directRam(ctx))                                  \
        {                                                    \
            const T _w = (T)(val);                           \
            if (_a <= PS2_RAM_SIZE - bytes) [[likely]]       \
            {                                                \
                logWrite<Mem>(rdram, _a, bytes);             \
                std::memcpy(rdram + _a, &_w, bytes);         \
            }                                                \
            else                                             \
                [=]() __attribute__((noinline, cold)) {      \
                    if (Ps2IsSpecialAddress(_a))             \
                    {                                        \
                        logSpecialWrite<Mem>(_a, bytes, _w); \
                        runtime->Store##bits(rdram, rctx, _a, _w); \
                    }                                        \
                    else                                     \
                    {                                        \
                        logWrite<Mem>(rdram, _a, bytes);     \
                        Ps2FastWrite##bits(rdram, _a, _w);   \
                    }                                        \
                }();                                         \
        }                                                    \
        else if (Ps2IsSpecialAddress(_a))                    \
        {                                                    \
            logSpecialWrite<Mem>(_a, bytes, (T)(val));       \
            runtime->Store##bits(rdram, rctx, _a, (val));    \
        }                                                    \
        else                                                 \
        {                                                    \
            logWrite<Mem>(rdram, _a, bytes);                 \
            Ps2FastWrite##bits(rdram, _a, (T)(val));         \
        }                                                    \
    } while (0)
#define WRITE8(addr, val) NWRITE(8, 1, uint8_t, addr, val)
#define WRITE16(addr, val) NWRITE(16, 2, uint16_t, addr, val)
#define WRITE32(addr, val) NWRITE(32, 4, uint32_t, addr, val)
#define WRITE64(addr, val) NWRITE(64, 8, uint64_t, addr, val)
#define WRITE128(addr, val) NWRITE(128, 16, __m128i, addr, val)

// writes to a known RAM address (inlined by the recompiler)
#undef FAST_WRITE8
#undef FAST_WRITE16
#undef FAST_WRITE32
#undef FAST_WRITE64
#undef FAST_WRITE128
#define NFAST_WRITE(bits, bytes, T, addr, val)                       \
    do                                                               \
    {                                                                \
        logWrite<Mem>(rdram, (uint32_t)(addr), bytes);               \
        Ps2FastWrite##bits(rdram, (uint32_t)(addr), (T)(val));       \
    } while (0)
#define FAST_WRITE8(addr, val) NFAST_WRITE(8, 1, uint8_t, addr, val)
#define FAST_WRITE16(addr, val) NFAST_WRITE(16, 2, uint16_t, addr, val)
#define FAST_WRITE32(addr, val) NFAST_WRITE(32, 4, uint32_t, addr, val)
#define FAST_WRITE64(addr, val) NFAST_WRITE(64, 8, uint64_t, addr, val)
#define FAST_WRITE128(addr, val) NFAST_WRITE(128, 16, __m128i, addr, val)

// a call to another guest function: the registers the function wrote go to the runtime's context, those the callee
// may change (MIPS ABI) come back; all of them when the call did not return (scheduler checkpoint)
#define NCALL(...) ({                                                    \
    NATIVE_FLUSH_OUT                                                       \
    rctx->pc = L.pc;                                                       \
    const bool _ok = ndispatch<Mem>(runtime, rdram, rctx, __VA_ARGS__);    \
    if (_ok) [[likely]]                                                    \
    {                                                                      \
        NATIVE_FLUSH_RET                                                   \
    }                                                                      \
    else                                                                   \
    {                                                                      \
        NATIVE_FLUSH_IN                                                    \
    }                                                                      \
    L.pc = rctx->pc;                                                       \
    _ok; })

namespace
{
    struct NativeEntry
    {
        uint32_t addr;
        void (*fast)(uint8_t *, R5900Context *, PS2Runtime *);
        void (*logged)(uint8_t *, R5900Context *, PS2Runtime *);
        bool leaf;
        void (*scalarFast)(uint8_t *, R5900Context *, PS2Runtime *) = nullptr;   // PS2X_RWCPU=2 (prototype R)
        void (*scalarLogged)(uint8_t *, R5900Context *, PS2Runtime *) = nullptr;
        void (*r2Fast)(uint8_t *, R5900Context *, PS2Runtime *) = nullptr;   // PS2X_RWCPU=3 (étape R2)
        void (*r2Logged)(uint8_t *, R5900Context *, PS2Runtime *) = nullptr;
        void (*recompiled)(uint8_t *, R5900Context *, PS2Runtime *) = nullptr; // replaced only if still in the table
    };

    // chantier 2, étape R2 (PS2X_RWCPU=3): whole functions with the guest registers in local variables (gen.py,
    // gen_r2). The registers a body uses are loaded at entry; those it may have changed go back to the runtime's
    // context before a call, a runtime helper that takes the context, and each exit.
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
#define R2I(n) rg##n = r2lo(rctx, n);
#define R2IV(n) rg##n = r2lo(rctx, n), rh##n = r2hi(rctx, n);
#define R2O(n) std::memcpy(&rctx->r[n], &rg##n, 8);
#define R2OV(n) rctx->r[n] = _mm_set_epi64x((int64_t)rh##n, (int64_t)rg##n);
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
#define R2S_VEC(n, v)                                                               \
    do                                                                              \
    {                                                                               \
        const __m128i _r = (v);                                                     \
        rg##n = (uint64_t)_mm_cvtsi128_si64(_r);                                    \
        rh##n = (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(_r, _r));            \
    } while (0)

    // a jal to a known address: the function table's slot (so a hook installed there still runs), without
    // dispatchGuestBranch; same checkpoint charge and same test of the return as there
    [[gnu::cold, gnu::noinline]] bool r2returnSlow(PS2Runtime *runtime, R5900Context *rctx, uint32_t target, uint32_t ret,
                                                  uint64_t transfersBefore)
    {
        if (runtime->isStopRequested() || rctx->pc == 0u)
            return false;
        if (rctx->pc == target && buzz::g_checkpointTransfers == transfersBefore)
            rctx->pc = ret; // a native stub that left pc at its entry has returned
        return rctx->pc == ret;
    }
    inline bool r2direct(PS2Runtime *runtime, uint8_t *rdram, R5900Context *rctx, PS2Runtime::RecompiledFunction *slot,
                         uint32_t target, uint32_t source, uint32_t ret)
    {
        const PS2Runtime::RecompiledFunction fn = slot ? *slot : nullptr;
        if (!fn) [[unlikely]]
            return runtime->dispatchGuestBranch(rdram, rctx, target, source, ret, PS2Runtime::GuestBranchKind::DirectCall, "JAL");
        rctx->pc = target;
        if (runtime->eeCheckpointDue(EeScheduler::kGuestDispatchCycles)) [[unlikely]]
            return false;
        const uint64_t transfersBefore = buzz::g_checkpointTransfers;
        fn(rdram, rctx, runtime);
        if (rctx->pc == ret) [[likely]]
            return true;
        return r2returnSlow(runtime, rctx, target, ret, transfersBefore);
    }
#define R2DCALL(flush, slot, target, source, ret) ({                                                                 \
    flush;                                                                                                           \
    bool _ok;                                                                                                        \
    if constexpr (Mem::kLog)                                                                                         \
    {                                                                                                                \
        rctx->pc = target;                                                                                           \
        _ok = ndispatch<Mem>(runtime, rdram, rctx, target, source, ret, PS2Runtime::GuestBranchKind::DirectCall, "JAL"); \
    }                                                                                                                \
    else                                                                                                             \
        _ok = r2direct(runtime, rdram, rctx, g_r2Slots[slot], target, source, ret);                                  \
    if (!_ok) [[unlikely]]                                                                                           \
        return;                                                                                                      \
    R2_RET                                                                                                           \
    _ok; })
#define R2CALL(flush, ...) ({                                           \
    flush;                                                              \
    rctx->pc = pcv;                                                     \
    const bool _ok = ndispatch<Mem>(runtime, rdram, rctx, __VA_ARGS__); \
    if (!_ok)                                                           \
        return;                                                         \
    R2_RET                                                              \
    _ok; })

    // generated by tools/rwcpu/gen.py into port/output (src/runner), like the recompiled code it is made from
#if __has_include("../../runner/rw_cpu_gen.inc")
#include "../../runner/rw_cpu_gen.inc"
    constexpr size_t kCount = sizeof(kNatives) / sizeof(kNatives[0]);
#else
    const NativeEntry kNatives[1] = {};
    constexpr size_t kCount = 0;
    const uint32_t kR2Targets[1] = {};
    PS2Runtime::RecompiledFunction *g_r2Slots[1];
#endif
    PS2Runtime::RecompiledFunction g_original[kCount] = {};
    int g_variant = 1; // PS2X_RWCPU: 1 V24, 2 the scalar-register variants (prototype R), 3 étape R2 (those only)
    inline auto fastOf(const NativeEntry &e) { return g_variant >= 3 ? e.r2Fast : g_variant == 2 && e.scalarFast ? e.scalarFast : e.fast; }
    inline auto loggedOf(const NativeEntry &e) { return g_variant >= 3 ? e.r2Logged : g_variant == 2 && e.scalarLogged ? e.scalarLogged : e.logged; }

    struct Stats
    {
        uint64_t calls = 0, verified = 0, skipped = 0, mismatches = 0, nextVerify = 1;
    };
    Stats g_stats[kCount];
    std::mutex g_reportMutex;
    uint64_t g_reportEvery = 200000;
    std::atomic<uint64_t> g_totalCalls{0};

    void report()
    {
        uint64_t calls = 0, verified = 0, skipped = 0, mismatches = 0;
        for (const Stats &s : g_stats)
        {
            calls += s.calls;
            verified += s.verified;
            skipped += s.skipped;
            mismatches += s.mismatches;
        }
        std::fprintf(stderr, "[rwcpu] vérification : %llu appels, %llu vérifiés, %llu non vérifiables, %llu écarts\n",
                     (unsigned long long)calls, (unsigned long long)verified, (unsigned long long)skipped,
                     (unsigned long long)mismatches);
        // functions with calls (sampled): verified/calls
        std::string line;
        for (size_t i = 0; i < kCount; ++i)
            if (!kNatives[i].leaf && g_stats[i].calls)
            {
                char b[48];
                std::snprintf(b, sizeof(b), " %x:%llu/%llu", kNatives[i].addr, (unsigned long long)g_stats[i].verified,
                              (unsigned long long)g_stats[i].calls);
                line += b;
            }
        if (!line.empty())
            std::fprintf(stderr, "[rwcpu] avec appels :%s\n", line.c_str());
    }

    bool sameRegisters(const R5900Context &a, const R5900Context &b, char *why, size_t n)
    {
        for (int i = 1; i < 32; ++i)
            if (std::memcmp(&a.r[i], &b.r[i], 16) != 0)
                return std::snprintf(why, n, "r%d", i), false;
        for (int i = 0; i < 32; ++i)
            if (std::memcmp(&a.f[i], &b.f[i], 4) != 0)
                return std::snprintf(why, n, "f%d %08x/%08x", i, std::bit_cast<uint32_t>(a.f[i]),
                                     std::bit_cast<uint32_t>(b.f[i])),
                       false;
        for (int i = 0; i < 32; ++i)
            if (std::memcmp(&a.vu0_vf[i], &b.vu0_vf[i], 16) != 0)
                return std::snprintf(why, n, "vf%d", i), false;
        if (std::memcmp(&a.vu0_acc, &b.vu0_acc, 16) != 0 || a.cop0_status != b.cop0_status)
            return std::snprintf(why, n, "acc/status"), false;
        if (a.fcr31 != b.fcr31 || a.hi != b.hi || a.lo != b.lo || a.hi1 != b.hi1 || a.lo1 != b.lo1 || a.sa != b.sa)
            return std::snprintf(why, n, "fcr31/hi/lo/sa"), false;
        if (a.pc != b.pc)
            return std::snprintf(why, n, "pc %08x/%08x", a.pc, b.pc), false;
        return true;
    }

    // functions with calls: each verification copies the memory several times (tens of ms), so at most
    // PS2X_RWCPU_RATE per second (4 by default), the least verified function first
    double g_rate = 4.0;
    std::chrono::steady_clock::time_point g_nextVerify{};
    std::vector<uint8_t> g_entry, g_native; // memory at entry, after the native run

    void mismatch(Stats &st, uint32_t addr, uint32_t ra, const char *why)
    {
        if (st.mismatches++ < 10)
        {
            std::lock_guard<std::mutex> lock(g_reportMutex);
            std::fprintf(stderr, "[rwcpu] écart FUN_%08x (ra %08x) : %s\n", addr, ra, why);
        }
    }

    uint8_t &byteOf(uint8_t *rdram, const Undo &u, uint32_t i)
    {
        return u.scratch ? ps2GetScratchpadHostPtr()[(u.addr + i) & (PS2_SCRATCHPAD_SIZE - 1u)]
                         : rdram[(u.addr + i) & PS2_RAM_MASK];
    }

    // a leaf: native run with its writes logged and its I/O recorded, writes undone, then the recompiled run with the
    // I/O replayed, whose results stay (the native ones on a divergence)
    void verifyLeaf(const NativeEntry &e, PS2Runtime::RecompiledFunction original, Stats &st, uint8_t *rdram,
                    R5900Context *ctx, PS2Runtime *runtime)
    {
        const R5900Context saved(*ctx);
        const uint32_t ra = GPR_U32((&saved), 31);
        t_undo.clear();
        t_io.clear();
        loggedOf(e)(rdram, ctx, runtime);
        const R5900Context native(*ctx);
        const std::vector<IoOp> io = t_io;
        std::vector<Undo> written = t_undo; // the same records, with the native values
        for (Undo &w : written)
            for (uint32_t i = 0; i < w.size; ++i)
                w.old[i] = byteOf(rdram, w, i);
        for (auto it = t_undo.rbegin(); it != t_undo.rend(); ++it)
            for (uint32_t i = 0; i < it->size; ++i)
                byteOf(rdram, *it, i) = it->old[i];
        *ctx = saved;
        char why[96] = "";
        bool same = runReplayingIo(original, rdram, ctx, runtime, io, why, sizeof(why));
        if (same && (ctx->pc != ra || native.pc != ra))
        {
            ++st.skipped; // a scheduler checkpoint interrupted one of the runs
            return;
        }
        same = same && sameRegisters(*ctx, native, why, sizeof(why));
        for (size_t k = 0; same && k < written.size(); ++k)
            for (uint32_t i = 0; i < written[k].size; ++i)
                if (byteOf(rdram, written[k], i) != written[k].old[i])
                {
                    std::snprintf(why, sizeof(why), "mémoire %08x", written[k].addr + i);
                    same = false;
                    break;
                }
        ++st.verified;
        if (!same)
        {
            mismatch(st, e.addr, ra, why);
            for (const Undo &w : written)
                for (uint32_t i = 0; i < w.size; ++i)
                    byteOf(rdram, w, i) = w.old[i];
            *ctx = native;
        }
    }

    // a function with calls: native run with the calls recorded, memory and registers put back, recompiled run with
    // the calls replayed; on a divergence the native result stays
    void verifyCalls(const NativeEntry &e, PS2Runtime::RecompiledFunction original, Stats &st, uint8_t *rdram,
                     R5900Context *ctx, PS2Runtime *runtime)
    {
        const R5900Context saved(*ctx);
        const uint32_t ra = GPR_U32((&saved), 31);
        snapshot(rdram, g_entry);
        std::vector<CallRecord> calls;
        t_record = &calls;
        t_io.clear();
        loggedOf(e)(rdram, ctx, runtime);
        t_record = nullptr;
        t_undo.clear();
        const std::vector<IoOp> io = t_io;
        auto release = [&]
        {
            for (CallRecord &c : calls)
            {
                delete c.pre;
                delete c.post;
            }
        };
        if (ctx->pc != ra)
        {
            ++st.skipped; // interrupted by a scheduler checkpoint: the native result stays
            release();
            return;
        }
        const R5900Context native(*ctx);
        snapshot(rdram, g_native);
        restore(rdram, g_entry);
        *ctx = saved;
        t_replay = &calls;
        t_replayPos = 0;
        t_replayWhy[0] = 0;
        char ioWhy[96] = "";
        const bool ioSame = runReplayingIo(original, rdram, ctx, runtime, io, ioWhy, sizeof(ioWhy));
        if (ioSame == false && t_replay)
            std::snprintf(t_replayWhy, sizeof(t_replayWhy), "%s", ioWhy);
        const bool diverged = !ioSame || t_replay == nullptr || t_replayPos != calls.size();
        if (ioSame && t_replay && t_replayPos != calls.size())
            std::snprintf(t_replayWhy, sizeof(t_replayWhy), "%zu appels sur %zu", t_replayPos, calls.size());
        t_replay = nullptr;
        char why[96] = "";
        bool same = !diverged;
        if (diverged)
            std::snprintf(why, sizeof(why), "%s", t_replayWhy);
        else if (!sameRegisters(*ctx, native, why, sizeof(why)))
            same = false;
        else if (const int64_t at = firstDifference(rdram, g_native); at >= 0)
        {
            std::snprintf(why, sizeof(why), "mémoire %08llx", (unsigned long long)at);
            same = false;
        }
        ++st.verified;
        if (!same)
        {
            mismatch(st, e.addr, ra, why);
            restore(rdram, g_native);
            *ctx = native;
        }
        release();
    }

    template <size_t I>
    void verifyThunk(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        Stats &st = g_stats[I];
        const uint64_t n = st.calls++;
        if (g_totalCalls.fetch_add(1, std::memory_order_relaxed) % g_reportEvery == g_reportEvery - 1)
            report();
        // inside another verification (a callee of a recorded call): no nesting
        bool verify = !t_inVerify && !t_replay;
        if (verify && !kNatives[I].leaf)
        {
            // the first 8 calls, then calls 16, 32, 64... (spread over the run), within the global rate
            verify = n + 1 >= st.nextVerify;
            const auto now = verify ? std::chrono::steady_clock::now() : g_nextVerify;
            verify = verify && now >= g_nextVerify;
            if (verify)
            {
                g_nextVerify = now + std::chrono::microseconds((int64_t)(1e6 / g_rate));
                st.nextVerify = n + 1 < 8 ? n + 2 : 2 * (n + 1);
            }
        }
        (void)n;
        if (!verify)
        {
            fastOf(kNatives[I])(rdram, ctx, runtime);
            return;
        }
        t_inVerify = true;
        if (kNatives[I].leaf)
            verifyLeaf(kNatives[I], g_original[I], st, rdram, ctx, runtime);
        else
            verifyCalls(kNatives[I], g_original[I], st, rdram, ctx, runtime);
        t_inVerify = false;
    }

    // PS2X_RWCPU_TIME=1 (native) or 2 (recompiled): time per call of each function (TSC cycles, or ns off x86), without the time of the
    // listed functions it calls
    int g_timeMode = 0;
    uint64_t g_ticks[kCount] = {}, g_timed[kCount] = {};
    thread_local uint64_t t_childTicks = 0;
    uint64_t g_lastTimeReport = 0, g_reportTicks = 60000000000ull; // ~20 s

    void reportTimes()
    {
        std::string line;
        uint64_t total = 0;
        for (size_t i = 0; i < kCount; ++i)
            total += g_ticks[i];
        for (size_t i = 0; i < kCount; ++i)
            if (g_timed[i] && g_ticks[i] * 200 > total)
            {
                char b[64];
                std::snprintf(b, sizeof(b), " %x:%llux%.0f", kNatives[i].addr, (unsigned long long)g_timed[i],
                              (double)g_ticks[i] / (double)g_timed[i]);
                line += b;
            }
        std::fprintf(stderr, "[rwcpu] temps (%s, appels x cycles) :%s\n", g_timeMode == 1 ? "natif" : "recompilé",
                     line.c_str());
    }

    template <size_t I>
    void timeThunk(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint64_t t0 = RWCPU_TICKS();
        const uint64_t outer = t_childTicks;
        t_childTicks = 0;
        if (g_timeMode == 1)
            fastOf(kNatives[I])(rdram, ctx, runtime);
        else
            g_original[I](rdram, ctx, runtime);
        const uint64_t dt = RWCPU_TICKS() - t0;
        g_ticks[I] += dt - t_childTicks; // without the listed functions it called (timed on their own)
        t_childTicks = outer + dt;
        if ((++g_timed[I] & 0xFFFFu) == 0 && t0 - g_lastTimeReport > g_reportTicks)
        {
            g_lastTimeReport = t0;
            reportTimes();
        }
    }

    template <size_t... I>
    constexpr std::array<PS2Runtime::RecompiledFunction, kCount> verifyThunks(std::index_sequence<I...>)
    {
        return {&verifyThunk<I>...};
    }
    template <size_t... I>
    constexpr std::array<PS2Runtime::RecompiledFunction, kCount> timeThunks(std::index_sequence<I...>)
    {
        return {&timeThunk<I>...};
    }
}

namespace buzz::rwcpu
{
    void install(PS2Runtime &runtime)
    {
        const char *env = std::getenv("PS2X_RWCPU");
        if (!env || std::atoi(env) == 0)
            return;
        g_variant = std::atoi(env);
        const bool verify = std::getenv("PS2X_RWCPU_VERIFY") && std::atoi(std::getenv("PS2X_RWCPU_VERIFY")) != 0;
        if (const char *r = std::getenv("PS2X_RWCPU_REPORT"))
            g_reportEvery = std::max(1, std::atoi(r));
        if (const char *r = std::getenv("PS2X_RWCPU_RATE"))
            g_rate = std::max(0.01, std::atof(r));
        if (verify) // the recompiled runs' calls are replayed in dispatchGuestBranch: no direct calls (ps2_r2.h)
            g_dispatchHook = &replayHook, g_ioHook = &ioHook, buzz::g_r2DirectOff = true;
        g_spr = ps2GetScratchpadHostPtr();
        // PS2X_RWCPU_ONLY=addr,addr: only these (bisection)
        const char *only = std::getenv("PS2X_RWCPU_ONLY");
        static const auto thunks = verifyThunks(std::make_index_sequence<kCount>{});
        static const auto timers = timeThunks(std::make_index_sequence<kCount>{});
        if (const char *t = std::getenv("PS2X_RWCPU_TIME"))
            g_timeMode = std::atoi(t);
        size_t installed = 0, leaves = 0;
        for (size_t i = 0; i < kCount; ++i)
        {
            char hex[16];
            std::snprintf(hex, sizeof(hex), "%x", kNatives[i].addr);
            if ((only && !std::strstr(only, hex)) || !fastOf(kNatives[i]))
                continue;
            if (!runtime.hasFunction(kNatives[i].addr))
            {
                std::fprintf(stderr, "[rwcpu] fonction %08x absente\n", kNatives[i].addr);
                continue;
            }
            // a RenderWare hook (rw_hooks, rw_raster…) already took this address: it stays
            if (kNatives[i].recompiled && runtime.lookupFunction(kNatives[i].addr) != kNatives[i].recompiled)
            {
                std::fprintf(stderr, "[rwcpu] %08x déjà remplacée par un crochet, laissée\n", kNatives[i].addr);
                continue;
            }
            g_original[i] = runtime.lookupFunction(kNatives[i].addr);
            runtime.replaceFunction(kNatives[i].addr, g_timeMode ? timers[i] : verify ? thunks[i] : fastOf(kNatives[i]));
            ++installed;
            leaves += kNatives[i].leaf;
        }
        // étape R2: the table slots of the known jal targets, read at each call (a hook installed later still runs)
        static PS2Runtime::RecompiledFunction s_none = nullptr;
        for (size_t i = 0; i < sizeof(kR2Targets) / sizeof(kR2Targets[0]); ++i)
        {
            const uint32_t offset = kR2Targets[i] - g_ps2RecompiledFunctionTableBase;
            g_r2Slots[i] = runtime.hasFunction(kR2Targets[i]) ? &g_ps2RecompiledFunctionTable[offset >> 2] : &s_none;
        }
        std::fprintf(stderr, "[rwcpu] %zu fonctions invitées en natif (%zu feuilles)%s\n", installed, leaves,
                     verify ? ", vérifiées contre le code recompilé" : "");
    }
}
