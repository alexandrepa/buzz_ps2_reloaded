#include <cstdio>
#include <cstdlib>
#include "runtime/ee_scheduler.h"

#include "ps2_log.h"
#include "ps2_runtime_macros.h"
#include "Syscalls/System.h"
#include "../game_profile.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>


namespace
{
    // buzz-native: RenderWare addresses of the game (game_profile.h), read again when an ELF is loaded. 0: unknown
    // (the code that needs them stays off)
    uint32_t g_rwVblHandler = 0, g_rwDmacHandler = 0; // rw.rwDMAVSYNCHandler, rw.rwDMAHandler
    // the DMA flush loop of _rwDMAForceBufferSwap (idle skip): its head, its first word (lw v1, rwDMADispatchPtr(gp)),
    // its back edge, and the $gp offsets of the queue variables it polls
    uint32_t g_rwFlushLoop = 0, g_rwFlushLoopWord = 0, g_rwFlushLoopBranch = 0;
    uint32_t g_rwOffYield = 0, g_rwOffDispatchPtr = 0, g_rwOffDispatchEnd = 0, g_rwOffDispatching = 0;
    const gameprofile::OnSelect g_rwAddrs([]
    {
        using namespace gameprofile;
        g_rwVblHandler = addr("rw.rwDMAVSYNCHandler");
        g_rwDmacHandler = addr("rw.rwDMAHandler");
        g_rwOffYield = gpOffset("rw.rwDMAHYieldFunc");
        g_rwOffDispatchPtr = gpOffset("rw.rwDMADispatchPtr");
        g_rwOffDispatchEnd = gpOffset("rw.rwDMADispatchEnd");
        g_rwOffDispatching = gpOffset("rw.rwDMADispatching");
        const bool loop = addr("rw._rwDMAForceBufferSwap.loop") && addr("rw._rwDMAForceBufferSwap.loopBranch") && g_rwOffYield &&
                          g_rwOffDispatchPtr && g_rwOffDispatchEnd && g_rwOffDispatching;
        g_rwFlushLoop = loop ? addr("rw._rwDMAForceBufferSwap.loop") : 0u;
        g_rwFlushLoopBranch = loop ? addr("rw._rwDMAForceBufferSwap.loopBranch") : 0u;
        g_rwFlushLoopWord = 0x8f830000u | ((0u - g_rwOffDispatchPtr) & 0xFFFFu); // SCES-553.86: 0x8f838e80
    });

    // buzz-native debug (PS2X_RWQ_TRACE=tick): RenderWare DMA queue state around its VBlank/DMAC handlers
    int g_rwTraceCount = 0;
    int g_rwTracking = 0;
    void rwTrace(const uint8_t *ram, uint64_t tick, const char *what, uint32_t a0)
    {
        static const uint64_t s_from = []
        {
            const char *env = std::getenv("PS2X_RWQ_TRACE");
            return env ? static_cast<uint64_t>(std::atoll(env)) : UINT64_MAX;
        }();
        if (tick < s_from || g_rwTraceCount > 60)
            return;
        if (!gameprofile::require("PS2X_RWQ_TRACE", {"rw.rwDMADispatchPtr", "rw.rwDMADispatchEnd", "rw._rwDMAFlipPending",
                                                     "rw.rwDMAVsyncCnt", "rw.rwDMADispatching"}))
            return;
        ++g_rwTraceCount;
        using gameprofile::addr;
        uint32_t cur = 0, end = 0;
        std::memcpy(&cur, ram + addr("rw.rwDMADispatchPtr"), 4);
        std::memcpy(&end, ram + addr("rw.rwDMADispatchEnd"), 4);
        std::fprintf(stderr, "[rwq] tick=%llu %s a0=%u paused=%u vbl=%u inflight=%u cur=0x%x end=0x%x\n",
                     static_cast<unsigned long long>(tick), what, a0, ram[addr("rw._rwDMAFlipPending")], ram[addr("rw.rwDMAVsyncCnt")],
                     ram[addr("rw.rwDMADispatching")], cur, end);
    }
}

void buzzWatchCheck(const uint8_t *rdram, const char *where, uint32_t info);
namespace buzz { extern bool g_dispatchHistoryOn; PS2Runtime::RecompiledFunction recompiledFunctionAt(uint32_t address) noexcept; extern void *g_eeClockOwner; extern void (*g_eeClockHook)(void *, bool); extern uint64_t g_recompStat[6]; extern bool g_recompStatOn; uint64_t g_checkpointTransfers = 0; uint64_t g_idleSkippedCycles = 0; uint64_t g_vblHandlerStarts = 0, g_vblHandlerA0Bad = 0; extern std::atomic<uint64_t> g_gsFinishCount; extern std::atomic<uint64_t> g_gsDrainNs; extern std::atomic<uint64_t> g_vu1Pairs; extern std::atomic<uint64_t> g_vu1Ns; extern std::atomic<uint64_t> g_vu1Cycles, g_vu1Runs; extern std::atomic<uint64_t> g_gsBusyNs; extern std::atomic<uint64_t> g_vuWorkerBusyNs, g_vuWorkerSpinNs, g_vuWorkerJobs, g_vuWorkerSleeps; std::atomic<uint64_t> g_eeWaitNs{0}; std::atomic<uint64_t> g_guestBlockNs{0}, g_guestBlocks{0}; std::atomic<uint32_t> g_pcTraceArm{0}; }

namespace
{
    constexpr int KE_OK = 0;
    constexpr int KE_ERROR = -1;
    constexpr int KE_ILLEGAL_PRIORITY = -403;
    constexpr int KE_ILLEGAL_THID = -406;
    constexpr int KE_UNKNOWN_THID = -407;
    constexpr int KE_UNKNOWN_SEMID = -408;
    constexpr int KE_UNKNOWN_EVFID = -409;
    constexpr int KE_DORMANT = -413;
    constexpr int KE_NOT_DORMANT = -414;
    constexpr int KE_NOT_SUSPEND = -415;
    constexpr int KE_NOT_WAIT = -416;
    constexpr int KE_RELEASE_WAIT = -418;
    constexpr int KE_SEMA_ZERO = -419;
    constexpr int KE_SEMA_OVF = -420;
    constexpr int KE_EVF_COND = -421;
    constexpr int KE_WAIT_DELETE = -425;

    constexpr uint32_t WEF_OR = 0x01u;
    constexpr uint32_t WEF_CLEAR = 0x10u;
    constexpr uint32_t WEF_CLEAR_ALL = 0x20u;
    // buzz-native: PS2X_SPEED=N runs guest time N times faster than the wall clock (host pacing of VBlank and
    // timers divided by N); the guest still has to execute the corresponding EE cycles.
    double hostSpeed()
    {
        static const double speed = []
        {
            const char *env = std::getenv("PS2X_SPEED");
            const double value = env ? std::atof(env) : 1.0;
            return value > 0.0 ? value : 1.0;
        }();
        return speed;
    }
    template <typename Duration>
    std::chrono::nanoseconds scaledHost(Duration duration)
    {
        return std::chrono::nanoseconds(static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count() / hostSpeed()));
    }
    constexpr uint64_t kNtscVBlankPeriodMicroseconds = 16667u;
    constexpr uint64_t kPalVBlankPeriodMicroseconds = 20000u;
    constexpr auto kVBlankDurationReal = std::chrono::microseconds(500);
#define kVBlankDuration scaledHost(kVBlankDurationReal)
    constexpr uint64_t kAlarmTickMicroseconds = 64u;
    constexpr uint32_t kDebugPublishDispatchInterval = 4096u;

    constexpr uint64_t microsecondsToEeCycles(uint64_t microseconds)
    {
        return (microseconds * EeScheduler::kEeClockHz + 999999ull) / 1000000ull;
    }

    std::chrono::nanoseconds eeCyclesToHostDuration(uint64_t cycles)
    {
        constexpr uint64_t kNanosecondsPerSecond = 1000000000ull;
        const uint64_t wholeSeconds = cycles / EeScheduler::kEeClockHz;
        const uint64_t remainingCycles = cycles % EeScheduler::kEeClockHz;
        const uint64_t remainingNanoseconds = (remainingCycles * kNanosecondsPerSecond + EeScheduler::kEeClockHz - 1u) / EeScheduler::kEeClockHz;
        return std::chrono::seconds(wholeSeconds) + std::chrono::nanoseconds(remainingNanoseconds);
    }

    constexpr uint64_t kVBlankDurationCycles = microsecondsToEeCycles(500u);
    constexpr uint64_t kAlarmTickCycles = microsecondsToEeCycles(kAlarmTickMicroseconds);

    template <typename Map>
    int allocatePositiveId(int &nextId, const Map &objects)
    {
        const int first = std::max(1, nextId);
        int candidate = first;
        do
        {
            if (!objects.contains(candidate))
            {
                nextId = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
                return candidate;
            }
            candidate = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
        } while (candidate != first);
        return 0;
    }
}

EeScheduler::EeScheduler(PS2Runtime &runtime)
    : m_runtime(runtime), m_eeCycle(runtime.m_eeClock.cycle), m_checkpointPending(runtime.m_eeClock.checkpointPending),
      m_quietUntilCycle(runtime.m_eeClock.quietUntilCycle)
{
    // buzz-native: the IOP runs in batches of kIopBatchEeCycles, counted here as the EE timers are;
    // PS2X_IOP_BATCH=N changes the batch (IOP cycles, eight EE cycles each), PS2X_IOP_LAZY=0 counts at every checkpoint.
    m_iopBatchCycles = kIopBatchEeCycles;
    const char *lazy = std::getenv("PS2X_IOP_LAZY");
    if (lazy && std::atoi(lazy) == 0)
        m_iopBatchCycles = 0u;
    else if (std::getenv("PS2X_IOP_BATCH"))
    {
        const char *batch = std::getenv("PS2X_IOP_BATCH");
        const long value = std::atol(batch);
        m_iopBatchCycles = 8u * static_cast<uint64_t>(value > 0 ? value : 1);
    }
    // the EE timers and GIF_STAT live in PS2Memory, which does not know this scheduler (ps2_memory.cpp)
    buzz::g_eeClockOwner = this;
    buzz::g_eeClockHook = [](void *owner, bool sync)
    {
        EeScheduler *self = static_cast<EeScheduler *>(owner);
        if (sync)
            self->syncCycles();
        self->endQuiet();
    };
}

EeScheduler::~EeScheduler()
{
    if (buzz::g_eeClockOwner == this)
        buzz::g_eeClockOwner = nullptr, buzz::g_eeClockHook = nullptr;
    requestStop();
}

