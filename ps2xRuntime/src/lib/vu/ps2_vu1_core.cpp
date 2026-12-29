#include <map>
#include <chrono>
#include "runtime/ps2_vu1.h"
#include <atomic>
#include <array>
#include <vector>
void buzzClassifyFastUpper(uint32_t instr, uint8_t &kind, uint8_t &src, uint8_t &bc, bool &toAcc);
namespace buzz { std::atomic<uint64_t> g_vu1Pairs{0}; std::atomic<uint64_t> g_vu1Ns{0}; std::atomic<uint64_t> g_vu1Cycles{0}, g_vu1Runs{0}; }
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"

// rw_native.cpp: the VU1 runs runRwNative declined, counted by entry
void rwNativeLeftOnVu(const uint8_t *vuCode, uint32_t codeSize, uint32_t startPC, bool continuation, uint32_t itop, uint64_t ns);
// rw_native.cpp: where the VU1 had stopped before an MSCAL (a G3xd marker resumes its batches there)
extern thread_local uint32_t g_rwNativeStopPc;
#include "ps2_vu1_jit.h"

#include <algorithm>
#include <cfenv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <ps2_log.h>

namespace
{
    constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }
}

void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    // buzz-native: PS2X_VU1_EXACT=1 keeps the original cycle-exact interpreter (results queued until writeback)
    m_reference = std::getenv("PS2X_VU1_EXACT") != nullptr;
    const char *kickEvents = std::getenv("PS2X_XGKICK_EVENTS");
    m_xgkickEvents = !(kickEvents && std::atoi(kickEvents) == 0);
    reset();
}

void VU1Interpreter::resetScheduler()
{
    m_flagPipeline = {};
    m_fdiv = {};
    m_efu = {};
    m_storePipeline = {};
    m_vfWritePipeline = {};
    m_viWritePipeline = {};
    m_accWritePipeline = {};
    m_flagMask = m_storeMask = m_vfMask = m_viMask = m_accMask = 0u;
    m_flagHead = m_flagCount = 0u;
    m_macReady.fill(UINT64_MAX);
    // buzz-native: reset the transfer state only; the 64 KiB packet buffer is always written before it is read
    m_xgkick.sourceAddress = 0;
    m_xgkick.totalBytes = 0;
    m_xgkick.copiedBytes = 0;
    m_xgkick.currentTagEnd = 0;
    m_xgkick.cycleCredit = 0;
    m_xgkick.issueCycle = 0;
    m_xgkick.active = false;
    m_xgkick.currentTagEop = false;
    m_vfReady = {};
    m_vfRegReady = {};
    m_viReady = {};
    m_accReady = {};
    m_vfLatestWrite = {};
    m_viLatestWrite = {};
    m_accLatestWrite = {};
    m_nextWriteSequence = 0;
    m_efuResourceReady = 0;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
}

void VU1Interpreter::saveCaptureState(std::vector<uint8_t> &out) const
{
    const uint8_t *first = reinterpret_cast<const uint8_t *>(&m_flagPipeline);
    const size_t pipes = reinterpret_cast<const uint8_t *>(&m_viBranchBackupValid + 1) - first;
    out.resize(sizeof(m_state) + pipes);
    std::memcpy(out.data(), &m_state, sizeof(m_state));
    std::memcpy(out.data() + sizeof(m_state), first, pipes);
}

bool VU1Interpreter::loadCaptureState(const uint8_t *data, size_t size)
{
    uint8_t *first = reinterpret_cast<uint8_t *>(&m_flagPipeline);
    const size_t pipes = reinterpret_cast<uint8_t *>(&m_viBranchBackupValid + 1) - first;
    if (size != sizeof(m_state) + pipes)
        return false;
    std::memcpy(&m_state, data, sizeof(m_state));
    std::memcpy(first, data + sizeof(m_state), pipes);
    return true;
}

void VU1Interpreter::reset()
{
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_cycle = 0;
    m_nextCommitCycle = 0;
    resetScheduler();
}

float VU1Interpreter::broadcast(const float *vf, uint8_t bc)
{
    return normalizeOperand(vf[bc & 3u]);
}

float VU1Interpreter::normalizeResult(float value, uint32_t &laneFlags) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t exponent = (bits >> 23) & 0xFFu;

    laneFlags = sign != 0u ? 0x2u : 0u;
    if (magnitude == 0u)
    {
        laneFlags |= 0x1u;
    }
    else if (exponent == 0u)
    {
        laneFlags |= 0x5u;
        bits = sign;
    }
    else if (exponent == 0xFFu)
    {
        laneFlags |= 0x8u;
        bits = sign | 0x7F7FFFFFu;
    }

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t VU1Interpreter::microAddressMask() const
{
    return m_unit == Unit::VU1 ? 0x3FFFu : 0x0FFFu;
}

int32_t VU1Interpreter::readBranchVi(uint8_t reg) const
{
    if (reg == 0u)
        return 0;
    if (m_viBranchBackupValid &&
        m_viBranchBackupReg == reg)
    {
        return m_viBranchBackupValue;
    }
    return m_state.vi[reg];
}

void VU1Interpreter::recordViWriteForBranch(uint8_t reg, int32_t oldValue)
{
    if (reg == 0u)
        return;
    m_viBranchBackupValue = oldValue;
    m_viBranchBackupReg = reg;
    m_viBranchBackupValid = true;
}

void VU1Interpreter::applyDest(float *dst, const float *result, uint8_t dest)
{
    if (dest & 0x8u)
        dst[0] = result[0];
    if (dest & 0x4u)
        dst[1] = result[1];
    if (dest & 0x2u)
        dst[2] = result[2];
    if (dest & 0x1u)
        dst[3] = result[3];
}

void VU1Interpreter::applyDestAcc(const float *result, uint8_t dest)
{
    applyDest(m_state.acc, result, dest);
}

void VU1Interpreter::normalizeFmacResult(float *result, uint8_t dest,
                                         uint8_t laneFlags[4])
{
    for (uint32_t component = 0; component < 4u; ++component)
    {
        laneFlags[component] = 0u;
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        // buzz-native fast path: a float result with a comfortably normal exponent means the exact result is in
        // range too, so the exact long-double recomputation would only report the sign (same value, same flags).
        {
            uint32_t bits = 0;
            std::memcpy(&bits, &result[component], sizeof(bits));
            const uint32_t exponent = (bits >> 23) & 0xFFu;
            if (exponent >= 2u && exponent <= 253u)
            {
                laneFlags[component] = (bits & 0x80000000u) != 0u ? 0x2u : 0u;
                continue;
            }
        }

        long double exactResult = 0.0L;
        if (calculateFmacExactResult(component, exactResult))
        {
            laneFlags[component] = normalizeFmacExactResult(result[component], exactResult);
            continue;
        }

        uint32_t flags = 0u;
        result[component] = normalizeResult(result[component], flags);
        laneFlags[component] = static_cast<uint8_t>(flags);
    }
}

