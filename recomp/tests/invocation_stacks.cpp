// Short-lived EE threads must not consume a permanent callback stack each time.
#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include <cstdio>
#include <set>
#include <vector>

extern const uint32_t g_ps2RecompiledFunctionTableBase = 0x1000;
extern const uint32_t g_ps2RecompiledFunctionTableEnd = 0x1200;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount = 128;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[128] = {};

namespace {
constexpr uint32_t kMain = 0x1000, kChild = 0x1100;
constexpr unsigned kIterations = 512;
unsigned completed = 0;
uint32_t mainStack = 0;
std::set<uint32_t> childStacks;
bool valid = true;

void mainThread(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
{
    auto &ee = runtime->eeScheduler();
    if (!mainStack) mainStack = ee.invocationStackTop();
    valid &= mainStack == ee.invocationStackTop();
    if (completed == kIterations) { runtime->requestStop(); return; }
    const int id = ee.createThread(EeThreadCreateParams{0, kChild, 0x20000, 0x800, 0, 10, 0});
    valid &= id > 1 && ee.startThread(id, 0, *ctx, false) == 0;
    ctx->pc = kMain;
    ee.sleepCurrent();
}

void childThread(uint8_t *, R5900Context *, PS2Runtime *runtime)
{
    auto &ee = runtime->eeScheduler();
    const uint32_t first = ee.invocationStackTop();
    // Keep both the main thread's stack and a nested invocation live.
    auto *child = ee.currentThread();
    child->invocations.emplace_back();
    const uint32_t nested = ee.invocationStackTop();
    child->invocations.pop_back();
    valid &= first != nested && first != mainStack && nested != mainStack;
    valid &= first == ee.invocationStackTop();
    childStacks.insert(first); childStacks.insert(nested);
    ++completed;
    ee.wakeupThread(EeScheduler::kMainThreadId, true);
    ee.exitCurrent(true);
}
}

int main()
{
    PS2Runtime runtime;
    std::vector<uint8_t> ram(PS2_RAM_SIZE);
    R5900Context ctx{}; ctx.pc = kMain;
    runtime.registerFunction(kMain, mainThread);
    runtime.registerFunction(kChild, childThread);
    auto &ee = runtime.eeScheduler(); ee.reset(ram.data(), ctx);
    try { ee.run(); }
    catch (const std::exception &e) {
        std::fprintf(stderr, "after %u threads: %s\n", completed, e.what()); return 1;
    }
    std::printf("%u temporary threads, %zu distinct child stacks, live/nested isolation: %s\n",
                completed, childStacks.size(), valid ? "ok" : "FAILED");
    return completed == kIterations && valid && childStacks.size() == 2 ? 0 : 1;
}