void EeScheduler::reset(uint8_t *rdram, const R5900Context &mainContext)
{
    m_executorThread = std::this_thread::get_id();
    m_rdram = rdram;
    m_readyQueues = {};
    m_threads.clear();
    m_semaphores.clear();
    m_eventFlags.clear();
    m_alarms.clear();
    m_intcHandlers.clear();
    m_dmacHandlers.clear();
    m_nextThreadId = kFirstThreadId;
    m_nextInvocationThreadId = -1;
    m_nextSemaphoreId = 1;
    m_nextEventFlagId = 1;
    m_nextAlarmId = 1;
    m_nextIntcHandlerId = 1;
    m_nextDmacHandlerId = 1;
    m_intcHeadOrder = 0;
    m_intcTailOrder = 1000;
    m_dmacHeadOrder = 0;
    m_dmacTailOrder = 1000;
    m_enabledIntcMask = 0xFFFFFFFFu;
    m_enabledDmacMask = 0xFFFFFFFFu;
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    m_insideInterrupt = false;
    m_pendingEeTimerInterrupts = 0u;
    m_eeCycle = 0u;
    m_syncedCycle = 0u;
    endQuiet();
    m_sliceEndCycle = kDefaultTimeSliceCycles;
    m_stopRequested.store(false, std::memory_order_release);
    m_checkpointPending.store(false, std::memory_order_release);
    m_debugPublishCountdown = 0u;
    {
        std::lock_guard lock(m_eventMutex);
        m_events.clear();
        m_deadlines.clear();
        m_pendingInvocations.clear();
    }
    m_eventSequence = 0;
    m_invocationSequence = 0;
    m_vsyncTick = 0;
    m_palVBlankRate.store(false, std::memory_order_relaxed);
    m_vsyncFlagAddress = 0;
    m_vsyncTickAddress = 0;
    m_gsVSyncCallback = 0;
    m_gsVSyncCallbackGp = 0;
    m_gsVSyncCallbackSp = 0;
    m_runtime.memory().gs().vsyncTick.store(0u, std::memory_order_release);
    m_runtime.memory().resetEeTimers();

    GuestThread main{};
    main.id = kMainThreadId;
    main.context = mainContext;
    main.entry = mainContext.pc;
    // $sp is live execution state, not the stable initial stack descriptor
    // returned by ReferThreadStatus. SetupThread records that metadata.
    main.stack = 0u;
    main.gp = getRegU32(&mainContext, 28);
    main.initialPriority = 0;
    main.currentPriority = 0;
    main.status = EeThreadStatus::Ready;
    m_threads.emplace(main.id, std::move(main));
    m_readyQueues[0].push_back(kMainThreadId);
    scheduleEvent(m_eeCycle + microsecondsToEeCycles(kNtscVBlankPeriodMicroseconds),
                  std::chrono::steady_clock::now() + scaledHost(std::chrono::microseconds(kNtscVBlankPeriodMicroseconds)),
                  EeEvent{EeEventType::VBlankStart, 0, 0});
    publishSnapshot();
}