bool VU1Interpreter::calculateFmacExactResult(uint32_t component,
                                               long double &result) const
{
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu
                                ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu))
                                : 0xFFu;
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);

    const auto operand = [this](float value)
    {
        return static_cast<long double>(normalizeOperand(value));
    };
    const auto vs = [&](uint32_t lane)
    {
        return operand(m_state.vf[fs][lane]);
    };
    const auto vt = [&](uint32_t lane)
    {
        return operand(m_state.vf[ft][lane]);
    };
    const auto acc = [&](uint32_t lane)
    {
        return operand(m_state.acc[lane]);
    };

    const long double q = operand(m_state.q);
    const long double i = operand(m_state.i);

    if (op < 0x3Cu)
    {
        if (op <= 0x03u)
            result = vs(component) + vt(op & 3u);
        else if (op <= 0x07u)
            result = vs(component) - vt(op & 3u);
        else if (op <= 0x0Bu)
            result = acc(component) + vs(component) * vt(op & 3u);
        else if (op <= 0x0Fu)
            result = acc(component) - vs(component) * vt(op & 3u);
        else if (op >= 0x18u && op <= 0x1Bu)
            result = vs(component) * vt(op & 3u);
        else
        {
            switch (op)
            {
            case 0x1Cu:
                result = vs(component) * q;
                break;
            case 0x1Eu:
                result = vs(component) * i;
                break;
            case 0x20u:
                result = vs(component) + q;
                break;
            case 0x21u:
                result = acc(component) + vs(component) * q;
                break;
            case 0x22u:
                result = vs(component) + i;
                break;
            case 0x23u:
                result = acc(component) + vs(component) * i;
                break;
            case 0x24u:
                result = vs(component) - q;
                break;
            case 0x25u:
                result = acc(component) - vs(component) * q;
                break;
            case 0x26u:
                result = vs(component) - i;
                break;
            case 0x27u:
                result = acc(component) - vs(component) * i;
                break;
            case 0x28u:
                result = vs(component) + vt(component);
                break;
            case 0x29u:
                result = acc(component) + vs(component) * vt(component);
                break;
            case 0x2Au:
                result = vs(component) * vt(component);
                break;
            case 0x2Cu:
                result = vs(component) - vt(component);
                break;
            case 0x2Du:
                result = acc(component) - vs(component) * vt(component);
                break;
            case 0x2Eu:
            {
                static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
                static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
                result = component == 3u
                             ? 0.0L
                             : acc(component) - vs(left[component]) * vt(right[component]);
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }

    if (special <= 0x03u)
        result = vs(component) + vt(special & 3u);
    else if (special <= 0x07u)
        result = vs(component) - vt(special & 3u);
    else if (special <= 0x0Bu)
        result = acc(component) + vs(component) * vt(special & 3u);
    else if (special <= 0x0Fu)
        result = acc(component) - vs(component) * vt(special & 3u);
    else if (special >= 0x18u && special <= 0x1Bu)
        result = vs(component) * vt(special & 3u);
    else
    {
        switch (special)
        {
        case 0x1Cu:
            result = vs(component) * q;
            break;
        case 0x1Eu:
            result = vs(component) * i;
            break;
        case 0x20u:
            result = vs(component) + q;
            break;
        case 0x21u:
            result = acc(component) + vs(component) * q;
            break;
        case 0x22u:
            result = vs(component) + i;
            break;
        case 0x23u:
            result = acc(component) + vs(component) * i;
            break;
        case 0x24u:
            result = vs(component) - q;
            break;
        case 0x25u:
            result = acc(component) - vs(component) * q;
            break;
        case 0x26u:
            result = vs(component) - i;
            break;
        case 0x27u:
            result = acc(component) - vs(component) * i;
            break;
        case 0x28u:
            result = vs(component) + vt(component);
            break;
        case 0x29u:
            result = acc(component) + vs(component) * vt(component);
            break;
        case 0x2Au:
            result = vs(component) * vt(component);
            break;
        case 0x2Cu:
            result = vs(component) - vt(component);
            break;
        case 0x2Du:
            result = acc(component) - vs(component) * vt(component);
            break;
        case 0x2Eu:
        {
            static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            result = component == 3u
                         ? 0.0L
                         : vs(left[component]) * vt(right[component]);
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

uint8_t VU1Interpreter::normalizeFmacExactResult(float &value,
                                                  long double exactResult) const
{
    const bool negative = std::signbit(exactResult);
    const long double magnitude = std::fabs(exactResult);
    const long double maximum = static_cast<long double>(std::numeric_limits<float>::max());
    const long double minimum = static_cast<long double>(std::numeric_limits<float>::min());
    uint8_t flags = negative ? 0x2u : 0u;

    uint32_t bits = negative ? 0x80000000u : 0u;
    if (magnitude == 0.0L)
    {
        flags |= 0x1u;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude > maximum)
    {
        flags |= 0x8u;
        bits |= 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude < minimum)
    {
        flags |= 0x5u;
        std::memcpy(&value, &bits, sizeof(value));
    }

    return flags;
}

uint32_t VU1Interpreter::calculateFmacProductSticky(uint8_t dest) const
{
    uint32_t extraSticky = 0u;
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu)) : 0xFFu;
    const bool productSum =
        (op >= 0x08u && op <= 0x0Fu) ||
        op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
        op == 0x29u || op == 0x2Du || op == 0x2Eu ||
        (special >= 0x08u && special <= 0x0Fu) ||
        special == 0x21u || special == 0x23u || special == 0x25u ||
        special == 0x27u || special == 0x29u || special == 0x2Du;
    if (!productSum)
        return 0u;

    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;
        static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
        static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
        const uint8_t leftComponent = op == 0x2Eu ? crossLeft[component] : static_cast<uint8_t>(component);
        const float left = normalizeOperand(m_state.vf[fs][leftComponent]);
        float right = 0.0f;
        if ((op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu))
        {
            right = normalizeOperand(m_state.vf[ft][(op >= 0x08u && op <= 0x0Fu ? op : special) & 3u]);
        }
        else if (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u)
        {
            right = normalizeOperand(m_state.q);
        }
        else if (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u)
        {
            right = normalizeOperand(m_state.i);
        }
        else if (op == 0x2Eu)
        {
            right = normalizeOperand(m_state.vf[ft][crossRight[component]]);
        }
        else
        {
            right = normalizeOperand(m_state.vf[ft][component]);
        }

        float product = left * right;
        {
            uint32_t bits = 0;
            std::memcpy(&bits, &product, sizeof(bits));
            const uint32_t exponent = (bits >> 23) & 0xFFu;
            if (exponent >= 2u && exponent <= 253u) // buzz-native fast path (see normalizeFmacResult)
            {
                extraSticky |= (bits & 0x80000000u) != 0u ? 0x2u : 0u;
                continue;
            }
        }
        const long double exactProduct = static_cast<long double>(left) * static_cast<long double>(right);
        const uint8_t productFlags = normalizeFmacExactResult(product, exactProduct);
        // Product-sum instructions report Z/S/U/O from the add/subtract result
        // as current flags, while every product condition accumulates into the
        // corresponding sticky flag.
        extraSticky |= productFlags & 0xFu;
    }
    return extraSticky;
}

void VU1Interpreter::updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest,
                                     uint32_t extraSticky)
{
    if (dest == 0u)
        return;

    uint32_t mac = 0u;
    uint32_t status = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint8_t lane = laneForComponent(component);
        if ((dest & lane) == 0u)
            continue;

        const uint32_t flags = laneFlags[component];
        if ((flags & 0x1u) != 0u)
            mac |= lane;
        if ((flags & 0x2u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 4;
        if ((flags & 0x4u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 8;
        if ((flags & 0x8u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 12;
        status |= flags;
    }

    FlagPipelineEntry *entry = allocFlagEntry();
    if (!entry)
    {
        reportReservedInstruction(true, 0xFFFFFFFFu);
        return;
    }
    entry->mac = mac;
    entry->status = status;
    entry->extraSticky = extraSticky;
    entry->writesMac = true;
    entry->writesStatus = true;
}

void VU1Interpreter::applyFmacDest(float *dst, float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDest(dst, result, dest);
}

void VU1Interpreter::applyFmacDestAcc(float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDestAcc(result, dest);
}

VU1Interpreter::FlagPipelineEntry *VU1Interpreter::allocFlagEntry()
{
    if (m_flagCount >= kMaxFlagEntries)
        return nullptr;
    const uint32_t slot = (m_flagHead + m_flagCount) % kMaxFlagEntries;
    ++m_flagCount;
    m_flagMask |= 1u << slot;
    FlagPipelineEntry &entry = m_flagPipeline[slot];
    entry = {};
    entry.valid = true;
    entry.issueCycle = m_cycle;
    entry.readyCycle = m_cycle + kFmacLatency;
    m_nextCommitCycle = std::min(m_nextCommitCycle, entry.readyCycle);
    return &entry;
}

void VU1Interpreter::queueFsset(uint16_t immediate)
{
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (entry.valid && entry.issueCycle == m_cycle)
            entry.writesStatus = false;
    }

    if (FlagPipelineEntry *entry = allocFlagEntry())
    {
        entry->status = static_cast<uint32_t>(immediate) & 0xFC0u;
        entry->writesSticky = true;
        return;
    }
    reportReservedInstruction(false, 0xFFFFFFFEu);
}

void VU1Interpreter::queueClip(uint32_t clip)
{
    m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
    if (FlagPipelineEntry *entry = allocFlagEntry())
    {
        entry->clip = m_workingClip;
        entry->writesClip = true;
        return;
    }
    reportReservedInstruction(true, 0xFFFFFFFDu);
}

void VU1Interpreter::queueFcset(uint32_t clip)
{
    m_workingClip = clip & 0xFFFFFFu;
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (entry.valid && entry.issueCycle == m_cycle)
            entry.writesClip = false;
    }
    if (FlagPipelineEntry *entry = allocFlagEntry())
    {
        entry->clip = m_workingClip;
        entry->writesClip = true;
        return;
    }
    reportReservedInstruction(false, 0xFFFFFFFAu);
}

void VU1Interpreter::queueQ(float value, uint32_t latency, uint32_t statusDi)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    m_fdiv.valid = true;
    m_fdiv.readyCycle = m_cycle + latency;
    m_nextCommitCycle = std::min(m_nextCommitCycle, m_fdiv.readyCycle);
    m_fdiv.value = value;
    m_fdiv.statusDi = statusDi & 0x30u;
}

void VU1Interpreter::queueP(float value, uint32_t latency)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    for (ScalarPipelineEntry &entry : m_efu)
    {
        if (!entry.valid)
        {
            entry.valid = true;
            entry.readyCycle = m_cycle + latency;
            m_nextCommitCycle = std::min(m_nextCommitCycle, entry.readyCycle);
            entry.value = value;
            // EFU throughput is one cycle shorter than result visibility.
            m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF9u);
}

void VU1Interpreter::queueStore(uint32_t address, const uint32_t words[4], uint8_t laneMask)
{
    for (PendingStore &store : m_storePipeline)
    {
        if (!store.valid)
        {
            store.valid = true;
            m_storeMask |= 1u << static_cast<uint32_t>(&store - m_storePipeline.data());
            store.readyCycle = m_cycle + 1u;
            m_nextCommitCycle = std::min(m_nextCommitCycle, store.readyCycle);
            store.address = address;
            store.laneMask = laneMask;
            std::copy(words, words + 4, store.words.begin());
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFCu);
}

void VU1Interpreter::queueVfWrite(uint8_t reg, uint8_t laneMask,
                                  const float value[4], uint32_t latency)
{
    if (reg == 0u || laneMask == 0u)
        return;
    for (PendingVfWrite &write : m_vfWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            m_vfMask |= 1u << static_cast<uint32_t>(&write - m_vfWritePipeline.data());
            write.readyCycle = m_cycle + latency;
            m_nextCommitCycle = std::min(m_nextCommitCycle, write.readyCycle);
            write.sequence = ++m_nextWriteSequence;
            write.reg = reg;
            write.laneMask = laneMask;
            std::copy(value, value + 4, write.value.begin());
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((laneMask & laneForComponent(component)) != 0u)
                    m_vfLatestWrite[reg][component] = write.sequence;
            }
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF7u);
}

void VU1Interpreter::queueViWrite(uint8_t reg, int32_t value, uint32_t latency)
{
    if (reg == 0u)
        return;
    for (PendingViWrite &write : m_viWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            m_viMask |= 1u << static_cast<uint32_t>(&write - m_viWritePipeline.data());
            write.readyCycle = m_cycle + latency;
            m_nextCommitCycle = std::min(m_nextCommitCycle, write.readyCycle);
            write.sequence = ++m_nextWriteSequence;
            write.reg = reg;
            write.value = value;
            m_viLatestWrite[reg] = write.sequence;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF6u);
}

void VU1Interpreter::queueAccWrite(uint8_t laneMask, const float value[4], uint32_t latency)
{
    if (laneMask == 0u)
        return;
    for (PendingAccWrite &write : m_accWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            m_accMask |= 1u << static_cast<uint32_t>(&write - m_accWritePipeline.data());
            write.readyCycle = m_cycle + latency;
            m_nextCommitCycle = std::min(m_nextCommitCycle, write.readyCycle);
            write.sequence = ++m_nextWriteSequence;
            write.laneMask = laneMask;
            std::copy(value, value + 4, write.value.begin());
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((laneMask & laneForComponent(component)) != 0u)
                    m_accLatestWrite[component] = write.sequence;
            }
            return;
        }
    }
    reportReservedInstruction(true, 0xFFFFFFF5u);
}

void VU1Interpreter::commitReadyPipelines()
{
    if (m_cycle < m_nextCommitCycle)
        return;
    uint64_t next = UINT64_MAX;
    const auto keep = [&](uint64_t readyCycle) { next = std::min(next, readyCycle); };
    // Flag entries become ready in insertion order (all have the FMAC latency): pop the ring's head.
    while (m_flagCount != 0u)
    {
        const uint32_t index = m_flagHead;
        FlagPipelineEntry &entry = m_flagPipeline[index];
        if (entry.readyCycle > m_cycle)
        {
            keep(entry.readyCycle);
            break;
        }
        m_flagHead = static_cast<uint8_t>((m_flagHead + 1u) % kMaxFlagEntries);
        --m_flagCount;

        if (entry.writesMac)
            m_state.mac = entry.mac;
        if (entry.writesStatus)
        {
            const uint32_t current = entry.status & 0xFu;
            m_state.status = (m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
        }
        if (entry.writesSticky)
        {
            m_state.status = (m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
        }
        if (entry.writesClip)
            m_state.clip = entry.clip;
        entry.valid = false;
        m_flagMask &= ~(1u << index);
    }

    if (m_fdiv.valid && m_fdiv.readyCycle > m_cycle)
        keep(m_fdiv.readyCycle);
    if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle)
    {
        m_state.q = m_fdiv.value;
        const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
        m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
        m_fdiv = {};
    }

    for (ScalarPipelineEntry &entry : m_efu)
    {
        if (entry.valid && entry.readyCycle <= m_cycle)
        {
            m_state.p = entry.value;
            entry = {};
        }
        else if (entry.valid)
            keep(entry.readyCycle);
    }

    for (uint32_t bits = m_storeMask; bits != 0u; bits &= bits - 1u)
    {
        const uint32_t index = static_cast<uint32_t>(__builtin_ctz(bits));
        PendingStore &store = m_storePipeline[index];
        if (store.readyCycle > m_cycle)
        {
            keep(store.readyCycle);
            continue;
        }
        if (m_activeVuData && store.address + 16u <= m_activeVuDataSize)
        {
            uint32_t oldWords[4]{};
            std::memcpy(oldWords, m_activeVuData + store.address, sizeof(oldWords));
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((store.laneMask & laneForComponent(component)) != 0u)
                    oldWords[component] = store.words[component];
            }
            std::memcpy(m_activeVuData + store.address, oldWords, sizeof(oldWords));
        }
        store = {};
        m_storeMask &= ~(1u << index);
    }

    for (uint32_t bits = m_vfMask; bits != 0u; bits &= bits - 1u)
    {
        const uint32_t index = static_cast<uint32_t>(__builtin_ctz(bits));
        PendingVfWrite &write = m_vfWritePipeline[index];
        if (write.readyCycle > m_cycle)
        {
            keep(write.readyCycle);
            continue;
        }
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((write.laneMask & laneForComponent(component)) != 0u &&
                m_vfLatestWrite[write.reg][component] == write.sequence)
            {
                m_state.vf[write.reg][component] = write.value[component];
            }
        }
        write = {};
        m_vfMask &= ~(1u << index);
    }

    for (uint32_t bits = m_viMask; bits != 0u; bits &= bits - 1u)
    {
        const uint32_t index = static_cast<uint32_t>(__builtin_ctz(bits));
        PendingViWrite &write = m_viWritePipeline[index];
        if (write.readyCycle > m_cycle)
        {
            keep(write.readyCycle);
            continue;
        }
        if (m_viLatestWrite[write.reg] == write.sequence)
            m_state.vi[write.reg] = static_cast<int16_t>(write.value);
        write = {};
        m_viMask &= ~(1u << index);
    }

    for (uint32_t bits = m_accMask; bits != 0u; bits &= bits - 1u)
    {
        const uint32_t index = static_cast<uint32_t>(__builtin_ctz(bits));
        PendingAccWrite &write = m_accWritePipeline[index];
        if (write.readyCycle > m_cycle)
        {
            keep(write.readyCycle);
            continue;
        }
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((write.laneMask & laneForComponent(component)) != 0u &&
                m_accLatestWrite[component] == write.sequence)
            {
                m_state.acc[component] = write.value[component];
            }
        }
        write = {};
        m_accMask &= ~(1u << index);
    }
    m_nextCommitCycle = next;
}

void VU1Interpreter::advanceXgkickTo(uint64_t cycle)
{
    if (!m_xgkickEvents || m_reference || !m_xgkick.active || cycle <= m_xgkick.progressCycle)
        return;

    // No VU memory writes may occur between progressCycle and cycle. Callers
    // group idle cycles only, stopping before the next LSU writeback. Tags
    // themselves use the original decoder and are never read ahead.
    const uint64_t savedCycle = m_cycle;
    const uint64_t savedStateCycle = m_state.cycles;
    while (m_xgkick.active)
    {
        const uint64_t credit = cycle - m_xgkick.progressCycle + m_xgkick.cycleCredit;
        if (credit < 2u)
        {
            m_xgkick.cycleCredit = static_cast<uint32_t>(credit);
            m_xgkick.progressCycle = cycle;
            break;
        }
        const uint64_t firstRead = m_xgkick.progressCycle + 2u - m_xgkick.cycleCredit;
        if (m_xgkick.currentTagEnd == 0u)
        {
            m_cycle = firstRead;
            m_state.cycles = firstRead;
            m_xgkick.cycleCredit = 1u; // progressXgkick adds the second credit
            progressXgkick(); // one tag qword, including empty/EOP/error handling
            m_xgkick.progressCycle = firstRead;
        }
        else
        {
            const uint32_t qwords = static_cast<uint32_t>(std::min<uint64_t>(
                credit / 2u, (m_xgkick.currentTagEnd - m_xgkick.copiedBytes) / 16u));
            uint32_t remaining = qwords * 16u;
            while (remaining != 0u)
            {
                const uint32_t source = (m_xgkick.sourceAddress + m_xgkick.copiedBytes) % m_activeVuDataSize;
                const uint32_t bytes = std::min(remaining, m_activeVuDataSize - source);
                std::memcpy(m_xgkick.packet.data() + m_xgkick.copiedBytes, m_activeVuData + source, bytes);
                m_xgkick.copiedBytes += bytes;
                remaining -= bytes;
            }
            m_xgkick.progressCycle = firstRead + (qwords - 1u) * 2ull;
            m_xgkick.cycleCredit = 0u;
            if (m_xgkick.copiedBytes == m_xgkick.currentTagEnd)
            {
                if (m_xgkick.currentTagEop)
                {
                    m_cycle = m_xgkick.progressCycle;
                    m_state.cycles = m_cycle;
                    finishXgkick();
                }
                else
                {
                    m_xgkick.currentTagEnd = 0u;
                    m_xgkick.currentTagEop = false;
                }
            }
        }
        if (m_xgkick.progressCycle == cycle)
            break;
    }
    if (m_xgkick.active)
    {
        const uint32_t qwords = m_xgkick.currentTagEnd == 0u ? 1u :
            (m_xgkick.currentTagEnd - m_xgkick.copiedBytes) / 16u;
        m_xgkick.nextEventCycle = m_xgkick.progressCycle + qwords * 2ull - m_xgkick.cycleCredit;
    }
    m_cycle = savedCycle;
    m_state.cycles = savedStateCycle;
}