void EeScheduler::run()
{
    assertExecutor();
    m_running.store(true, std::memory_order_release);

    while (!m_stopRequested.load(std::memory_order_acquire))
    {
        processPendingEvents();
        if (m_stopRequested.load(std::memory_order_acquire))
        {
            break;
        }

        if (m_currentThreadId == 0)
        {
            GuestThread *next = selectReady();
            if (!next && m_pendingInvocations.empty())
            {
                copyMainContextToRuntime();
                publishIdleDebugContext();
                publishSnapshot();
                waitForEvent();
                continue;
            }
            if (next)
            {
                makeRunning(*next);
            }
            else
            {
                GuestThread *owner = &acquireInvocationThread();
                GuestInvocation invocation = std::move(m_pendingInvocations.front());
                m_pendingInvocations.pop_front();
                if (invocation.context.pc == g_rwVblHandler)
                    ++buzz::g_vblHandlerStarts;
                owner->status = EeThreadStatus::Running;
                m_currentThreadId = owner->id;
                renewTimeSlice();
                if (getRegU32(&invocation.context, 29) == 0u)
                {
                    SET_GPR_U32(&invocation.context, 29, invocationStackTop());
                }
                owner->invocations.push_back(std::move(invocation));
            }
        }

        GuestThread *running = currentThread();
        assert(running != nullptr);
        if (running->resumeCompletion)
        {
            auto completion = std::move(running->resumeCompletion);
            running->resumeCompletion = {};
            try
            {
                completion(running->activeContext());
            }
            catch (const EeDispatcherTransfer &)
            {
            }
            if (m_currentThreadId == 0)
            {
                continue;
            }
        }
        R5900Context &context = running->activeContext();
        if (m_debugPublishCountdown == 0u)
        {
            copyMainContextToRuntime();
            publishSnapshot();
            m_debugPublishCountdown = kDebugPublishDispatchInterval - 1u;
        }
        else
        {
            --m_debugPublishCountdown;
        }

        publishDebugContext(context);

        if (context.pc == 0u)
        {
            if (!running->invocations.empty())
            {
                GuestInvocation completed = std::move(running->invocations.back());
                running->invocations.pop_back();
                if (g_rwTracking != 0 && completed.kind == GuestInvocationKind::Interrupt)
                {
                    rwTrace(m_rdram, m_vsyncTick, g_rwTracking == 1 ? "vbl-end" : "dmac-end", 0u);
                    g_rwTracking = 0;
                }
                if (completed.onComplete)
                {
                    try
                    {
                        completed.onComplete(completed.context, running->activeContext());
                    }
                    catch (const EeDispatcherTransfer &)
                    {
                    }
                }
                continue;
            }
            // Returning from the entry point is a normal exit, but a null call or corrupt $ra lands here too.
            if (running->id > 0)
                std::cerr << "[EeScheduler] thread " << running->id << " reached pc=0 from branch_pc=0x" << std::hex
                      << context.branch_pc << " ra=0x" << getRegU32(&context, 31) << std::dec
                      << "; treating as thread exit" << std::endl;
            makeDormant(*running);
            m_currentThreadId = 0;
            copyMainContextToRuntime();
            publishIdleDebugContext();
            publishSnapshot();
            continue;
        }

        // buzz-native: like the CPU, take interrupts only while the running context has them enabled (EIE).
        // RenderWare edits its DMA queue between DI and EI; a DMAC/VBlank handler injected inside that window
        // corrupted the queue's in-flight count and the render loop then waited forever (menu freeze).
        if (!m_pendingInvocations.empty() && running->invocations.empty() &&
            (context.cop0_status & 0x10000u) != 0u)
        {
            GuestInvocation invocation = std::move(m_pendingInvocations.front());
            m_pendingInvocations.pop_front();
            if (invocation.context.pc == g_rwVblHandler || invocation.context.pc == g_rwDmacHandler)
            {
                rwTrace(m_rdram, m_vsyncTick, invocation.context.pc == g_rwVblHandler ? "vbl-start" : "dmac-start",
                        getRegU32(&invocation.context, 4));
                g_rwTracking = invocation.context.pc == g_rwVblHandler ? 1 : 2;
            }
            if (invocation.context.pc == g_rwVblHandler)
            {
                ++buzz::g_vblHandlerStarts;
                if (getRegU32(&invocation.context, 4) != 2u)
                    ++buzz::g_vblHandlerA0Bad;
            }
            if (getRegU32(&invocation.context, 29) == 0u)
            {
                SET_GPR_U32(&invocation.context, 29, invocationStackTop());
            }
            running->invocations.push_back(std::move(invocation));
            continue;
        }

        // buzz-native: RenderWare's DMA flush loop (in _rwDMAForceBufferSwap; 0x33a9d8-0x33aa10 in SCES-553.86) only polls the queue cursor and
        // the in-flight count, which change in interrupt handlers. While it would keep spinning, jump the EE clock
        // to the next event (or the end of the time slice) instead of emulating every turn. PS2X_IDLE_SKIP=0 disables.
        if (context.pc == g_rwFlushLoop && g_rwFlushLoop != 0u && running->invocations.empty() && m_pendingInvocations.empty() &&
            !m_checkpointPending.load(std::memory_order_acquire))
        {
            static const bool s_idleSkip = !(std::getenv("PS2X_IDLE_SKIP") && std::atoi(std::getenv("PS2X_IDLE_SKIP")) == 0);
            const uint32_t gp = getRegU32(&context, 28);
            const auto word = [this](uint32_t address)
            {
                uint32_t value = 0;
                std::memcpy(&value, m_rdram + (address & 0x1FFFFFCu), sizeof(value));
                return value;
            };
            const bool isRwFlushLoop = word(g_rwFlushLoop) == g_rwFlushLoopWord && word(g_rwFlushLoopBranch) == 0x1600fff1u;
            if (s_idleSkip && isRwFlushLoop && word(gp - g_rwOffYield) == 0u &&
                (word(gp - g_rwOffDispatchPtr) != word(gp - g_rwOffDispatchEnd) || (word(gp - g_rwOffDispatching) & 0xFFu) != 0u))
            {
                // PS2X_WAIT_BLOCK=1 (rw_wait.cpp): asleep until the next event or deadline
                static const bool s_waitBlock = std::getenv("PS2X_WAIT_BLOCK") && std::atoi(std::getenv("PS2X_WAIT_BLOCK")) != 0;
                uint64_t target = s_waitBlock && blockGuestSpin() ? m_eeCycle : m_sliceEndCycle;
                const uint64_t nextEvent = m_nextDeadlineCycle.load(std::memory_order_acquire);
                if (nextEvent != 0u)
                    target = std::min(target, nextEvent);
                syncCycles();
                const uint64_t timerCycles = m_runtime.memory().cyclesUntilNextEeTimerInterrupt();
                if (timerCycles != std::numeric_limits<uint64_t>::max())
                    target = std::min(target, m_eeCycle + std::max<uint64_t>(timerCycles, 1u));
                if (target > m_eeCycle)
                {
                    uint64_t remaining = target - m_eeCycle;
                    buzz::g_idleSkippedCycles += remaining;
                    while (remaining > 0u)
                    {
                        const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(remaining, 1u << 30));
                        accountCycles(step);
                        remaining -= step;
                    }
                }
                // then what the dispatch loop does after a guest function: events, then time-slice preemption
                (void)checkpointDue(1u);
                processPendingEvents();
                if (m_rescheduleRequested && m_currentThreadId != 0)
                {
                    GuestThread *preempted = currentThread();
                    enqueueReady(*preempted, !m_timeSliceExpired);
                    m_currentThreadId = 0;
                    m_rescheduleRequested = false;
                    m_timeSliceExpired = false;
                }
                continue;
            }
        }

        buzzWatchCheck(m_rdram, "dispatch", context.pc);

        // buzz-native debug: PS2X_PC_TRACE=tick logs the next 3000 dispatches (thread, depth, pc, ra) from that VBlank on
        static uint64_t s_pcTraceFrom = std::getenv("PS2X_PC_TRACE") ? std::strtoull(std::getenv("PS2X_PC_TRACE"), nullptr, 10) : 0u;
        static int s_pcTraced = 0;
        {
            // the control socket's "trace" command (re)arms it at the current tick
            if (buzz::g_pcTraceArm.exchange(0u, std::memory_order_relaxed))
            {
                s_pcTraceFrom = m_vsyncTick ? m_vsyncTick : 1u;
                s_pcTraced = 0;
            }
            if (s_pcTraceFrom != 0u && m_vsyncTick >= s_pcTraceFrom && s_pcTraced < 3000)
            {
                ++s_pcTraced;
                if (s_pcTraced == 1 || (s_pcTraced == 2000))
                {
                    // guest stack scan: words that look like return addresses into the game code
                    const uint32_t sp = getRegU32(&context, 29);
                    std::fprintf(stderr, "[pc-stack] tid=%d sp=0x%x:", running->id, sp);
                    for (uint32_t off = 0; off < 0x800u; off += 4u)
                    {
                        uint32_t word = 0;
                        std::memcpy(&word, m_rdram + ((sp + off) & 0x1FFFFFCu), 4);
                        if (word >= 0x100000u && word < 0x400000u && (word & 3u) == 0u)
                            std::fprintf(stderr, " +%x=0x%x", off, word);
                    }
                    std::fprintf(stderr, "\n");
                }
                std::fprintf(stderr, "[pc] t=%llu tid=%d d=%zu pc=0x%x ra=0x%x v0=0x%x a0=0x%x\n",
                             static_cast<unsigned long long>(m_vsyncTick), running->id, running->invocations.size(), context.pc,
                             getRegU32(&context, 31), getRegU32(&context, 2), getRegU32(&context, 4));
            }
        }

        // buzz-native debug: ring of recent dispatches, printed when a thread lands on a missing target
        struct DispatchRecord
        {
            int tid;
            uint32_t depth, pc, ra, v1, sp, status;
            int kind;
        };
        static std::array<DispatchRecord, 64> s_dispatchRing{};
        static uint32_t s_dispatchPos = 0;
        s_dispatchRing[s_dispatchPos++ & 63u] = {running->id, static_cast<uint32_t>(running->invocations.size()), context.pc,
                                                 getRegU32(&context, 31), getRegU32(&context, 3), getRegU32(&context, 29),
                                                 context.cop0_status,
                                                 running->invocations.empty() ? -1 : static_cast<int>(running->invocations.back().kind)};
        // debug: PS2X_RING_AT=0xPC dumps the dispatch ring the first time the main context is at pc == ra == PC
        {
            static const uint32_t s_ringAt = std::getenv("PS2X_RING_AT") ? static_cast<uint32_t>(std::strtoul(std::getenv("PS2X_RING_AT"), nullptr, 0)) : 0u;
            static bool s_ringDumped = false;
            if (s_ringAt != 0u && !s_ringDumped && running->invocations.empty() && context.pc == s_ringAt &&
                getRegU32(&context, 31) == s_ringAt)
            {
                s_ringDumped = true;
                std::fprintf(stderr, "[ring-at] tick=%llu\n", static_cast<unsigned long long>(m_vsyncTick));
                for (uint32_t i = 0; i < 64u; ++i)
                {
                    const DispatchRecord &r = s_dispatchRing[(s_dispatchPos + i) & 63u];
                    std::fprintf(stderr, "[dispatch-ring] tid=%d depth=%u kind=%d pc=0x%x ra=0x%x v1=0x%x sp=0x%x status=0x%x\n",
                                 r.tid, r.depth, r.kind, r.pc, r.ra, r.v1, r.sp, r.status);
                }
            }
        }
        if (!m_runtime.hasFunction(context.pc))
        {
            if (running->invocations.empty())
            {
                for (uint32_t i = 0; i < 64u; ++i)
                {
                    const DispatchRecord &r = s_dispatchRing[(s_dispatchPos + i) & 63u];
                    std::fprintf(stderr, "[dispatch-ring] tid=%d depth=%u kind=%d pc=0x%x ra=0x%x v1=0x%x sp=0x%x status=0x%x\n",
                                 r.tid, r.depth, r.kind, r.pc, r.ra, r.v1, r.sp, r.status);
                }
            }
            if (!running->invocations.empty())
            {
                context.pc = 0u;
            }
            else
            {
                m_runtime.reportMissingFunction(m_rdram,
                                                &context,
                                                context.pc,
                                                context.pc,
                                                PS2Runtime::GuestBranchKind::DirectJump,
                                                "EE scheduler");
                makeDormant(*running);
                m_currentThreadId = 0;
            }
            continue;
        }
        PS2Runtime::RecompiledFunction function = m_runtime.lookupFunction(context.pc);
        if (buzz::g_recompStatOn) [[unlikely]]
        {
            static auto last = std::chrono::steady_clock::now();
            static uint64_t before[6] = {};
            if ((++buzz::g_recompStat[5] & 0xFFu) == 0u)
            {
                const auto now = std::chrono::steady_clock::now();
                const double s = std::chrono::duration<double>(now - last).count();
                if (s >= 10.0)
                {
                    uint64_t d[6];
                    for (int i = 0; i < 6; ++i) { d[i] = buzz::g_recompStat[i] - before[i]; before[i] = buzz::g_recompStat[i]; }
                    std::fprintf(stderr, "[recomp] per s: dispatch=%.0f calls=%.0f checkpoint=%.0f jumps=%.0f unwound=%.0f loop=%.0f\n",
                                 d[0] / s, d[1] / s, d[2] / s, d[3] / s, d[4] / s, d[5] / s);
                    last = now;
                }
            }
        }

        if (checkpointDue(kGuestDispatchCycles))
        {
            continue;
        }

        try
        {
            m_insideInterrupt = !running->invocations.empty() && running->invocations.back().kind == GuestInvocationKind::Interrupt;
            m_guestExecuting.store(true, std::memory_order_release);
            function(m_rdram, &context, &m_runtime);
            // buzz-native: a fragment that returned to resume at another one (3 270 times per image,
            // mostly returns after the host stack was unwound). While this loop's next turn would do nothing but
            // dispatch context.pc on the same thread and context (no event, timer interrupt, preemption, pending
            // invocation, snapshot or diagnostic), do just that here: same checkpoint charge, same debug records.
            // PS2X_FAST_RESUME=0 goes back through the whole loop.
            static const bool s_fastResume = !(std::getenv("PS2X_FAST_RESUME") && std::atoi(std::getenv("PS2X_FAST_RESUME")) == 0) &&
                                             !std::getenv("PS2X_WATCH") && !std::getenv("PS2X_RING_AT");
            const int runningId = running->id;
            while (s_fastResume && !m_checkpointPending.load(std::memory_order_acquire) && m_pendingEeTimerInterrupts == 0u &&
                   !m_stopRequested.load(std::memory_order_acquire) && !m_rescheduleRequested &&
                   m_currentThreadId == runningId && !running->resumeCompletion && &running->activeContext() == &context &&
                   m_debugPublishCountdown != 0u && context.pc != 0u && context.pc != g_rwFlushLoop &&
                   m_pendingInvocations.empty() && s_pcTraceFrom == 0u &&
                   buzz::g_pcTraceArm.load(std::memory_order_relaxed) == 0u && !buzz::g_recompStatOn)
            {
                const PS2Runtime::RecompiledFunction next = buzz::recompiledFunctionAt(context.pc);
                if (next == nullptr)
                    break;
                --m_debugPublishCountdown;
                publishDebugContext(context);
                s_dispatchRing[s_dispatchPos++ & 63u] = {runningId, static_cast<uint32_t>(running->invocations.size()), context.pc,
                                                         getRegU32(&context, 31), getRegU32(&context, 3), getRegU32(&context, 29),
                                                         context.cop0_status,
                                                         running->invocations.empty() ? -1 : static_cast<int>(running->invocations.back().kind)};
                if (buzz::g_dispatchHistoryOn) [[unlikely]]
                    (void)m_runtime.lookupFunction(context.pc);
                const bool insideInterrupt = m_insideInterrupt;
                m_insideInterrupt = false;
                if (checkpointDue(kGuestDispatchCycles))
                    break;
                m_insideInterrupt = insideInterrupt;
                next(m_rdram, &context, &m_runtime);
            }
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (const EeDispatcherTransfer &)
        {
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (...)
        {
            m_guestExecuting.store(false, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
            publishSnapshot();
            throw;
        }

        processPendingEvents();
        if (m_rescheduleRequested && m_currentThreadId != 0)
        {
            GuestThread *preempted = currentThread();
            assert(preempted != nullptr);
            enqueueReady(*preempted, !m_timeSliceExpired);
            m_currentThreadId = 0;
            m_rescheduleRequested = false;
            m_timeSliceExpired = false;
        }
    }

    m_guestExecuting.store(false, std::memory_order_release);
    m_running.store(false, std::memory_order_release);
    copyMainContextToRuntime();
    publishSnapshot();
}

void EeScheduler::requestStop()
{
    m_stopRequested.store(true, std::memory_order_release);
    m_checkpointPending.store(true, std::memory_order_release);
    m_eventCv.notify_all();
}

void EeScheduler::postEvent(EeEvent event)
{
    if (event.type == EeEventType::Stop)
    {
        requestStop();
        return;
    }

    {
        std::lock_guard lock(m_eventMutex);
        m_events.push_back(event);
        m_checkpointPending.store(true, std::memory_order_release);
    }
    m_eventCv.notify_one();
}

bool EeScheduler::checkpointSlow() noexcept
{
    syncCycles();
    const bool due = [this]() noexcept
    {
        // buzz-native: every true result makes the generated code hand control back to this scheduler (a transfer);
        // PS2Runtime::dispatchGuestBranch counts them to tell a transfer from a native stub that left pc untouched.
        if (m_checkpointPending.load(std::memory_order_acquire) ||
            m_stopRequested.load(std::memory_order_acquire))
        {
            ++buzz::g_checkpointTransfers;
            return true;
        }

        if (m_spinCtx != nullptr && m_spinCtx->pc == m_spinPc && !m_insideInterrupt)
        {
            m_spinCtx = nullptr;
            ++buzz::g_checkpointTransfers;
            return true;
        }

        const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
        if (nextEventCycle != 0u && m_eeCycle >= nextEventCycle)
        {
            m_checkpointPending.store(true, std::memory_order_release);
            ++buzz::g_checkpointTransfers;
            return true;
        }

        if (m_eeCycle < m_sliceEndCycle)
        {
            return false;
        }

        const GuestThread *running = currentThread();
        if (running != nullptr && hasReadyAtOrAbovePriority(running->currentPriority))
        {
            m_rescheduleRequested = true;
            m_timeSliceExpired = true;
            ++buzz::g_checkpointTransfers;
            return true;
        }

        renewTimeSlice();
        return false;
    }();
    updateQuiet();
    return due;
}

// The first cycle at which a checkpoint has more to do than count: all four thresholds are absolute cycles that only
// move later once reached, so a stale value is early at worst (one full checkpoint, which recomputes it). Whatever
// moves one earlier calls endQuiet: a new deadline, an armed spin, a timer register access, GIF_STAT's FQC.
void EeScheduler::updateQuiet() noexcept
{
    uint64_t quiet = 0u;
    if (m_iopBatchCycles != 0u && m_spinCtx == nullptr)
    {
        quiet = std::min(m_sliceEndCycle, m_eeCycle + (m_iopBatchCycles - m_iopPendingCycles));
        const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
        if (nextEventCycle != 0u)
            quiet = std::min(quiet, nextEventCycle);
        // after syncCycles: the cycles left before the timers' horizon (PS2Memory::advanceEeTimers)
        const uint64_t timerCycles = m_runtime.memory().cyclesUntilNextEeTimerInterrupt();
        if (timerCycles != std::numeric_limits<uint64_t>::max())
            quiet = std::min(quiet, m_eeCycle + timerCycles);
    }
    m_quietUntilCycle.store(quiet, std::memory_order_relaxed);
}

void EeScheduler::accountCycles(uint32_t cycles) noexcept
{
    m_eeCycle += std::max<uint64_t>(1u, cycles);
    syncCycles();
    flushIopCycles();
}

void EeScheduler::syncCycles() noexcept
{
    const uint64_t elapsed = m_eeCycle - m_syncedCycle;
    if (elapsed == 0u)
        return;
    m_syncedCycle = m_eeCycle;
    m_pendingEeTimerInterrupts |= m_runtime.memory().advanceEeTimers(elapsed);
    if (m_iopBatchCycles == 0u)
        m_runtime.advanceIopEeCycles(elapsed);
    else if ((m_iopPendingCycles += elapsed) >= m_iopBatchCycles)
    {
        m_runtime.advanceIopEeCycles(m_iopPendingCycles);
        m_iopPendingCycles = 0u;
    }
    if (m_pendingEeTimerInterrupts != 0u)
    {
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::flushIopCycles() noexcept
{
    if (m_iopPendingCycles == 0u)
        return;
    const uint64_t pending = m_iopPendingCycles;
    m_iopPendingCycles = 0u;
    m_runtime.advanceIopEeCycles(pending);
}

void EeScheduler::armGuestSpin(R5900Context *ctx, uint32_t pc) noexcept
{
    m_spinCtx = ctx;
    m_spinPc = pc;
    endQuiet();
}

// buzz-native: what the guest loop would see while spinning can only change through an interrupt handler, a deadline
// or another guest thread, all of which run on this executor: sleeping until the next one of them leaves the guest
// where it was. Spinning advanced EE time by the cycles of each iteration; the host time slept counts instead, up to
// the deadline (an EE timer or alarm still fires at its cycle).
bool EeScheduler::blockGuestSpin()
{
    assertExecutor();
    if (m_checkpointPending.load(std::memory_order_acquire) || m_pendingEeTimerInterrupts != 0u || m_insideInterrupt ||
        m_stopRequested.load(std::memory_order_acquire))
        return false;
    const GuestThread *running = currentThread();
    if (running == nullptr || hasReadyAtOrAbovePriority(running->currentPriority))
        return false; // the time slice would hand over to that thread
    std::unique_lock lock(m_eventMutex);
    if (!m_events.empty())
        return false;
    uint64_t deadlineCycle = 0u;
    auto hostDeadline = std::chrono::steady_clock::time_point::max();
    const auto start = std::chrono::steady_clock::now();
    if (!m_deadlines.empty())
    {
        const auto next = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                           [](const ScheduledEvent &left, const ScheduledEvent &right)
                                           { return left.deadlineCycle != right.deadlineCycle ? left.deadlineCycle < right.deadlineCycle
                                                                                              : left.sequence < right.sequence; });
        deadlineCycle = next->deadlineCycle;
        hostDeadline = next->hostDeadline;
    }
    syncCycles();
    const uint64_t timerCycles = m_runtime.memory().cyclesUntilNextEeTimerInterrupt();
    if (timerCycles != std::numeric_limits<uint64_t>::max())
    {
        const auto timerHostDeadline = start + scaledHost(eeCyclesToHostDuration(timerCycles));
        if (timerHostDeadline < hostDeadline)
        {
            deadlineCycle = m_eeCycle + timerCycles;
            hostDeadline = timerHostDeadline;
        }
    }
    const bool hasDeadline = hostDeadline != std::chrono::steady_clock::time_point::max();
    if (hasDeadline && deadlineCycle <= m_eeCycle)
        return false;
    const bool signaled = m_eventCv.wait_until(lock, hostDeadline, [this]()
                                               { return !m_events.empty() || m_stopRequested.load(std::memory_order_acquire); });
    lock.unlock();
    const auto slept = std::chrono::steady_clock::now() - start;
    buzz::g_guestBlockNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(slept).count()),
                                   std::memory_order_relaxed);
    buzz::g_guestBlocks.fetch_add(1u, std::memory_order_relaxed);
    const double eeSeconds = std::chrono::duration<double>(slept).count() * hostSpeed();
    uint64_t cycles = static_cast<uint64_t>(eeSeconds * static_cast<double>(kEeClockHz));
    if (hasDeadline && (!signaled || m_eeCycle + cycles > deadlineCycle))
        cycles = deadlineCycle - m_eeCycle;
    while (cycles > 0u)
    {
        const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(cycles, std::numeric_limits<uint32_t>::max()));
        accountCycles(step);
        cycles -= step;
    }
    m_checkpointPending.store(true, std::memory_order_release);
    return true;
}