void VU1Interpreter::progressXgkick()
{
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;

    ++m_xgkick.cycleCredit;
    while (m_xgkick.active && m_xgkick.cycleCredit >= 2u)
    {
        m_xgkick.cycleCredit -= 2u;
        if (m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)
        {
            reportReservedInstruction(false, 0xFFFFFFFBu);
            m_xgkick.active = false;
            return;
        }

        const uint32_t qwordOffset = m_xgkick.copiedBytes;
        const uint32_t source = (m_xgkick.sourceAddress + qwordOffset) % m_activeVuDataSize;
        if (m_activeVuDataSize - source >= 16u)
        {
            // The usual aligned VU qword is contiguous. Copy it once instead
            // of performing a variable-size remainder for every byte.
            std::memcpy(m_xgkick.packet.data() + qwordOffset, m_activeVuData + source, 16u);
        }
        else
        {
            for (uint32_t i = 0; i < 16u; ++i)
            {
                const uint32_t wrapped = (m_xgkick.sourceAddress + qwordOffset + i) % m_activeVuDataSize;
                m_xgkick.packet[qwordOffset + i] = m_activeVuData[wrapped];
            }
        }
        m_xgkick.copiedBytes += 16u;

        if (m_xgkick.currentTagEnd == 0u)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + qwordOffset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else
            {
                // GIF FLG=3 is IMAGE2, with the same qword count as IMAGE.
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
                if (format == 3u)
                {
                    static const char *prefix = std::getenv("PS2X_GIF_IMAGE2_DUMP");
                    static unsigned captures = 0;
                    if (prefix && captures < 4u)
                    {
                        char path[1024];
                        std::snprintf(path, sizeof(path), "%s_%u.bin", prefix, captures++);
                        if (FILE *f = std::fopen(path, "wb"))
                        {
                            std::fwrite(m_activeVuData, m_activeVuDataSize, 1, f);
                            std::fclose(f);
                        }
                        std::fprintf(stderr, "[gif-image2] pc=%x src=%x offset=%x tag=%016llx vu-data=%s\n",
                                     m_state.pc, m_xgkick.sourceAddress, qwordOffset,
                                     static_cast<unsigned long long>(tagLo), path);
                    }
                }
            }

            if (tagBytes > XgkickPipeline::kBufferSize - qwordOffset)
            {
                reportReservedInstruction(false, 0xFFFFFFFBu);
                m_xgkick.active = false;
                return;
            }
            m_xgkick.currentTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }

        if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        {
            if (m_xgkick.currentTagEop)
                finishXgkick();
            else
            {
                // The next transferred qword is another GIFtag.
                m_xgkick.currentTagEnd = 0u;
                m_xgkick.currentTagEop = false;
            }
        }
    }
}

static bool buzzXgkickLog()
{
    static const bool enabled = std::getenv("PS2X_XGKICK_LOG") != nullptr;
    return enabled;
}

void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;
    if (buzzXgkickLog())
    {
        static uint64_t s_count = 0;
        if (++s_count <= 400u)
        {
            uint64_t tag = 0;
            std::memcpy(&tag, m_xgkick.packet.data(), sizeof(tag));
            std::fprintf(stderr, "[xgkick] #%llu src=0x%x bytes=%u nloop=%u eop=%u pre=%u prim=0x%x flg=%u nreg=%u\n",
                         static_cast<unsigned long long>(s_count), m_xgkick.sourceAddress, m_xgkick.totalBytes,
                         static_cast<unsigned>(tag & 0x7FFFu), static_cast<unsigned>((tag >> 15) & 1u),
                         static_cast<unsigned>((tag >> 46) & 1u), static_cast<unsigned>((tag >> 47) & 0x7FFu),
                         static_cast<unsigned>((tag >> 58) & 3u), static_cast<unsigned>((tag >> 60) & 0xFu));
        }
    }

    if (m_gifCapture)
        m_gifCapture->insert(m_gifCapture->end(), m_xgkick.packet.data(), m_xgkick.packet.data() + m_xgkick.totalBytes);
    if (m_gifCaptureOnly)
        ;
    else if (m_activeMemory)
        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);
    else if (m_activeGs)
        m_activeGs->processGIFPacket(m_xgkick.packet.data(), m_xgkick.totalBytes);
    m_xgkick.active = false;
}

void VU1Interpreter::startXgkick(uint32_t qwordAddress)
{
    if (m_unit != Unit::VU1 || !m_activeVuData || m_activeVuDataSize < 16u)
        return;

    const uint32_t sourceAddress = (qwordAddress * 16u) % m_activeVuDataSize;
    if (m_xgkick.active && buzzXgkickLog())
        std::fprintf(stderr, "[xgkick] restart while active: old src=0x%x copied=%u/%u new src=0x%x\n",
                     m_xgkick.sourceAddress, m_xgkick.copiedBytes, m_xgkick.totalBytes, sourceAddress);
    // buzz-native: reset the transfer state only; the 64 KiB packet buffer is always written before it is read
    m_xgkick.sourceAddress = 0;
    m_xgkick.totalBytes = 0;
    m_xgkick.copiedBytes = 0;
    m_xgkick.currentTagEnd = 0;
    m_xgkick.cycleCredit = 0;
    m_xgkick.issueCycle = 0;
    m_xgkick.active = false;
    m_xgkick.currentTagEop = false;
    m_xgkick.active = true;
    m_xgkick.sourceAddress = sourceAddress;
    m_xgkick.cycleCredit = 1u; // XGKICK's issue cycle counts toward PATH1.
    m_xgkick.issueCycle = m_cycle;
    m_xgkick.progressCycle = m_cycle;
    m_xgkick.nextEventCycle = m_cycle + 1u;
}

void VU1Interpreter::advanceOneCycle()
{
    ++m_cycle;
    m_state.cycles = m_cycle;
    // LSU commits become visible at the cycle boundary before PATH1 consumes
    // its next qword from VU memory.
    if (m_cycle >= m_nextCommitCycle)
        commitReadyPipelines();
    if (m_xgkick.active)
        progressXgkick();
}

void VU1Interpreter::advanceTo(uint64_t targetCycle)
{
    while (m_cycle < targetCycle)
    {
        if (m_xgkickEvents && !m_reference)
        {
            uint64_t next = std::min(targetCycle, m_nextCommitCycle);
            if (m_xgkick.active)
            {
                Vu1Jit::prepareKick(*this, m_cycle);
                next = std::min(next, m_xgkick.nextEventCycle);
            }
            if (next > m_cycle + 1u)
            {
                if (m_xgkick.active)
                    advanceXgkickTo(next - 1u);
                m_cycle = next - 1u;
            }
        }
        advanceOneCycle();
    }
}

bool VU1Interpreter::pipelinesPending() const
{
    if (m_fdiv.valid || m_xgkick.active)
        return true;
    for (const ScalarPipelineEntry &entry : m_efu)
        if (entry.valid)
            return true;
    return (m_flagMask | m_storeMask | m_vfMask | m_viMask | m_accMask) != 0u;
}

void VU1Interpreter::flushPipelines()
{
    while (pipelinesPending())
    {
        // At program end only scheduled writebacks and PATH1 can change state.
        // Stop at each event so LSU writes still precede same-cycle GIF reads.
        if (m_xgkickEvents && !m_reference && m_xgkick.active)
        {
            Vu1Jit::prepareKick(*this, m_cycle);
            const uint64_t next = std::min(m_nextCommitCycle, m_xgkick.nextEventCycle);
            if (next > m_cycle + 1u)
            {
                advanceXgkickTo(next - 1u);
                m_cycle = next - 1u;
            }
        }
        advanceOneCycle();
    }
}

uint64_t VU1Interpreter::calculatePairReadyCycle(const DecodedInstructionPair &decoded) const
{
    uint64_t ready = m_cycle;
    const InstructionUsage *usages[2] = {
        &decoded.upperUsage,
        &decoded.lowerUsage};
    if (!m_reference)
    {
        for (uint32_t index = 0; index < decoded.vfReadCount; ++index)
        {
            const VfAccess access = decoded.vfReads[index];
            if (m_vfRegReady[access.reg] <= ready)
                continue;
            const std::array<uint64_t, 4> &lanes = m_vfReady[access.reg];
            if (access.lanes & 0x8u)
                ready = std::max(ready, lanes[0]);
            if (access.lanes & 0x4u)
                ready = std::max(ready, lanes[1]);
            if (access.lanes & 0x2u)
                ready = std::max(ready, lanes[2]);
            if (access.lanes & 0x1u)
                ready = std::max(ready, lanes[3]);
        }
        for (uint32_t bits = decoded.viReads; bits != 0u; bits &= bits - 1u)
            ready = std::max(ready, m_viReady[static_cast<uint32_t>(__builtin_ctz(bits))]);
        if (decoded.accReads != 0u)
        {
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((decoded.accReads & laneForComponent(component)) != 0u)
                    ready = std::max(ready, m_accReady[component]);
            }
        }
        usages[0] = usages[1] = nullptr;
    }
    for (const InstructionUsage *usage : usages)
    {
        if (!usage)
            continue;
        for (uint32_t index = 0; index < usage->vfReadCount; ++index)
        {
            const VfAccess &access = usage->vfRead[index];
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((access.lanes & laneForComponent(component)) != 0u)
                    ready = std::max(ready, m_vfReady[access.reg][component]);
            }
        }
        for (uint32_t bits = usage->viRead & 0xFFFEu; bits != 0u; bits &= bits - 1u)
            ready = std::max(ready, m_viReady[static_cast<uint32_t>(__builtin_ctz(bits))]);
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((usage->accRead & laneForComponent(component)) != 0u)
                ready = std::max(ready, m_accReady[component]);
        }
    }

    if (decoded.lowerUsage.pipeline == PipelineFdiv && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.pipeline == PipelineEfu)
        ready = std::max(ready, m_efuResourceReady);
    if (decoded.lowerUsage.waitQ && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.waitP)
    {
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
    }
    if (decoded.lowerUsage.pipeline == PipelineXgkick && m_xgkick.active)
        ready = std::max(ready, m_cycle + 1u);
    return ready;
}

void VU1Interpreter::markPairWrites(const DecodedInstructionPair &decoded)
{
    const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
    if (lowerWrite.reg != 0u &&
        decoded.suppressedLowerVf != lowerWrite.reg)
    {
        const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                     ? decoded.lowerUsage.vfLatency
                                     : decoded.lowerUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((lowerWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[lowerWrite.reg][component] = m_cycle + latency;
        }
        m_vfRegReady[lowerWrite.reg] = std::max(m_vfRegReady[lowerWrite.reg], m_cycle + latency);
    }

    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u)
    {
        const uint32_t latency = decoded.upperUsage.vfLatency != 0u
                                     ? decoded.upperUsage.vfLatency
                                     : decoded.upperUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((upperWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[upperWrite.reg][component] = m_cycle + latency;
        }
        m_vfRegReady[upperWrite.reg] = std::max(m_vfRegReady[upperWrite.reg], m_cycle + latency);
    }

    for (uint32_t bits = decoded.lowerUsage.viWrite & 0xFFFEu; bits != 0u; bits &= bits - 1u)
        m_viReady[static_cast<uint32_t>(__builtin_ctz(bits))] =
            m_cycle + (decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency);
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((decoded.upperUsage.accWrite & laneForComponent(component)) != 0u)
            m_accReady[component] = m_cycle + kAccForwardLatency;
    }
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, op == 0x2Eu ? 0xEu : dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du || op == 0x2Eu)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            addVfRead(usage, fs, dest);
            if (special <= 0x1Bu)
                addVfRead(usage, ft, laneForComponent(special & 3u));
            else if ((special >= 0x28u && special <= 0x2Eu))
                addVfRead(usage, ft, special == 0x2Eu ? 0xEu : dest);
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
    case 0x7E:
        // EFU (PCSX2 LowerOP_T3_xx): ESADD 70, ERSADD 71, ELENG 72, ERLENG 73, EATANxy 74, EATANxz 75, ESUM 76, ESQRT 78,
        // ERSQRT 79, ERCPR 7A, ESIN 7C, EATAN 7D, EEXP 7E (77 is invalid)
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x79:
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7D:
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x7C:
            usage.latency = 29u;
            break;
        case 0x7E:
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && (vfReadLanes(decoded.lowerUsage, upperWriteReg) != 0u || decoded.lowerUsage.vfWrite.reg == upperWriteReg))
    {
        decoded.upperVfShadowReg = upperWriteReg;
        if (decoded.lowerUsage.vfWrite.reg == upperWriteReg)
            decoded.suppressedLowerVf = upperWriteReg;
    }
    for (const InstructionUsage *usage : {&decoded.upperUsage, &decoded.lowerUsage})
    {
        for (uint32_t index = 0; index < usage->vfReadCount; ++index)
        {
            const VfAccess access = usage->vfRead[index];
            if (access.reg == 0u || access.lanes == 0u)
                continue;
            uint32_t slot = 0;
            while (slot < decoded.vfReadCount && decoded.vfReads[slot].reg != access.reg)
                ++slot;
            if (slot == decoded.vfReadCount)
                decoded.vfReads[decoded.vfReadCount++] = {access.reg, 0u};
            decoded.vfReads[slot].lanes |= access.lanes;
        }
        decoded.viReads |= usage->viRead & 0xFFFEu;
        decoded.accReads |= usage->accRead;
    }
    buzzClassifyFastUpper(decoded.upper, decoded.fastKind, decoded.fastSrc, decoded.fastBc, decoded.fastToAcc);
    decoded.lowerNop = !decoded.iBit && (decoded.lower == 0u || decoded.lower == 0x8000033Cu);
    return decoded;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    m_decodedReady.fill(0u); // buzz-native: decode lazily (the micro memory changes often, few pairs run)

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodedCodeCacheValid = true;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::getDecodedInstructionPairForPc(
    const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc)
{
    if ((pc & 7u) != 0u)
        return decodeInstructionPair(vuCode, pc);

    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (!trackedVu1Code)
        return decodeInstructionPair(vuCode, pc);

    const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
    if (!m_decodedCodeCacheValid ||
        m_cachedVuCode != vuCode ||
        m_cachedMemory != memory ||
        m_cachedCodeSize != codeSize ||
        m_cachedCodeGeneration != generation)
    {
        rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
    }
    const uint32_t pairIndex = pc / 8u;
    if (pairIndex >= kMaxDecodedPairs)
        return decodeInstructionPair(vuCode, pc);
    if (!m_decodedReady[pairIndex])
    {
        m_decodedCodeCache[pairIndex] = decodeInstructionPair(vuCode, pc);
        m_decodedReady[pairIndex] = 1u;
    }
    return m_decodedCodeCache[pairIndex];
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    RUNTIME_ERROR(
        "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
              << " reserved " << (upper ? "upper" : "lower")
              << "] cycle=" << m_cycle
              << " pc=0x" << std::hex << m_state.pc
              << " instruction=0x" << instruction
              << std::dec << '\n');
    m_stopRequested = true;
}

void VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    resetScheduler();
    g_rwNativeStopPc = m_state.pc;
    m_state.pc = startPC & microAddressMask();
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    if (runRwNative(vuCode, codeSize, vuData, dataSize, gs, memory, startPC, top, itop, maxCycles))
        return;
    // buzz-native: PS2X_VU1_DUMP_ITOP=n dumps code/data/state before and after the first MSCAL run with ITOP == n.
    static const long s_dumpItop = std::getenv("PS2X_VU1_DUMP_ITOP") ? std::atol(std::getenv("PS2X_VU1_DUMP_ITOP")) : -1;
    static int s_dumps = 0;
    const bool dump = m_unit == Unit::VU1 && s_dumpItop >= 0 && static_cast<long>(itop) == s_dumpItop && s_dumps < 1;
    auto writeDump = [&](const char *suffix)
    {
        char name[96];
        std::snprintf(name, sizeof(name), "vu1_itop%ld_%s.bin", s_dumpItop, suffix);
        if (FILE *f = std::fopen(name, "wb"))
        {
            std::fwrite(vuCode, 1, codeSize, f);
            std::fwrite(vuData, 1, dataSize, f);
            std::fwrite(m_state.vf, sizeof(m_state.vf), 1, f);
            std::fwrite(m_state.vi, sizeof(m_state.vi), 1, f);
            const uint32_t extra[4] = {startPC, top, itop, codeSize};
            std::fwrite(extra, sizeof(extra), 1, f);
            std::fclose(f);
        }
    };
    if (dump)
    {
        writeDump("before");
        char name[96];
        std::snprintf(name, sizeof(name), "vu1_itop%ld_trace.bin", s_dumpItop);
        m_buzzTrace = std::fopen(name, "wb");
    }
    FILE *snap = snapshotBegin(vuCode, codeSize, vuData, dataSize, startPC, top, itop, maxCycles, false);
    const auto leftStart = std::chrono::steady_clock::now();
    runVerified(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
    if (m_unit == Unit::VU1)
        rwNativeLeftOnVu(vuCode, codeSize, startPC & microAddressMask(), false, itop,
                         static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - leftStart).count()));
    snapshotEnd(snap, vuData, dataSize);
    if (dump)
    {
        if (m_buzzTrace)
            std::fclose(static_cast<FILE *>(m_buzzTrace));
        m_buzzTrace = nullptr;
        writeDump("after");
        ++s_dumps;
        std::fprintf(stderr, "[vu1-dump] itop=%u startPC=0x%x top=0x%x end pc=0x%x cycles=%llu\n", itop, startPC, top,
                     m_state.pc, static_cast<unsigned long long>(m_cycle));
    }
}

void VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    if (runRwNative(vuCode, codeSize, vuData, dataSize, gs, memory, m_state.pc, top, itop, maxCycles))
        return;
    const uint32_t resumePc = m_state.pc;
    FILE *snap = snapshotBegin(vuCode, codeSize, vuData, dataSize, m_state.pc, top, itop, maxCycles, true);
    const auto leftStart = std::chrono::steady_clock::now();
    runVerified(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
    if (m_unit == Unit::VU1)
        rwNativeLeftOnVu(vuCode, codeSize, resumePc, true, itop,
                         static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - leftStart).count()));
    snapshotEnd(snap, vuData, dataSize);
}