bool EeScheduler::isExecutingGuest() const noexcept
{
    return m_guestExecuting.load(std::memory_order_acquire);
}

void EeScheduler::setupCurrentThread(uint32_t stack, uint32_t stackSize, uint32_t gp)
{
    assertExecutor();
    GuestThread *target = currentThread();
    if (!target)
    {
        return;
    }

    target->stack = stack;
    target->stackSize = stackSize;
    target->gp = gp;
    publishSnapshot();
}

int EeScheduler::createThread(const EeThreadCreateParams &params)
{
    assertExecutor();
    if (params.priority < 1 || params.priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    const int id = allocateThreadId();
    if (id == 0)
    {
        return KE_ERROR;
    }

    GuestThread thread{};
    thread.id = id;
    thread.entry = params.entry;
    thread.stack = params.stack;
    thread.stackSize = params.stackSize;
    thread.gp = params.gp;
    thread.attr = params.attr;
    thread.option = params.option;
    thread.initialPriority = params.priority;
    thread.currentPriority = params.priority;
    thread.status = EeThreadStatus::Dormant;
    m_threads.emplace(id, std::move(thread));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteThread(int id, uint32_t &ownedStack)
{
    assertExecutor();
    ownedStack = 0;
    if (id <= kMainThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    auto it = m_threads.find(id);
    if (it == m_threads.end())
    {
        return KE_UNKNOWN_THID;
    }
    if (it->second.status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }
    if (it->second.ownsStack)
    {
        ownedStack = it->second.stack;
    }
    m_threads.erase(it);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::startThread(int id, uint32_t arg, const R5900Context &caller, bool interruptSafe)
{
    assertExecutor();
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }

    target->context = R5900Context{};
    target->context.pc = target->entry;
    target->arg = arg;
    target->suspendCount = 0;
    target->wakeupCount = 0;
    target->wait = {};
    SET_GPR_U32(&target->context, 4, arg);
    SET_GPR_U32(&target->context, 28, target->gp != 0u ? target->gp : getRegU32(&caller, 28));
    const uint32_t stackTop = target->stack != 0u
                                  ? (target->stack + target->stackSize) & ~0xFu
                                  : getRegU32(&caller, 29);
    SET_GPR_U32(&target->context, 29, stackTop);
    SET_GPR_U32(&target->context, 31, 0u);
    enqueueReady(*target);
    requestPreemptionIfHigher(*target, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

[[noreturn]] void EeScheduler::exitCurrent(bool deleteThreadRecord)
{
    assertExecutor();
    GuestThread *exiting = currentThread();
    assert(exiting != nullptr);
    const int id = exiting->id;
    const uint32_t ownedStack = deleteThreadRecord && exiting->ownsStack ? exiting->stack : 0u;
    makeDormant(*exiting);
    m_currentThreadId = 0;
    if (deleteThreadRecord && id != kMainThreadId)
    {
        m_threads.erase(id);
    }
    if (ownedStack != 0u)
    {
        m_runtime.guestFree(ownedStack);
    }
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

int EeScheduler::terminateThread(int id, uint32_t &ownedStack, bool interruptSafe)
{
    assertExecutor();
    ownedStack = 0;
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if (target->ownsStack)
    {
        ownedStack = target->stack;
        target->ownsStack = false;
    }
    makeDormant(*target);
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::suspendThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }

    ++target->suspendCount;
    switch (target->status)
    {
    case EeThreadStatus::Running:
        target->status = EeThreadStatus::Suspended;
        m_currentThreadId = 0;
        m_rescheduleRequested = true;
        break;
    case EeThreadStatus::Ready:
        removeReady(*target);
        target->status = EeThreadStatus::Suspended;
        break;
    case EeThreadStatus::Waiting:
        target->status = EeThreadStatus::WaitingSuspended;
        break;
    case EeThreadStatus::WaitingSuspended:
    case EeThreadStatus::Suspended:
        break;
    case EeThreadStatus::Dormant:
        break;
    }
    if (interruptSafe && m_insideInterrupt)
    {
        m_rescheduleRequested = true;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::resumeThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->suspendCount == 0)
    {
        return KE_NOT_SUSPEND;
    }
    --target->suspendCount;
    if (target->suspendCount != 0)
    {
        return KE_OK;
    }
    if (target->status == EeThreadStatus::WaitingSuspended)
    {
        target->status = EeThreadStatus::Waiting;
    }
    else if (target->status == EeThreadStatus::Suspended)
    {
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::sleepCurrent()
{
    assertExecutor();
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (self->wakeupCount != 0u)
    {
        --self->wakeupCount;
        // The EE kernel's SleepThread returns the caller's thread id.
        setReturnS32(&self->activeContext(), self->id);
        return;
    }
    blockCurrent(EeWaitState{EeWaitReason::Sleep, std::monostate{}});
}

int EeScheduler::wakeupThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if ((target->status == EeThreadStatus::Waiting || target->status == EeThreadStatus::WaitingSuspended) &&
        target->wait.reason == EeWaitReason::Sleep)
    {
        makeReady(*target, target->id, interruptSafe);
    }
    else
    {
        ++target->wakeupCount;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::cancelWakeup(int id)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    const int old = static_cast<int>(target->wakeupCount);
    target->wakeupCount = 0;
    publishSnapshot();
    return old;
}

int EeScheduler::changePriority(int id, int priority, bool interruptSafe, int &oldPriority)
{
    assertExecutor();
    if (priority < 1 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    oldPriority = target->currentPriority;
    if (target->status == EeThreadStatus::Ready)
    {
        removeReady(*target);
        target->currentPriority = priority;
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    else
    {
        target->currentPriority = priority;
        if (target->status == EeThreadStatus::Running)
        {
            for (int p = 0; p < target->currentPriority; ++p)
            {
                if (!m_readyQueues[p].empty())
                {
                    m_rescheduleRequested = true;
                    break;
                }
            }
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::rotateReadyQueue(int priority, bool interruptSafe)
{
    assertExecutor();
    if (priority == 0)
    {
        const GuestThread *self = currentThread();
        priority = self ? self->currentPriority : 0;
    }
    if (priority < 0 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    GuestThread *self = currentThread();
    if (self && self->currentPriority == priority)
    {
        enqueueReady(*self);
        m_currentThreadId = 0;
        m_rescheduleRequested = true;
    }
    else
    {
        auto &queue = m_readyQueues[priority];
        if (queue.size() > 1u)
        {
            const int head = queue.front();
            queue.pop_front();
            queue.push_back(head);
        }
    }
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::releaseWait(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Waiting && target->status != EeThreadStatus::WaitingSuspended)
    {
        return KE_NOT_WAIT;
    }
    removeFromWaitObject(*target);
    makeReady(*target, KE_RELEASE_WAIT, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::transferIfRequested(bool interruptSafe)
{
    assertExecutor();
    if (interruptSafe || m_insideInterrupt || !m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId != 0)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        enqueueReady(*self, true);
        m_currentThreadId = 0;
    }
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

int EeScheduler::createSemaphore(int initCount, int maxCount, uint32_t attr, uint32_t option)
{
    assertExecutor();
    if (maxCount <= 0 || initCount < 0 || initCount > maxCount)
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextSemaphoreId, m_semaphores);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeSemaphore semaphore{};
    semaphore.id = id;
    semaphore.count = initCount;
    semaphore.maxCount = maxCount;
    semaphore.initCount = initCount;
    semaphore.attr = attr;
    semaphore.option = option;
    m_semaphores.emplace(id, std::move(semaphore));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_semaphores.find(id);
    if (it == m_semaphores.end())
    {
        return KE_UNKNOWN_SEMID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_semaphores.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return id;
}

int EeScheduler::signalSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (!object->waiters.empty())
    {
        const int waiterId = object->waiters.front();
        object->waiters.pop_front();
        GuestThread *waiter = thread(waiterId);
        assert(waiter != nullptr);
        makeReady(*waiter, id, interruptSafe);
        publishSnapshot();
        return id;
    }
    if (object->count == object->maxCount)
    {
        return KE_SEMA_OVF;
    }
    ++object->count;
    publishSnapshot();
    return id;
}

int EeScheduler::pollSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (object->count == 0)
    {
        return KE_SEMA_ZERO;
    }
    --object->count;
    publishSnapshot();
    return id;
}

void EeScheduler::waitSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), KE_UNKNOWN_SEMID);
        return;
    }
    if (object->count != 0)
    {
        --object->count;
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), id);
        publishSnapshot();
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    object->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::Semaphore, EeSemaphoreWait{id}});
}

int EeScheduler::createEventFlag(uint32_t initialBits, uint32_t attr, uint32_t option)
{
    assertExecutor();
    const int id = allocatePositiveId(m_nextEventFlagId, m_eventFlags);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeEventFlag flag{};
    flag.id = id;
    flag.attr = attr;
    flag.option = option;
    flag.initBits = initialBits;
    flag.bits = initialBits;
    m_eventFlags.emplace(id, std::move(flag));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteEventFlag(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_eventFlags.find(id);
    if (it == m_eventFlags.end())
    {
        return KE_UNKNOWN_EVFID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_eventFlags.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::setEventFlag(int id, uint32_t bits, bool interruptSafe)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits |= bits;
    finishEventWaiters(*flag, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::clearEventFlag(int id, uint32_t mask)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits &= mask;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::pollEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t &observedBits)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    if (!eventCondition(flag->bits, bits, mode))
    {
        return KE_EVF_COND;
    }
    observedBits = flag->bits;
    if ((mode & WEF_CLEAR_ALL) != 0u)
    {
        flag->bits = 0;
    }
    else if ((mode & WEF_CLEAR) != 0u)
    {
        flag->bits &= ~bits;
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::waitEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t resultAddress)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (!flag)
    {
        setReturnS32(&self->activeContext(), KE_UNKNOWN_EVFID);
        return;
    }
    if (eventCondition(flag->bits, bits, mode))
    {
        const uint32_t observed = flag->bits;
        writeGuestU32(resultAddress, observed);
        if ((mode & WEF_CLEAR_ALL) != 0u)
        {
            flag->bits = 0;
        }
        else if ((mode & WEF_CLEAR) != 0u)
        {
            flag->bits &= ~bits;
        }
        setReturnS32(&self->activeContext(), KE_OK);
        publishSnapshot();
        return;
    }
    flag->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::EventFlag,
                             EeEventFlagWait{id, bits, mode, resultAddress}});
}

int EeScheduler::setAlarm(uint16_t ticks,
                          uint32_t handler,
                          uint32_t argument,
                          uint32_t gp,
                          uint32_t sp)
{
    assertExecutor();
    if (handler == 0u || !m_runtime.hasFunction(handler))
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextAlarmId, m_alarms);
    if (id == 0)
    {
        return KE_ERROR;
    }
    m_alarms.emplace(id, EeAlarm{id, ticks, handler, argument, gp, sp});
    const uint64_t tickCount = ticks == 0u ? 1u : static_cast<uint64_t>(ticks);
    scheduleEvent(m_eeCycle + tickCount * kAlarmTickCycles,
                  std::chrono::steady_clock::now() + std::chrono::microseconds(tickCount * kAlarmTickMicroseconds),
                  EeEvent{EeEventType::Alarm, static_cast<uint32_t>(id), 0});
    return id;
}

int EeScheduler::cancelAlarm(int id)
{
    assertExecutor();
    if (m_alarms.erase(id) == 0u)
    {
        return KE_ERROR;
    }
    {
        std::lock_guard lock(m_eventMutex);
        std::erase_if(m_deadlines, [id](const ScheduledEvent &scheduled)
                      { return scheduled.event.type == EeEventType::Alarm &&
                               scheduled.event.id == static_cast<uint32_t>(id); });
        updateNextDeadline();
    }
    return KE_OK;
}

void EeScheduler::queueInvocation(GuestInvocation invocation)
{
    assertExecutor();
    invocation.sequence = ++m_invocationSequence;
    m_pendingInvocations.push_back(std::move(invocation));
    m_checkpointPending.store(true, std::memory_order_release);
}

[[noreturn]] void EeScheduler::invokeCurrent(GuestInvocation invocation)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    if (getRegU32(&invocation.context, 29) == 0u)
    {
        SET_GPR_U32(&invocation.context, 29, invocationStackTop());
    }
    invocation.sequence = ++m_invocationSequence;
    owner->invocations.push_back(std::move(invocation));
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

[[noreturn]] void EeScheduler::invokeCurrentSequence(std::vector<GuestInvocation> invocations)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    assert(!invocations.empty());
    for (auto it = invocations.rbegin(); it != invocations.rend(); ++it)
    {
        if (getRegU32(&it->context, 29) == 0u)
        {
            SET_GPR_U32(&it->context, 29, invocationStackTop());
        }
        it->sequence = ++m_invocationSequence;
        owner->invocations.push_back(std::move(*it));
    }
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

bool EeScheduler::hasInvocation(GuestInvocationKind kind, uint64_t tag) const
{
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        return false;
    }
    return std::any_of(owner->invocations.begin(), owner->invocations.end(),
                       [kind, tag](const GuestInvocation &invocation)
                       {
                           return invocation.kind == kind && invocation.tag == tag;
                       });
}

uint32_t EeScheduler::invocationStackTop()
{
    assertExecutor();
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        throw std::logic_error("EE invocation stack requested without a current guest context");
    }
    const size_t depth = owner ? owner->invocations.size() : 0u;
    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(owner->id)) << 32u) |
                         static_cast<uint32_t>(depth);
    const auto existing = m_invocationStackTops.find(key);
    if (existing != m_invocationStackTops.end())
    {
        return existing->second;
    }
    // A deleted thread can no longer run a callback, so its slots are free. Reuse them before
    // growing the fixed callback stack area: games that create a thread per movie or per streamed
    // resource get a new thread id every time and would otherwise exhaust it.
    for (auto it = m_invocationStackTops.begin(); it != m_invocationStackTops.end(); ++it)
    {
        const int previousOwner = static_cast<int32_t>(static_cast<uint32_t>(it->first >> 32u));
        if (!m_threads.contains(previousOwner))
        {
            auto slot = m_invocationStackTops.extract(it);
            const uint32_t reusedTop = slot.mapped();
            slot.key() = key;
            m_invocationStackTops.insert(std::move(slot));
            return reusedTop;
        }
    }
    constexpr uint32_t kInvocationStackSize = 0x4000u;
    const uint32_t top = m_runtime.reserveAsyncCallbackStack(kInvocationStackSize, 16u);
    if (top == 0u)
    {
        throw std::runtime_error("EE invocation stack space exhausted (thread=" +
                                 std::to_string(owner->id) + ", depth=" + std::to_string(depth) +
                                 ", slots=" + std::to_string(m_invocationStackTops.size()) + ")");
    }
    m_invocationStackTops.emplace(key, top);
    return top;
}

int EeScheduler::addIrqHandler(bool dmac,
                               uint32_t cause,
                               uint32_t handler,
                               bool append,
                               uint32_t argument,
                               uint32_t gp,
                               uint32_t sp)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    int &nextId = dmac ? m_nextDmacHandlerId : m_nextIntcHandlerId;
    const int id = allocatePositiveId(nextId, handlers);
    if (id == 0)
    {
        return KE_ERROR;
    }
    int &head = dmac ? m_dmacHeadOrder : m_intcHeadOrder;
    int &tail = dmac ? m_dmacTailOrder : m_intcTailOrder;
    handlers.emplace(id,
                     EeIrqHandler{id,
                                  cause,
                                  handler,
                                  argument,
                                  gp,
                                  sp,
                                  true,
                                  append ? ++tail : --head});
    return id;
}

int EeScheduler::removeIrqHandler(bool dmac, uint32_t cause, int id)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end() && it->second.cause == cause)
    {
        handlers.erase(it);
    }
    return KE_OK;
}

int EeScheduler::setIrqHandlerEnabled(bool dmac, int id, bool enabled)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end())
    {
        it->second.enabled = enabled;
    }
    return KE_OK;
}

int EeScheduler::setIrqCauseEnabled(bool dmac, uint32_t cause, bool enabled)
{
    assertExecutor();
    if (cause < 32u)
    {
        uint32_t &mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
        if (enabled)
        {
            mask |= 1u << cause;
        }
        else
        {
            mask &= ~(1u << cause);
        }
    }
    return KE_OK;
}

void EeScheduler::dispatchIrq(bool dmac, uint32_t cause)
{
    assertExecutor();
    const uint32_t mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
    if (cause < 32u && (mask & (1u << cause)) == 0u)
    {
        return;
    }
    const auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    std::vector<EeIrqHandler> matching;
    for (const auto &[id, handler] : handlers)
    {
        (void)id;
        if (handler.enabled && handler.cause == cause && handler.handler != 0u &&
            m_runtime.hasFunction(handler.handler))
        {
            matching.push_back(handler);
        }
    }
    std::sort(matching.begin(), matching.end(), [](const EeIrqHandler &left, const EeIrqHandler &right)
              { return left.order < right.order; });
    for (const EeIrqHandler &handler : matching)
    {
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Interrupt;
        invocation.context.pc = handler.handler;
        SET_GPR_U32(&invocation.context, 4, cause);
        SET_GPR_U32(&invocation.context, 5, handler.argument);
        SET_GPR_U32(&invocation.context, 28, handler.gp);
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
    }
}

void EeScheduler::setVSyncFlag(uint32_t flagAddress, uint32_t tickAddress)
{
    assertExecutor();
    m_vsyncFlagAddress = flagAddress;
    m_vsyncTickAddress = tickAddress;
    writeGuestU32(flagAddress, 0u);
    if (tickAddress != 0u)
    {
        const uint32_t physical = tickAddress & 0x1FFFFFFFu;
        if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
        {
            const uint64_t zero = 0u;
            std::memcpy(m_rdram + physical, &zero, sizeof(zero));
        }
    }
}

uint64_t EeScheduler::currentVSyncTick() const noexcept
{
    return m_vsyncTick;
}

void EeScheduler::setPalVBlankRate(bool pal) noexcept
{
    m_palVBlankRate.store(pal, std::memory_order_relaxed);
}

uint32_t EeScheduler::vblankRateDenominator() const noexcept
{
    return m_palVBlankRate.load(std::memory_order_relaxed) ? kPalVBlankRateDenominator : kNtscVBlankRateDenominator;
}

uint32_t EeScheduler::setGsVSyncCallback(uint32_t callback, uint32_t gp, uint32_t sp)
{
    assertExecutor();
    (void)sp;
    const uint32_t previous = m_gsVSyncCallback;
    m_gsVSyncCallback = callback;
    m_gsVSyncCallbackGp = gp;
    m_gsVSyncCallbackSp = 0u;
    return previous;
}

[[noreturn]] void EeScheduler::waitVSync(uint64_t afterTick, int fixedResult, std::function<void(R5900Context &)> completion)
{
    blockCurrent(EeWaitState{
        EeWaitReason::VSync,
        EeVSyncWait{afterTick, fixedResult},
        std::move(completion)});
}

void EeScheduler::completeVSync(uint64_t tick)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status == EeThreadStatus::Waiting || candidate.status == EeThreadStatus::WaitingSuspended) &&
            candidate.wait.reason == EeWaitReason::VSync &&
            std::get<EeVSyncWait>(candidate.wait.payload).afterTick < tick)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        const EeVSyncWait wait = std::get<EeVSyncWait>(waiter->wait.payload);
        const int result = wait.fixedResult >= 0
                               ? wait.fixedResult
                               : static_cast<int>((tick - 1u) & 1u);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

void EeScheduler::completeExternalWait(uint32_t type, uint64_t token, int result)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status != EeThreadStatus::Waiting && candidate.status != EeThreadStatus::WaitingSuspended) ||
            (candidate.wait.reason != EeWaitReason::External &&
             candidate.wait.reason != EeWaitReason::Mpeg))
        {
            continue;
        }
        const auto &external = std::get<EeExternalWait>(candidate.wait.payload);
        if (external.type == type && external.token == token)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

[[noreturn]] void EeScheduler::waitExternal(EeWaitReason reason,
                                            uint32_t type,
                                            uint64_t token,
                                            std::function<void(R5900Context &)> completion)
{
    EeWaitState wait{reason, EeExternalWait{type, token}, std::move(completion)};
    blockCurrent(std::move(wait));
}

GuestThread *EeScheduler::thread(int id)
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

const GuestThread *EeScheduler::thread(int id) const
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

EeSemaphore *EeScheduler::semaphore(int id)
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

const EeSemaphore *EeScheduler::semaphore(int id) const
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

EeEventFlag *EeScheduler::eventFlag(int id)
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

const EeEventFlag *EeScheduler::eventFlag(int id) const
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