// buzz-native: PS2X_VU1_SNAP=M records, once M million VU1 pairs have run, the next 64 programs (state before and
// after) to vu1_snap_NNN.bin for the offline tools (tools/vu1bench, tools/rwnative); PS2X_VU1_SNAP_ENTRY=hex keeps only
// the programs starting at that address. An MSCNT continuation has bit 31 set in the header's start address.
FILE *VU1Interpreter::snapshotBegin(const uint8_t *vuCode, uint32_t codeSize, const uint8_t *vuData, uint32_t dataSize,
                                    uint32_t startPC, uint32_t top, uint32_t itop, uint32_t maxCycles, bool continuation)
{
    static const uint64_t s_snapAt = std::getenv("PS2X_VU1_SNAP") ? std::atoll(std::getenv("PS2X_VU1_SNAP")) * 1000000ull : 0ull;
    static const long s_entry = std::getenv("PS2X_VU1_SNAP_ENTRY") ? std::strtol(std::getenv("PS2X_VU1_SNAP_ENTRY"), nullptr, 16) : -1;
    static std::atomic<int> s_snaps{0};
    if (s_snapAt == 0u || m_unit != Unit::VU1 || buzz::g_vu1Pairs.load(std::memory_order_relaxed) < s_snapAt ||
        (s_entry >= 0 && static_cast<long>(startPC) != s_entry))
        return nullptr;
    const int index = s_snaps.fetch_add(1);
    if (index >= 64)
        return nullptr;
    char name[64];
    std::snprintf(name, sizeof(name), "vu1_snap_%03d.bin", index);
    FILE *snap = std::fopen(name, "wb");
    if (snap)
    {
        const uint32_t header[8] = {0x31555653u, codeSize, dataSize, startPC | (continuation ? 0x80000000u : 0u), top, itop,
                                    maxCycles, static_cast<uint32_t>(sizeof(VU1State))};
        std::fwrite(header, sizeof(header), 1, snap);
        std::fwrite(vuCode, 1, codeSize, snap);
        std::fwrite(vuData, 1, dataSize, snap);
        std::fwrite(&m_state, sizeof(VU1State), 1, snap);
        std::fwrite(&m_cycle, sizeof(m_cycle), 1, snap);
    }
    return snap;
}

void VU1Interpreter::snapshotEnd(FILE *snap, const uint8_t *vuData, uint32_t dataSize)
{
    if (!snap)
        return;
    std::fwrite(vuData, 1, dataSize, snap);
    std::fwrite(&m_state, sizeof(VU1State), 1, snap);
    std::fwrite(&m_cycle, sizeof(m_cycle), 1, snap);
    std::fclose(snap);
}

void VU1Interpreter::runVerified(uint8_t *vuCode, uint32_t codeSize,
                                 uint8_t *vuData, uint32_t dataSize,
                                 GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    static const uint64_t s_every = []
    {
        const char *env = std::getenv("PS2X_VU1_VERIFY");
        return env ? static_cast<uint64_t>(std::atoll(env)) : 0ull;
    }();
    static uint64_t s_calls = 0, s_checked = 0, s_partial = 0, s_bad = 0;
    if (s_every == 0u || m_reference || (++s_calls % s_every) != 0u)
    {
        const auto start = std::chrono::steady_clock::now();
        const uint64_t startCycle = m_cycle;
        run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
        buzz::g_vu1Cycles.fetch_add(m_cycle - startCycle, std::memory_order_relaxed);
        buzz::g_vu1Runs.fetch_add(1u, std::memory_order_relaxed);
        buzz::g_vu1Ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - start).count()),
                                std::memory_order_relaxed);
        return;
    }

    // Reference run first, on copies (its XGKICK packets are only captured).
    auto ref = std::make_unique<VU1Interpreter>(*this);
    ref->m_reference = true;
    ref->m_buzzTrace = nullptr;
    std::vector<uint8_t> refData(vuData, vuData + dataSize);
    std::vector<uint8_t> refGif, mainGif;
    ref->m_gifCapture = &refGif;
    ref->m_gifCaptureOnly = true;
    ref->run(vuCode, codeSize, refData.data(), dataSize, gs, memory, maxCycles);

    const uint32_t startPc = m_state.pc;
    m_gifCapture = &mainGif;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
    m_gifCapture = nullptr;

    ++s_checked;
    std::string diff;
    const auto note = [&](const char *what) { diff += ' '; diff += what; };
    if (ref->m_cycle != m_cycle)
        note("cycle");
    if (ref->m_state.pc != m_state.pc)
        note("pc");
    if (refGif != mainGif)
        note("gif");
    if (std::memcmp(refData.data(), vuData, dataSize) != 0)
    {
        note("data");
        static const bool s_detail = std::getenv("PS2X_VU1_VERIFY_DETAIL") != nullptr;
        if (s_detail)
        {
            uint32_t shown = 0, total = 0;
            for (uint32_t off = 0; off + 4u <= dataSize; off += 4u)
            {
                uint32_t a, b;
                std::memcpy(&a, refData.data() + off, 4);
                std::memcpy(&b, vuData + off, 4);
                if (a == b)
                    continue;
                ++total;
                if (shown++ < 4u)
                {
                    float fa, fb;
                    std::memcpy(&fa, &a, 4);
                    std::memcpy(&fb, &b, 4);
                    std::fprintf(stderr, "[vu1-verify]   data+0x%x ref %08x (%g) loose %08x (%g)\n", off, a, fa, b, fb);
                }
            }
            std::fprintf(stderr, "[vu1-verify]   %u data words differ\n", total);
        }
    }
    const bool settled = !ref->pipelinesPending() && !pipelinesPending();
    if (settled)
    {
        if (std::memcmp(ref->m_state.vf, m_state.vf, sizeof(m_state.vf)) != 0)
            note("vf");
        if (std::memcmp(ref->m_state.vi, m_state.vi, sizeof(m_state.vi)) != 0)
            note("vi");
        if (std::memcmp(ref->m_state.acc, m_state.acc, sizeof(m_state.acc)) != 0)
            note("acc");
        if (std::memcmp(&ref->m_state.q, &m_state.q, sizeof(float)) != 0 ||
            std::memcmp(&ref->m_state.p, &m_state.p, sizeof(float)) != 0 ||
            std::memcmp(&ref->m_state.i, &m_state.i, sizeof(float)) != 0 || ref->m_state.r != m_state.r)
            note("qpir");
        // loose mode keeps MAC and CLIP only (status is never read by the game's microcode)
        if (ref->m_state.mac != m_state.mac || ref->m_state.clip != m_state.clip ||
            (!m_loose && ref->m_state.status != m_state.status))
        {
            note("flags");
            if (std::getenv("PS2X_VU1_VERIFY_DETAIL"))
                std::fprintf(stderr, "[vu1-verify]   mac ref %04x main %04x, clip ref %06x main %06x\n", ref->m_state.mac,
                             m_state.mac, ref->m_state.clip, m_state.clip);
        }
    }
    else
        ++s_partial;
    if (!diff.empty())
    {
        ++s_bad;
        if (s_bad <= 20u)
            std::fprintf(stderr, "[vu1-verify] MISMATCH run %llu start pc=0x%x end pc=0x%x cycles=%llu:%s\n",
                         static_cast<unsigned long long>(s_checked), startPc, m_state.pc,
                         static_cast<unsigned long long>(m_cycle), diff.c_str());
    }
    if ((s_checked % 2000u) == 0u)
        std::fprintf(stderr, "[vu1-verify] %llu runs checked, %llu not settled, %llu mismatches\n",
                     static_cast<unsigned long long>(s_checked), static_cast<unsigned long long>(s_partial),
                     static_cast<unsigned long long>(s_bad));
}

// buzz-native: recompiled blocks (ps2_vu1_jit.h). index[pair]: -2 not looked up yet, <= -3 none
// (-3 - pairs of the block), else table entry.
struct VU1Interpreter::BlockCache
{
    const uint8_t *code = nullptr;
    uint64_t generation = ~0ull;
    std::array<int32_t, kMaxDecodedPairs> index{};
};

namespace
{
    const std::unordered_map<uint64_t, uint32_t> &vu1BlockTable()
    {
        static const std::unordered_map<uint64_t, uint32_t> table = []
        {
            std::unordered_map<uint64_t, uint32_t> map;
            for (size_t i = 0; i < g_buzzVu1BlockCount; ++i)
                map.emplace(g_buzzVu1Blocks[i].hash, static_cast<uint32_t>(i));
            return map;
        }();
        return table;
    }

    // PS2X_VU1_BLOCK_DUMP=file: blocks run without a recompiled version are appended there for tools/vu1recomp
    FILE *vu1BlockDump()
    {
        static FILE *file = []() -> FILE *
        {
            const char *path = std::getenv("PS2X_VU1_BLOCK_DUMP");
            return path ? std::fopen(path, "ab") : nullptr;
        }();
        return file;
    }
}