GuestThread *EeScheduler::currentThread()
{
    return thread(m_currentThreadId);
}

const GuestThread *EeScheduler::currentThread() const
{
    return thread(m_currentThreadId);
}

int EeScheduler::currentThreadId() const noexcept
{
    return m_currentThreadId;
}

R5900Context *EeScheduler::currentContext()
{
    GuestThread *self = currentThread();
    return self ? &self->activeContext() : nullptr;
}

uint8_t *EeScheduler::rdram() const noexcept
{
    return m_rdram;
}

void EeScheduler::bindMainContextForSyscall(R5900Context &ctx, uint8_t *rdram)
{
    if (m_executorThread == std::thread::id{})
    {
        reset(rdram, ctx);
        GuestThread *main = selectReady();
        assert(main != nullptr);
        makeRunning(*main);
        return;
    }
    assertExecutor();
    m_rdram = rdram;
    if (m_currentThreadId == 0)
    {
        GuestThread *main = thread(kMainThreadId);
        assert(main != nullptr);
        assert(main->status == EeThreadStatus::Ready);
        removeReady(*main);
        makeRunning(*main);
    }
}

EeKernelSnapshot EeScheduler::snapshot() const
{
    std::lock_guard lock(m_snapshotMutex);
    return m_snapshot;
}

void EeScheduler::publishSnapshot()
{
    EeKernelSnapshot next{};
    next.sequence = ++m_snapshotSequence;
    next.eeCycle = m_eeCycle;
    next.sliceEndCycle = m_sliceEndCycle;
    next.nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    next.runningThreadId = m_currentThreadId;
    next.threads.reserve(m_threads.size());
    for (const auto &[id, item] : m_threads)
    {
        if (id < 0)
        {
            continue;
        }
        EeThreadSnapshot snapshot{};
        snapshot.id = id;
        const R5900Context &context = item.activeContext();
        snapshot.pc = context.pc;
        snapshot.ra = getRegU32(&context, 31);
        snapshot.sp = getRegU32(&context, 29);
        snapshot.contextGp = getRegU32(&context, 28);
        snapshot.entry = item.entry;
        snapshot.stack = item.stack;
        snapshot.stackSize = item.stackSize;
        snapshot.gp = item.gp;
        snapshot.initialPriority = item.initialPriority;
        snapshot.currentPriority = item.currentPriority;
        snapshot.status = item.status;
        snapshot.waitReason = item.wait.reason;
        snapshot.waitId = waitObjectId(item.wait);
        snapshot.suspendCount = item.suspendCount;
        snapshot.wakeupCount = item.wakeupCount;
        snapshot.invocationDepth = static_cast<uint32_t>(item.invocations.size());
        next.threads.push_back(snapshot);
    }
    std::sort(next.threads.begin(), next.threads.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.semaphores.reserve(m_semaphores.size());
    for (const auto &[id, item] : m_semaphores)
    {
        next.semaphores.push_back(EeSemaphoreSnapshot{id,
                                                      item.count,
                                                      item.maxCount,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.semaphores.begin(), next.semaphores.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.eventFlags.reserve(m_eventFlags.size());
    for (const auto &[id, item] : m_eventFlags)
    {
        next.eventFlags.push_back(EeEventFlagSnapshot{id,
                                                      item.bits,
                                                      item.initBits,
                                                      item.attr,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.eventFlags.begin(), next.eventFlags.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    {
        std::lock_guard lock(m_snapshotMutex);
        m_snapshot = std::move(next);
    }
}

void EeScheduler::assertExecutor() const
{
    assert(m_executorThread == std::this_thread::get_id());
}

int EeScheduler::allocateThreadId()
{
    for (int attempts = 0; attempts <= kLastThreadId - kFirstThreadId; ++attempts)
    {
        const int candidate = m_nextThreadId;
        m_nextThreadId = candidate == kLastThreadId ? kFirstThreadId : candidate + 1;
        if (!m_threads.contains(candidate))
        {
            return candidate;
        }
    }
    return 0;
}

GuestThread &EeScheduler::acquireInvocationThread()
{
    for (auto &[id, candidate] : m_threads)
    {
        if (id < 0 && candidate.status == EeThreadStatus::Dormant && candidate.invocations.empty())
        {
            return candidate;
        }
    }

    GuestThread dispatcher{};
    dispatcher.id = m_nextInvocationThreadId--;
    dispatcher.initialPriority = 0;
    dispatcher.currentPriority = 0;
    dispatcher.status = EeThreadStatus::Dormant;
    return m_threads.emplace(dispatcher.id, std::move(dispatcher)).first->second;
}

void EeScheduler::enqueueReady(GuestThread &item, bool front)
{
    assert(item.currentPriority >= 0 && item.currentPriority < kPriorityCount);
    item.status = EeThreadStatus::Ready;
    auto &queue = m_readyQueues[item.currentPriority];
    if (front)
    {
        queue.push_front(item.id);
    }
    else
    {
        queue.push_back(item.id);
    }
}

void EeScheduler::removeReady(GuestThread &item)
{
    if (item.status != EeThreadStatus::Ready)
    {
        return;
    }
    auto &queue = m_readyQueues[item.currentPriority];
    auto it = std::find(queue.begin(), queue.end(), item.id);
    assert(it != queue.end());
    queue.erase(it);
}

GuestThread *EeScheduler::selectReady()
{
    for (auto &queue : m_readyQueues)
    {
        if (queue.empty())
        {
            continue;
        }
        const int id = queue.front();
        queue.pop_front();
        GuestThread *selected = thread(id);
        assert(selected != nullptr);
        assert(selected->status == EeThreadStatus::Ready);
        return selected;
    }
    return nullptr;
}

void EeScheduler::makeRunning(GuestThread &item)
{
    assert(m_currentThreadId == 0);
    assert(item.status == EeThreadStatus::Ready);
    item.status = EeThreadStatus::Running;
    m_currentThreadId = item.id;
    renewTimeSlice();
}

void EeScheduler::makeDormant(GuestThread &item)
{
    removeReady(item);
    removeFromWaitObject(item);
    item.status = EeThreadStatus::Dormant;
    // The EE kernel drops a ChangeThreadPriority when the thread exits or is terminated.
    item.currentPriority = item.initialPriority;
    item.wait = {};
    item.resumeCompletion = {};
    item.suspendCount = 0;
    item.wakeupCount = 0;
    item.invocations.clear();
}

void EeScheduler::removeFromWaitObject(GuestThread &item)
{
    const int id = item.id;
    if (item.wait.reason == EeWaitReason::Semaphore)
    {
        const int objectId = std::get<EeSemaphoreWait>(item.wait.payload).id;
        if (EeSemaphore *object = semaphore(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    else if (item.wait.reason == EeWaitReason::EventFlag)
    {
        const int objectId = std::get<EeEventFlagWait>(item.wait.payload).id;
        if (EeEventFlag *object = eventFlag(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    item.wait = {};
}

void EeScheduler::blockCurrent(EeWaitState wait)
{
    GuestThread *self = currentThread();
    assert(self != nullptr);
    self->wait = std::move(wait);
    self->status = self->suspendCount == 0 ? EeThreadStatus::Waiting : EeThreadStatus::WaitingSuspended;
    m_currentThreadId = 0;
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

void EeScheduler::makeReady(GuestThread &item, int result, bool interruptSafe)
{
    auto completion = std::move(item.wait.completion);
    item.wait = {};
    setReturnS32(&item.activeContext(), result);
    item.resumeCompletion = std::move(completion);
    if (item.suspendCount != 0)
    {
        item.status = EeThreadStatus::Suspended;
        return;
    }
    enqueueReady(item);
    requestPreemptionIfHigher(item, interruptSafe);
}

void EeScheduler::requestPreemptionIfHigher(const GuestThread &readyThread, bool interruptSafe)
{
    const GuestThread *running = currentThread();
    if (!running || readyThread.currentPriority >= running->currentPriority)
    {
        return;
    }
    m_rescheduleRequested = true;
    if (interruptSafe || m_insideInterrupt)
    {
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::applyPendingPreemption()
{
    if (!m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId == 0)
    {
        m_rescheduleRequested = false;
        m_timeSliceExpired = false;
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    enqueueReady(*self, !m_timeSliceExpired);
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
}

void EeScheduler::processPendingEvents()
{
    assertExecutor();
    // buzz-native fast path: this runs after every dispatched guest function. When no event was posted, no deadline
    // was reached and no EE timer fired (all of which set m_checkpointPending), skip the mutex-protected work.
    if (!m_checkpointPending.load(std::memory_order_acquire) && m_pendingEeTimerInterrupts == 0u &&
        !m_stopRequested.load(std::memory_order_acquire))
    {
        applyPendingPreemption();
        return;
    }
    processDueDeadlines();
    const uint32_t timerInterrupts = m_pendingEeTimerInterrupts;
    m_pendingEeTimerInterrupts = 0u;
    for (uint32_t timer = 0u; timer < 4u; ++timer)
    {
        if ((timerInterrupts & (1u << timer)) != 0u)
        {
            dispatchIrq(false, 9u + timer);
        }
    }
    {
        // buzz-native: a default-constructed std::deque allocates; skip it when no event is queued
        bool anyEvent = false;
        {
            std::lock_guard lock(m_eventMutex);
            anyEvent = !m_events.empty();
        }
        if (anyEvent)
        {
            std::deque<EeEvent> pending;
            {
                std::lock_guard lock(m_eventMutex);
                pending.swap(m_events);
            }
            for (const EeEvent &event : pending)
            {
                processEvent(event);
            }
        }
    }

    {
        std::lock_guard lock(m_eventMutex);
        const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
        const bool cycleEventDue = nextEventCycle != 0u && m_eeCycle >= nextEventCycle;
        const bool pendingWork = !m_events.empty() || cycleEventDue || m_stopRequested.load(std::memory_order_acquire);
        m_checkpointPending.store(pendingWork, std::memory_order_release);
    }
    applyPendingPreemption();
}

void EeScheduler::processDueDeadlines()
{
    for (;;)
    {
        std::vector<ScheduledEvent> due;
        std::chrono::steady_clock::time_point pacingDeadline{};
        {
            std::unique_lock lock(m_eventMutex);
            for (const ScheduledEvent &item : m_deadlines)
            {
                if (item.deadlineCycle <= m_eeCycle &&
                    (pacingDeadline == std::chrono::steady_clock::time_point{} ||
                     item.hostDeadline < pacingDeadline))
                {
                    pacingDeadline = item.hostDeadline;
                }
            }

            if (pacingDeadline == std::chrono::steady_clock::time_point{})
            {
                updateNextDeadline();
                return;
            }
            const auto now = std::chrono::steady_clock::now(); // buzz-native: only when a deadline is due

            if (now < pacingDeadline)
            {
                m_eventCv.wait_until(lock, pacingDeadline, [this]()
                                     { return !m_events.empty() ||
                                              m_stopRequested.load(std::memory_order_acquire); });
                buzz::g_eeWaitNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::steady_clock::now() - now).count()),
                                           std::memory_order_relaxed);
                if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire))
                {
                    updateNextDeadline();
                    return;
                }
            }

            const auto pacedNow = std::chrono::steady_clock::now();
            auto firstFuture = std::partition(m_deadlines.begin(), m_deadlines.end(),
                                              [this, pacedNow](const ScheduledEvent &item)
                                              { return item.deadlineCycle <= m_eeCycle &&
                                                       item.hostDeadline <= pacedNow; });
            due.insert(due.end(),
                       std::make_move_iterator(m_deadlines.begin()),
                       std::make_move_iterator(firstFuture));
            m_deadlines.erase(m_deadlines.begin(), firstFuture);
            updateNextDeadline();
        }

        std::sort(due.begin(), due.end(), [](const ScheduledEvent &left, const ScheduledEvent &right)
                  {
                      if (left.deadlineCycle != right.deadlineCycle)
                      {
                          return left.deadlineCycle < right.deadlineCycle;
                      }
                      if (left.event.type != right.event.type)
                      {
                          return left.event.type < right.event.type;
                      }
                      if (left.event.id != right.event.id)
                      {
                          return left.event.id < right.event.id;
                      }
                      return left.sequence < right.sequence; });

        if (due.empty())
        {
            return;
        }

        for (ScheduledEvent &scheduled : due)
        {
            if (scheduled.event.type == EeEventType::VBlankStart)
            {
                // buzz-native: after a stall (loading, slow frame) the host deadlines lie in the past and every
                // following VBlank fired immediately until the debt was paid: the game ran fast-forward. A console
                // does not catch up, so restart the pacing from now when more than one frame behind.
                const auto now = std::chrono::steady_clock::now();
                const uint64_t periodMicroseconds = m_palVBlankRate.load(std::memory_order_relaxed)
                                                        ? kPalVBlankPeriodMicroseconds
                                                        : kNtscVBlankPeriodMicroseconds;
                const auto vblankPeriod = scaledHost(std::chrono::microseconds(periodMicroseconds));
                const auto hostBase = (now - scheduled.hostDeadline > vblankPeriod) ? now : scheduled.hostDeadline;
                scheduleEvent(scheduled.deadlineCycle + kVBlankDurationCycles,
                              hostBase + kVBlankDuration,
                              EeEvent{EeEventType::VBlankEnd, 0, m_vsyncTick + 1u});
                scheduleEvent(scheduled.deadlineCycle + microsecondsToEeCycles(periodMicroseconds),
                              hostBase + vblankPeriod,
                              EeEvent{EeEventType::VBlankStart, 0, 0});
            }
            processEvent(scheduled.event);
        }
    }
}

void EeScheduler::processEvent(const EeEvent &event)
{
    switch (event.type)
    {
    case EeEventType::Stop:
        requestStop();
        break;
    case EeEventType::VBlankStart:
        ++m_vsyncTick;
        { // buzz-native: count displayed-buffer flips (game frames) for PS2X_VSYNC_LOG
            static uint64_t s_lastDisp = 0;
            const uint64_t disp = m_runtime.memory().gs().dispfb1 ^ (m_runtime.memory().gs().dispfb2 << 1);
            if (disp != s_lastDisp)
                buzz::g_gsFinishCount.fetch_add(1u, std::memory_order_relaxed);
            s_lastDisp = disp;
        }
        static const uint64_t s_vsyncLogEvery = []
        {
            const char *env = std::getenv("PS2X_VSYNC_LOG");
            const long value = env ? std::atol(env) : 0;
            return env ? static_cast<uint64_t>(value > 1 ? value : 120) : 0ull;
        }();
        static auto s_lastVsyncLog = std::chrono::steady_clock::now();
        if (s_vsyncLogEvery != 0u && m_vsyncTick % s_vsyncLogEvery == 0u)
        {
            const auto now = std::chrono::steady_clock::now();
            static uint64_t s_lastFinish = 0, s_lastDrain = 0;
            const uint64_t finish = buzz::g_gsFinishCount.load(std::memory_order_relaxed);
            const uint64_t drain = buzz::g_gsDrainNs.load(std::memory_order_relaxed);
            const double seconds = std::chrono::duration<double>(now - s_lastVsyncLog).count();
            std::fprintf(stderr, "[vsync] game-frames/s=%.1f gs-wait=%.0f%% ",
                         static_cast<double>(finish - s_lastFinish) / seconds,
                         100.0 * static_cast<double>(drain - s_lastDrain) * 1e-9 / seconds);
            static uint64_t s_lastPairs = 0;
            const uint64_t pairs = buzz::g_vu1Pairs.load(std::memory_order_relaxed);
            std::fprintf(stderr, "vu1-pairs/frame=%.0f ", finish != s_lastFinish ? static_cast<double>(pairs - s_lastPairs) / static_cast<double>(finish - s_lastFinish) : 0.0);
            s_lastPairs = pairs;
            static uint64_t s_lastVu1Ns = 0, s_lastWaitNs = 0;
            const uint64_t vu1Ns = buzz::g_vu1Ns.load(std::memory_order_relaxed);
            const uint64_t waitNs = buzz::g_eeWaitNs.load(std::memory_order_relaxed);
            std::fprintf(stderr, "vu1=%.0f%% ee-idle=%.0f%% ", 100.0 * static_cast<double>(vu1Ns - s_lastVu1Ns) * 1e-9 / seconds,
                         100.0 * static_cast<double>(waitNs - s_lastWaitNs) * 1e-9 / seconds);
            s_lastVu1Ns = vu1Ns;
            s_lastWaitNs = waitNs;
            static uint64_t s_lastBlockNs = 0, s_lastBlocks = 0;
            const uint64_t blockNs = buzz::g_guestBlockNs.load(std::memory_order_relaxed);
            const uint64_t blocks = buzz::g_guestBlocks.load(std::memory_order_relaxed);
            if (blocks != s_lastBlocks) // PS2X_WAIT_BLOCK=1: RenderWare's DMA flush loop asleep (blockGuestSpin)
                std::fprintf(stderr, "rw-sleep=%.1f%% rw-sleeps/s=%.0f ",
                             100.0 * static_cast<double>(blockNs - s_lastBlockNs) * 1e-9 / seconds,
                             static_cast<double>(blocks - s_lastBlocks) / seconds);
            s_lastBlockNs = blockNs, s_lastBlocks = blocks;
            static uint64_t s_lastSkipped = 0;
            std::fprintf(stderr, "idle-skip=%.0f%% ", 100.0 * static_cast<double>(buzz::g_idleSkippedCycles - s_lastSkipped) /
                                                         (294912000.0 * seconds));
            s_lastSkipped = buzz::g_idleSkippedCycles;
            static uint64_t s_lastBusy = 0;
            const uint64_t busyNs = buzz::g_gsBusyNs.load(std::memory_order_relaxed);
            std::fprintf(stderr, "gs-busy=%.0f%% ", 100.0 * static_cast<double>(busyNs - s_lastBusy) * 1e-9 / seconds);
            s_lastBusy = busyNs;
            static uint64_t s_lastVuwBusy = 0, s_lastVuwSpin = 0, s_lastVuwJobs = 0, s_lastVuwSleeps = 0;
            const uint64_t vuwBusy = buzz::g_vuWorkerBusyNs.load(std::memory_order_relaxed);
            const uint64_t vuwSpin = buzz::g_vuWorkerSpinNs.load(std::memory_order_relaxed);
            const uint64_t vuwJobs = buzz::g_vuWorkerJobs.load(std::memory_order_relaxed);
            const uint64_t vuwSleeps = buzz::g_vuWorkerSleeps.load(std::memory_order_relaxed);
            std::fprintf(stderr, "vuw-busy=%.1f%% vuw-spin=%.1f%% vuw-jobs/s=%.0f vuw-sleeps/s=%.0f ",
                         100.0 * static_cast<double>(vuwBusy - s_lastVuwBusy) * 1e-9 / seconds,
                         100.0 * static_cast<double>(vuwSpin - s_lastVuwSpin) * 1e-9 / seconds,
                         static_cast<double>(vuwJobs - s_lastVuwJobs) / seconds, static_cast<double>(vuwSleeps - s_lastVuwSleeps) / seconds);
            s_lastVuwBusy = vuwBusy; s_lastVuwSpin = vuwSpin; s_lastVuwJobs = vuwJobs; s_lastVuwSleeps = vuwSleeps;
            static uint64_t s_lastCycles = 0, s_lastRuns = 0;
            const uint64_t vuCycles = buzz::g_vu1Cycles.load(std::memory_order_relaxed);
            const uint64_t vuRuns = buzz::g_vu1Runs.load(std::memory_order_relaxed);
            if (finish != s_lastFinish)
                std::fprintf(stderr, "vu1-cycles/frame=%.0f vu1-runs/frame=%.0f ",
                             static_cast<double>(vuCycles - s_lastCycles) / static_cast<double>(finish - s_lastFinish),
                             static_cast<double>(vuRuns - s_lastRuns) / static_cast<double>(finish - s_lastFinish));
            s_lastCycles = vuCycles;
            s_lastRuns = vuRuns;
            // PS2X_THREAD_DUMP=1: guest threads and what they wait for, every 600 VBlanks
            if (std::getenv("PS2X_THREAD_DUMP") && m_vsyncTick % 600u == 0u)
            {
                publishSnapshot();
                const EeKernelSnapshot snap = snapshot();
                for (const EeThreadSnapshot &t : snap.threads)
                    std::fprintf(stderr, "[threads] id=%d status=%d wait=%d waitId=%d prio=%d pc=0x%x ra=0x%x inv=%u\n", t.id,
                                 static_cast<int>(t.status), static_cast<int>(t.waitReason), t.waitId, t.currentPriority, t.pc,
                                 t.ra, t.invocationDepth);
                // Buzz / RenderWare sky DMA queue: in-flight count, read/write cursors; DMAC state
                if (gameprofile::require("PS2X_THREAD_DUMP (RenderWare DMA queue)",
                                         {"game.gp", "rw.rwDMADispatchPtr", "rw.rwDMADispatchEnd", "rw.rwDMADispatching",
                                          "rw._rwDMAFlipPending", "rw._rwDMAFlipId", "rw._rwDMANumFlipsInQueue", "rw.rwDMAVsyncCnt",
                                          "rw.rwDMAMinVsyncCnt", "rw.rwDMASavedGP"}))
                {
                    using gameprofile::addr, gameprofile::gpOffset;
                    PS2Memory &mem = m_runtime.memory();
                    const uint8_t *ram = mem.getRDRAM();
                    uint32_t cur = 0, end = 0;
                    std::memcpy(&cur, ram + addr("rw.rwDMADispatchPtr"), 4);
                    std::memcpy(&end, ram + addr("rw.rwDMADispatchEnd"), 4);
                    uint32_t entry[4] = {};
                    if ((cur & 0x1FFFFFFu) + 16u <= PS2_RAM_SIZE)
                        std::memcpy(entry, ram + (cur & 0x1FFFFFFu), 16);
                    const uint32_t offFlipPending = gpOffset("rw._rwDMAFlipPending"), offVsync = gpOffset("rw.rwDMAVsyncCnt"),
                                   offMin = gpOffset("rw.rwDMAMinVsyncCnt");
                    std::fprintf(stderr, "[threads] rwq entry=%08x %08x %08x %08x paused=%u flip=%u flips=%u vbl=%u min=%u intcMask=0x%x dmacMask=0x%x pending=%zu\n",
                                 entry[0], entry[1], entry[2], entry[3], ram[addr("rw._rwDMAFlipPending")], ram[addr("rw._rwDMAFlipId")],
                                 ram[addr("rw._rwDMANumFlipsInQueue")], ram[addr("rw.rwDMAVsyncCnt")], ram[addr("rw.rwDMAMinVsyncCnt")],
                                 m_enabledIntcMask, m_enabledDmacMask, m_pendingInvocations.size());
                    {
                        uint32_t base = 0;
                        std::memcpy(&base, ram + addr("rw.rwDMASavedGP"), 4);
                        const uint32_t b = base & 0x1FFFFFFu;
                        std::fprintf(stderr, "[threads] vbl base=0x%x vbl=%u min=%u paused=%u csr=0x%llx\n", base,
                                     b > 0x8000u ? ram[b - offVsync] : 0u, b > 0x8000u ? ram[b - offMin] : 0u,
                                     b > 0x8000u ? ram[b - offFlipPending] : 0u,
                                     static_cast<unsigned long long>(m_runtime.memory().gs().csr.load()));
                        for (const auto &[hid, h] : m_intcHandlers)
                            if (h.handler == g_rwVblHandler)
                                std::fprintf(stderr, "[threads] vbl handler gp=0x%x arg=0x%x\n", h.gp, h.argument);
                    }
                    std::fprintf(stderr, "[threads] vbl handler starts=%llu badA0=%llu\n", static_cast<unsigned long long>(buzz::g_vblHandlerStarts),
                                 static_cast<unsigned long long>(buzz::g_vblHandlerA0Bad));
                    for (const auto &[hid, h] : m_intcHandlers)
                        std::fprintf(stderr, "[threads] intc handler id=%d cause=%u fn=0x%x enabled=%d known=%d\n", hid, h.cause,
                                     h.handler, h.enabled ? 1 : 0, m_runtime.hasFunction(h.handler) ? 1 : 0);
                    std::fprintf(stderr, "[threads] rwdma inflight=%u cur=0x%x end=0x%x D_STAT=0x%x VIF1_CHCR=0x%x GIF_CHCR=0x%x GIF_STAT=0x%x VIF1_STAT=0x%x\n",
                                 ram[addr("rw.rwDMADispatching")], cur, end, mem.readIORegister(0x1000E010u), mem.readIORegister(0x10009000u),
                                 mem.readIORegister(0x1000A000u), mem.readIORegister(0x10003020u), mem.readIORegister(0x10003C00u));
                }
                for (const EeSemaphoreSnapshot &sema : snap.semaphores)
                    if (sema.waiters != 0u)
                        std::fprintf(stderr, "[threads] sema %d count=%d max=%d waiters=%u\n", sema.id, sema.count, sema.maxCount, sema.waiters);
                for (const EeEventFlagSnapshot &flag : snap.eventFlags)
                    if (flag.waiters != 0u)
                        std::fprintf(stderr, "[threads] evf %d bits=%x waiters=%u\n", flag.id, flag.bits, flag.waiters);
            }
            s_lastFinish = finish;
            s_lastDrain = drain;
            std::fprintf(stderr, "[vsync] tick %llu: %.1f VBlank/s pc=0x%x ra=0x%x thread=%d\n",
                         static_cast<unsigned long long>(m_vsyncTick),
                         static_cast<double>(s_vsyncLogEvery) / seconds,
                         m_runtime.m_debugPc.load(std::memory_order_relaxed),
                         m_runtime.m_debugRa.load(std::memory_order_relaxed), m_currentThreadId);
            s_lastVsyncLog = now;
        }
        m_runtime.memory().gs().vsyncTick.store(m_vsyncTick, std::memory_order_release);
        if ((m_vsyncTick & 1u) != 0u)
        {
            m_runtime.memory().gs().csr.fetch_or(0x2000ull, std::memory_order_acq_rel);
        }
        else
        {
            m_runtime.memory().gs().csr.fetch_and(~0x2000ull, std::memory_order_acq_rel);
        }
        writeGuestU32(m_vsyncFlagAddress, 1u);
        if (m_vsyncTickAddress != 0u)
        {
            const uint32_t physical = m_vsyncTickAddress & 0x1FFFFFFFu;
            if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
            {
                std::memcpy(m_rdram + physical, &m_vsyncTick, sizeof(m_vsyncTick));
            }
        }
        m_vsyncFlagAddress = 0u;
        m_vsyncTickAddress = 0u;
        completeVSync(m_vsyncTick);
        if (m_gsVSyncCallback != 0u && m_runtime.hasFunction(m_gsVSyncCallback))
        {
            GuestInvocation invocation{};
            invocation.kind = GuestInvocationKind::GsCallback;
            invocation.context.pc = m_gsVSyncCallback;
            SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(m_vsyncTick));
            SET_GPR_U32(&invocation.context, 28, m_gsVSyncCallbackGp);
            SET_GPR_U32(&invocation.context, 29, m_gsVSyncCallbackSp);
            SET_GPR_U32(&invocation.context, 31, 0u);
            queueInvocation(std::move(invocation));
        }
        dispatchIrq(false, 2u);
        break;
    case EeEventType::ExternalWake:
        completeExternalWait(event.id, event.value, KE_OK);
        break;
    case EeEventType::VBlankEnd:
        dispatchIrq(false, 3u);
        break;
    case EeEventType::Dmac:
        break;
    case EeEventType::Alarm:
    {
        auto it = m_alarms.find(static_cast<int>(event.id));
        if (it == m_alarms.end())
        {
            break;
        }
        const EeAlarm alarm = it->second;
        m_alarms.erase(it);
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Alarm;
        invocation.context.pc = alarm.handler;
        SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(alarm.id));
        SET_GPR_U32(&invocation.context, 5, static_cast<uint32_t>(alarm.ticks));
        SET_GPR_U32(&invocation.context, 6, alarm.argument);
        SET_GPR_U32(&invocation.context, 28, alarm.gp);
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
        break;
    }
    }
}

void EeScheduler::finishEventWaiters(EeEventFlag &flag, bool interruptSafe)
{
    for (auto it = flag.waiters.begin(); it != flag.waiters.end();)
    {
        GuestThread *waiter = thread(*it);
        assert(waiter != nullptr);
        const EeEventFlagWait wait = std::get<EeEventFlagWait>(waiter->wait.payload);
        if (!eventCondition(flag.bits, wait.bits, wait.mode))
        {
            ++it;
            continue;
        }
        const uint32_t observed = flag.bits;
        writeGuestU32(wait.resultAddress, observed);
        if ((wait.mode & WEF_CLEAR_ALL) != 0u)
        {
            flag.bits = 0;
        }
        else if ((wait.mode & WEF_CLEAR) != 0u)
        {
            flag.bits &= ~wait.bits;
        }
        it = flag.waiters.erase(it);
        makeReady(*waiter, KE_OK, interruptSafe);
    }
}

bool EeScheduler::eventCondition(uint32_t current, uint32_t requested, uint32_t mode)
{
    return (mode & WEF_OR) != 0u ? (current & requested) != 0u
                                 : (current & requested) == requested;
}

int EeScheduler::waitObjectId(const EeWaitState &wait)
{
    switch (wait.reason)
    {
    case EeWaitReason::Semaphore:
        return std::get<EeSemaphoreWait>(wait.payload).id;
    case EeWaitReason::EventFlag:
        return std::get<EeEventFlagWait>(wait.payload).id;
    default:
        return 0;
    }
}

void EeScheduler::writeGuestU32(uint32_t address, uint32_t value)
{
    if (address == 0u)
    {
        return;
    }
    const uint32_t physical = address & 0x1FFFFFFFu;
    if (!m_rdram || physical > PS2_RAM_SIZE - sizeof(value))
    {
        return;
    }
    std::memcpy(m_rdram + physical, &value, sizeof(value));
}

void EeScheduler::waitForEvent()
{
    std::unique_lock lock(m_eventMutex);
    if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire))
    {
        return;
    }
    const uint64_t timerCycles = m_runtime.memory().cyclesUntilNextEeTimerInterrupt();
    const bool hasTimerDeadline = timerCycles != std::numeric_limits<uint64_t>::max();
    if (m_deadlines.empty() && !hasTimerDeadline)
    {
        m_eventCv.wait(lock, [this]()
                       { return !m_events.empty() || m_stopRequested.load(std::memory_order_acquire); });
        return;
    }

    uint64_t deadlineCycle = 0u;
    auto hostDeadline = std::chrono::steady_clock::time_point::max();
    if (!m_deadlines.empty())
    {
        const auto next = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                           [](const ScheduledEvent &left, const ScheduledEvent &right)
                                           {
                                               if (left.deadlineCycle != right.deadlineCycle)
                                               {
                                                   return left.deadlineCycle < right.deadlineCycle;
                                               }
                                               return left.sequence < right.sequence;
                                           });
        deadlineCycle = next->deadlineCycle;
        hostDeadline = next->hostDeadline;
    }
    if (hasTimerDeadline)
    {
        const auto timerHostDeadline = std::chrono::steady_clock::now() + scaledHost(eeCyclesToHostDuration(timerCycles));
        if (timerHostDeadline < hostDeadline)
        {
            deadlineCycle = m_eeCycle + timerCycles;
            hostDeadline = timerHostDeadline;
        }
    }

    const auto waitStart = std::chrono::steady_clock::now();
    const bool signaled = m_eventCv.wait_until(lock, hostDeadline, [this]()
                                               { return !m_events.empty() ||
                                                        m_stopRequested.load(std::memory_order_acquire); });
    buzz::g_eeWaitNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - waitStart).count()),
                               std::memory_order_relaxed);
    if (!signaled)
    {
        const uint64_t elapsed = deadlineCycle > m_eeCycle ? deadlineCycle - m_eeCycle : 0u;
        lock.unlock();
        uint64_t remaining = elapsed;
        while (remaining > 0u)
        {
            const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(remaining, std::numeric_limits<uint32_t>::max()));
            accountCycles(step);
            remaining -= step;
        }
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::scheduleEvent(uint64_t deadlineCycle,
                                std::chrono::steady_clock::time_point hostDeadline,
                                EeEvent event)
{
    {
        std::lock_guard lock(m_eventMutex);
        m_deadlines.push_back(ScheduledEvent{deadlineCycle, hostDeadline, event, ++m_eventSequence});
        updateNextDeadline();
    }
    m_eventCv.notify_one();
}

void EeScheduler::updateNextDeadline()
{
    endQuiet();
    if (m_deadlines.empty())
    {
        m_nextDeadlineCycle.store(0u, std::memory_order_release);
        return;
    }
    const auto it = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                     [](const ScheduledEvent &left, const ScheduledEvent &right)
                                     {
                                         if (left.deadlineCycle != right.deadlineCycle)
                                         {
                                             return left.deadlineCycle < right.deadlineCycle;
                                         }
                                         return left.sequence < right.sequence;
                                     });
    m_nextDeadlineCycle.store(it->deadlineCycle, std::memory_order_release);
}

bool EeScheduler::hasReadyAtOrAbovePriority(int priority) const
{
    const int last = std::clamp(priority, 0, kPriorityCount - 1);
    for (int p = 0; p <= last; ++p)
    {
        if (!m_readyQueues[static_cast<size_t>(p)].empty())
        {
            return true;
        }
    }
    return false;
}

void EeScheduler::renewTimeSlice()
{
    m_sliceEndCycle = m_eeCycle + kDefaultTimeSliceCycles;
    m_timeSliceExpired = false;
}

void EeScheduler::copyMainContextToRuntime()
{
    const GuestThread *main = thread(kMainThreadId);
    if (main)
    {
        m_runtime.m_cpuContext = main->context;
    }
}

void EeScheduler::publishDebugContext(const R5900Context &context)
{
    m_runtime.m_debugPc.store(context.pc, std::memory_order_relaxed);
    m_runtime.m_debugRa.store(getRegU32(&context, 31), std::memory_order_relaxed);
    m_runtime.m_debugSp.store(getRegU32(&context, 29), std::memory_order_relaxed);
    m_runtime.m_debugGp.store(getRegU32(&context, 28), std::memory_order_relaxed);
}

void EeScheduler::publishIdleDebugContext()
{
    // Temporary IRQ/RPC/alarm invocations deliberately return to PC=0. Once
    // the scheduler is idle, show a real EE thread context instead of leaving
    // the debugger pinned to that completed dispatcher frame.
    const GuestThread *selected = thread(kMainThreadId);
    if (!selected)
    {
        for (const auto &[id, candidate] : m_threads)
        {
            if (id > 0 && candidate.status != EeThreadStatus::Dormant)
            {
                selected = &candidate;
                break;
            }
        }
    }

    if (selected)
    {
        publishDebugContext(selected->activeContext());
    }
}