void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;
    const uint32_t entryPc = m_state.pc;

    const int previousRoundingMode = std::fegetround();
    const bool useVuRounding = std::fesetround(FE_TOWARDZERO) == 0;
    static const bool s_loose = !(std::getenv("PS2X_VU1_STRICT") && std::atoi(std::getenv("PS2X_VU1_STRICT")) != 0);
    m_loose = s_loose && !m_reference && m_unit == Unit::VU1;
    const unsigned previousCsr = _mm_getcsr();
    if (m_loose)
        _mm_setcsr(_mm_getcsr() | 0x8040u); // FTZ | DAZ: no denormal operand or result, as on the VU
    const uint64_t budgetEnd = m_cycle + maxCycles;
    bool programEnded = false;
    // buzz-native experiment, PS2X_NO_POINTLIGHTS=1: RenderWare's lighting program skips its point lights (the light
    // list dispatch at 0x3f0 jumps to the point light's exit at 0x7c0 instead of its per-vertex loop at 0x658)
    static const bool s_noPointLights = std::getenv("PS2X_NO_POINTLIGHTS") != nullptr;
    if (s_noPointLights && m_unit == Unit::VU1 && codeSize == 0x4000u && vu1Word(vuCode, 0x3f0u) == 0x5003304cu &&
        vu1Word(vuCode, 0x7c0u) == 0x4000077du && vu1Word(vuCode, 0x7c8u) == 0x10021002u)
    {
        const uint32_t patched = 0x50033079u; // IBEQ vi3, vi6, 0x07c0
        std::memcpy(vuCode + 0x3f0u, &patched, sizeof(patched));
        m_decodedCodeCacheValid = false;
        if (m_blocks)
            m_blocks->code = nullptr;
    }
    // The micro memory cannot change while the program runs (VIF MPG and EE writes happen between runs), so the
    // decoded-pair cache is validated once and then read in place.
    bool cacheInPlace = false;
    if (!m_reference && memory != nullptr &&
        vuCode == (m_unit == Unit::VU1 ? memory->getVU1Code() : memory->getVU0Code()))
    {
        const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
        if (!m_decodedCodeCacheValid || m_cachedVuCode != vuCode || m_cachedMemory != memory ||
            m_cachedCodeSize != codeSize || m_cachedCodeGeneration != generation)
        {
            rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
        }
        cacheInPlace = true;
    }
    const uint32_t cachedPairs = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    uint64_t pairCount = 0;
    DecodedInstructionPair scratchPair;

    // buzz-native: recompiled blocks (PS2X_VU1_JIT=0 disables them); off while tracing or counting pcs
    static const bool s_blocksWanted = !(std::getenv("PS2X_VU1_JIT") && std::atoi(std::getenv("PS2X_VU1_JIT")) == 0) &&
                                       !std::getenv("PS2X_VU1_PCHIST") && (g_buzzVu1BlockCount != 0u || vu1BlockDump());
    const bool useBlocks = s_blocksWanted && cacheInPlace && m_unit == Unit::VU1 && codeSize == 0x4000u && !m_buzzTrace;
    BlockCache *blocks = nullptr;
    if (useBlocks)
    {
        if (!m_blocks)
            m_blocks = std::make_shared<BlockCache>();
        blocks = m_blocks.get();
        const uint64_t generation = memory->getVU1CodeGeneration();
        if (blocks->code != vuCode || blocks->generation != generation)
        {
            blocks->index.fill(-2);
            blocks->code = vuCode;
            blocks->generation = generation;
        }
    }
    Vu1BlockCtx blockCtx;
    blockCtx.budgetEnd = budgetEnd;
    blockCtx.vuData = vuData;
    blockCtx.dataSize = dataSize;
    blockCtx.gs = &gs;
    blockCtx.memory = memory;
    uint32_t missNext = UINT32_MAX, missEnd = 0; // interpreted block in progress: next pc, end

    while (m_cycle < budgetEnd && !m_stopRequested)
    {
        if (m_cycle >= m_nextCommitCycle)
            commitReadyPipelines();
        if (m_state.pc + 8u > codeSize)
            break;

        // a block without a recompiled version is interpreted pair by pair; its inner pcs are not looked up
        if (blocks && !m_state.branchPending && !m_state.ebit && !m_state.haltAfterDelaySlot && (m_state.pc & 7u) == 0u)
        {
            if (m_state.pc == missNext && m_state.pc < missEnd)
                missNext += 8u;
            else
            {
                int32_t &slot = blocks->index[m_state.pc / 8u];
                if (slot == -2)
                {
                    const uint32_t pairs = vu1ScanBlock(vuCode, codeSize, m_state.pc);
                    slot = -3 - static_cast<int32_t>(pairs);
                    if (pairs != 0u)
                    {
                        const uint64_t hash = vu1BlockHash(vuCode, m_state.pc, pairs);
                        const auto &table = vu1BlockTable();
                        const auto found = table.find(hash);
                        if (found != table.end() && g_buzzVu1Blocks[found->second].pc == m_state.pc &&
                            g_buzzVu1Blocks[found->second].pairs == pairs)
                            slot = static_cast<int32_t>(found->second);
                        else if (FILE *dump = vu1BlockDump())
                        {
                            static std::unordered_set<uint64_t> s_dumped;
                            if (s_dumped.insert(hash).second)
                            {
                                const uint32_t header[2] = {m_state.pc, pairs};
                                std::fwrite(header, sizeof(header), 1, dump);
                                std::fwrite(vuCode + m_state.pc, 8u, pairs, dump);
                                std::fflush(dump);
                            }
                        }
                    }
                }
                blockCtx.pairs = 0;
                if (slot >= 0 && g_buzzVu1Blocks[slot].fn(*this, blockCtx))
                {
                    // the blocks leave the state lazy (Vu1Jit::leaveR): the next recompiled block is entered
                    // directly, and the run loop's invariant is restored once the chain stops
                    while (!blockCtx.programEnded && !m_state.branchPending && !m_state.ebit && !m_state.haltAfterDelaySlot)
                    {
                        const int32_t next = blocks->index[m_state.pc / 8u];
                        if (next < 0 || !g_buzzVu1Blocks[next].fn(*this, blockCtx))
                            break;
                    }
                    Vu1Jit::exitR(*this, m_cycle);
                    pairCount += blockCtx.pairs;
                    if (blockCtx.programEnded)
                    {
                        blockCtx.programEnded = false;
                        programEnded = true;
                        break;
                    }
                    continue;
                }
                missNext = m_state.pc + 8u;
                missEnd = m_state.pc + 8u * (slot >= 0 ? g_buzzVu1Blocks[slot].pairs : static_cast<uint32_t>(-3 - slot));
            }
        }

        const DecodedInstructionPair *decodedPtr = &scratchPair;
        if (cacheInPlace && (m_state.pc & 7u) == 0u && m_state.pc / 8u < cachedPairs)
        {
            const uint32_t pairIndex = m_state.pc / 8u;
            if (!m_decodedReady[pairIndex])
            {
                m_decodedCodeCache[pairIndex] = decodeInstructionPair(vuCode, m_state.pc);
                m_decodedReady[pairIndex] = 1u;
            }
            decodedPtr = &m_decodedCodeCache[pairIndex];
        }
        else
            scratchPair = getDecodedInstructionPairForPc(vuCode, codeSize, memory, m_state.pc);
        const DecodedInstructionPair &decoded = *decodedPtr;
        if (m_unit == Unit::VU1 && !m_reference)
        {
            ++pairCount;
            // PS2X_VU1_PCHIST=N: after N million VU1 pairs, print the hottest micro PCs once
            static const uint64_t s_histAt = []
            {
                const char *env = std::getenv("PS2X_VU1_PCHIST");
                return env ? static_cast<uint64_t>(std::atoll(env)) * 1000000ull : 0ull;
            }();
            if (s_histAt != 0u)
            {
                static std::array<uint64_t, 0x4000 / 8> s_hist{};
                static uint64_t s_total = 0;
                ++s_hist[(m_state.pc & 0x3FFFu) / 8u];
                if (++s_total == s_histAt)
                {
                    std::vector<std::pair<uint64_t, uint32_t>> top;
                    for (uint32_t i = 0; i < s_hist.size(); ++i)
                        if (s_hist[i] != 0u)
                            top.emplace_back(s_hist[i], i * 8u);
                    std::sort(top.rbegin(), top.rend());
                    std::fprintf(stderr, "[vu1-hist] %llu pairs, %zu distinct pcs\n", static_cast<unsigned long long>(s_total), top.size());
                    for (size_t i = 0; i < top.size() && i < 60u; ++i)
                        std::fprintf(stderr, "[vu1-hist] pc=%04x %.2f%%\n", top[i].second, 100.0 * top[i].first / s_total);
                    // also dump the code for disassembly
                    if (FILE *f = std::fopen("vu1_code_hist.bin", "wb"))
                    {
                        std::fwrite(vuCode, 1, codeSize, f);
                        std::fclose(f);
                    }
                }
            }
        }
        if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
        {
            reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
            break;
        }

        uint64_t readyCycle = calculatePairReadyCycle(decoded);
        while (readyCycle > m_cycle)
        {
            if (readyCycle >= budgetEnd)
            {
                advanceTo(budgetEnd);
                break;
            }
            advanceTo(readyCycle);
            readyCycle = calculatePairReadyCycle(decoded);
        }
        if (m_cycle >= budgetEnd)
            break;

        uint8_t writtenVi = 0u;
        int32_t oldVi = 0;
        if ((decoded.lowerUsage.viWrite & 0xFFFEu) != 0u)
        {
            writtenVi = static_cast<uint8_t>(__builtin_ctz(decoded.lowerUsage.viWrite & 0xFFFEu));
            oldVi = m_state.vi[writtenVi];
        }
        const bool reference = m_reference;

        const VfAccess upperWrite = decoded.upperUsage.vfWrite;
        const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
        const bool hasUpperWrite = upperWrite.reg != 0u;
        const bool hasLowerWrite = lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg;
        const bool hasDistinctLowerWrite = hasLowerWrite && (!hasUpperWrite || lowerWrite.reg != upperWrite.reg);
        float oldUpperVf[4]{};
        float newUpperVf[4]{};
        float oldLowerVf[4]{};
        float newLowerVf[4]{};
        float oldAcc[4]{};
        float newAcc[4]{};
        if (reference && hasUpperWrite)
            std::memcpy(oldUpperVf, m_state.vf[upperWrite.reg], sizeof(oldUpperVf));
        if (reference && hasDistinctLowerWrite)
            std::memcpy(oldLowerVf, m_state.vf[lowerWrite.reg], sizeof(oldLowerVf));
        if (reference && decoded.upperUsage.accWrite != 0u)
            std::memcpy(oldAcc, m_state.acc, sizeof(oldAcc));

        const auto runUpper = [&]()
        {
            if (reference || decoded.fastKind == 0u || !execUpperFast(decoded))
                execUpper(decoded.upper);
        };
        if (decoded.iBit)
        {
            runUpper();
            float immediate = 0.0f;
            std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
            m_state.i = normalizeOperand(immediate);
        }
        else if (decoded.upperVfShadowReg != 0u)
        {
            float oldVf[4]{};
            float upperVf[4]{};
            std::memcpy(oldVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(oldVf));
            runUpper();
            std::memcpy(upperVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(upperVf));
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        oldVf,
                        sizeof(oldVf));
            if (!decoded.lowerNop)
                execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        upperVf,
                        sizeof(upperVf));
        }
        else
        {
            runUpper();
            // vf0 is constant. Microcode uses it as a discard destination to keep
            // only the MAC flags, so the lower instruction must still read (0,0,0,1).
            m_state.vf[0][0] = 0.0f;
            m_state.vf[0][1] = 0.0f;
            m_state.vf[0][2] = 0.0f;
            m_state.vf[0][3] = 1.0f;
            if (!decoded.lowerNop)
                execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
        }

        m_viBranchBackupValid = false;

        if (reference && hasUpperWrite)
        {
            std::memcpy(newUpperVf, m_state.vf[upperWrite.reg], sizeof(newUpperVf));
            std::memcpy(m_state.vf[upperWrite.reg], oldUpperVf, sizeof(oldUpperVf));
            const uint32_t latency =
                decoded.upperUsage.vfLatency != 0u
                    ? decoded.upperUsage.vfLatency
                    : decoded.upperUsage.latency;
            queueVfWrite(upperWrite.reg, upperWrite.lanes, newUpperVf, latency);
        }
        if (reference && hasDistinctLowerWrite)
        {
            std::memcpy(newLowerVf, m_state.vf[lowerWrite.reg], sizeof(newLowerVf));
            std::memcpy(m_state.vf[lowerWrite.reg], oldLowerVf, sizeof(oldLowerVf));
            const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                         ? decoded.lowerUsage.vfLatency
                                         : decoded.lowerUsage.latency;
            queueVfWrite(lowerWrite.reg, lowerWrite.lanes, newLowerVf, latency);
        }
        if (reference && decoded.upperUsage.accWrite != 0u)
        {
            std::memcpy(newAcc, m_state.acc, sizeof(newAcc));
            std::memcpy(m_state.acc, oldAcc, sizeof(oldAcc));
            // ACC is forwarded to the next upper instruction. Its arithmetic
            // flags still use the normal four-cycle FMAC timeline.
            queueAccWrite(decoded.upperUsage.accWrite, newAcc,
                          kAccForwardLatency);
        }
        if (reference && writtenVi != 0u)
        {
            const int32_t newVi = m_state.vi[writtenVi];
            m_state.vi[writtenVi] = oldVi;
            const uint32_t latency =
                decoded.lowerUsage.viLatency != 0u
                    ? decoded.lowerUsage.viLatency
                    : decoded.lowerUsage.latency;
            queueViWrite(writtenVi, newVi, latency);
        }

        if (!reference && writtenVi != 0u)
            m_state.vi[writtenVi] = static_cast<int16_t>(m_state.vi[writtenVi]); // as the VI commit does

        markPairWrites(decoded);
        if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
            recordViWriteForBranch(writtenVi, oldVi);

        m_state.vf[0][0] = 0.0f;
        m_state.vf[0][1] = 0.0f;
        m_state.vf[0][2] = 0.0f;
        m_state.vf[0][3] = 1.0f;
        m_state.vi[0] = 0;

        if (m_buzzTrace)
        {
            uint32_t rec[18];
            rec[0] = m_state.pc;
            rec[1] = static_cast<uint32_t>(m_cycle);
            std::memcpy(rec + 2, m_state.vi, sizeof(m_state.vi));
            std::fwrite(rec, sizeof(rec), 1, static_cast<FILE *>(m_buzzTrace));
        }
        uint32_t nextPc = m_state.pc + 8u;
        if (nextPc >= codeSize)
            nextPc = 0u;
        m_state.pc = nextPc;

        if (m_state.branchPending)
        {
            if (m_state.branchDelay == 0u)
            {
                m_state.pc = m_state.branchTarget & microAddressMask();
                m_state.branchPending = false;
            }
            else
            {
                --m_state.branchDelay;
            }
        }

        const bool dHalt = decoded.dBit && m_state.dBitEnabled;
        const bool tHalt = decoded.tBit && m_state.tBitEnabled;
        const bool haltBit = dHalt || tHalt;
        const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

        if (m_state.haltAfterDelaySlot)
        {
            m_state.stoppedByD = m_pendingHaltD;
            m_state.stoppedByT = m_pendingHaltT;
            programEnded = true;
        }
        else if (m_state.ebit)
            programEnded = true;
        else if (haltBit && !haltBranch)
        {
            m_state.stoppedByD = dHalt;
            m_state.stoppedByT = tHalt;
            programEnded = true;
        }
        else if (decoded.eBit)
            m_state.ebit = true;
        else if (haltBranch)
        {
            m_state.haltAfterDelaySlot = true;
            m_pendingHaltD = dHalt;
            m_pendingHaltT = tHalt;
        }

        advanceOneCycle();
        if (programEnded)
            break;
    }

    if (programEnded)
    {
        flushPipelines();
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    m_state.cycles = m_cycle;
    if (pairCount != 0u)
        buzz::g_vu1Pairs.fetch_add(pairCount, std::memory_order_relaxed);
    // buzz-native: PS2X_VU1_PROG_STATS=1 sums the pairs run per VU1 microcode image (hash of the 16 KiB code memory,
    // taken again after each upload) and entry address (MSCAL target, or where an MSCNT resumes) and saves each image
    // to vu1prog_<hash>.bin, to tell RenderWare pipelines apart
    static const bool s_progStats = std::getenv("PS2X_VU1_PROG_STATS") != nullptr;
    if (s_progStats && m_unit == Unit::VU1 && vuCode && codeSize)
    {
        struct ProgStat { uint64_t pairs = 0, runs = 0; };
        static std::map<std::pair<uint64_t, uint32_t>, ProgStat> s_stats;
        static uint64_t s_gen = ~0ull, s_hash = 0;
        static auto s_last = std::chrono::steady_clock::now();
        const uint64_t gen = memory->getVU1CodeGeneration();
        if (gen != s_gen)
        {
            uint64_t h = 1469598103934665603ull;
            for (uint32_t i = 0; i < codeSize; ++i)
                h = (h ^ vuCode[i]) * 1099511628211ull;
            s_gen = gen;
            s_hash = h;
            if (s_stats.lower_bound({h, 0u}) == s_stats.end() || s_stats.lower_bound({h, 0u})->first.first != h)
            {
                char name[64];
                std::snprintf(name, sizeof(name), "vu1prog_%016llx.bin", static_cast<unsigned long long>(h));
                if (FILE *f = std::fopen(name, "wb"))
                {
                    std::fwrite(vuCode, 1, codeSize, f);
                    std::fclose(f);
                }
            }
        }
        ProgStat &st = s_stats[{s_hash, entryPc}];
        st.pairs += pairCount;
        st.runs += 1;
        const auto now = std::chrono::steady_clock::now();
        if (now - s_last > std::chrono::seconds(10))
        {
            s_last = now;
            uint64_t total = 0;
            for (const auto &kv : s_stats)
                total += kv.second.pairs;
            for (const auto &kv : s_stats)
                std::fprintf(stderr, "[vu1prog] %016llx entry=%04x pairs=%llu (%.1f%%) runs=%llu\n",
                             static_cast<unsigned long long>(kv.first.first), kv.first.second,
                             static_cast<unsigned long long>(kv.second.pairs),
                             total ? 100.0 * kv.second.pairs / total : 0.0, static_cast<unsigned long long>(kv.second.runs));
            for (auto &kv : s_stats)
                kv.second = ProgStat{};
        }
    }
    if (m_loose)
        _mm_setcsr((_mm_getcsr() & ~0x8040u) | (previousCsr & 0x8040u));
    if (useVuRounding && previousRoundingMode != -1)
        std::fesetround(previousRoundingMode);
}
