// vu1recomp — turns VU1 micro-program blocks recorded by the runtime (PS2X_VU1_BLOCK_DUMP=file) into C++ for the
// runtime's block table (ps2_vu1_jit.h). Each pair is decoded with the runtime's own decoder, so the generated code
// sees the same hazards, latencies and fast paths as the interpreter. Build: tools/build_vu1recomp.sh
//
// The generated block keeps the issue cycles in locals ("register timing", see ps2_vu1_jit.h): the generator knows
// which earlier pair of the block wrote each operand lane (or that it comes from before the block), so each pair's
// issue offset is a max over a few locals; flag entries that a later one replaces before anything can read them
// are reduced to their sticky bits.
//
// Usage: vu1recomp out.cpp dump1.bin [dump2.bin ...]
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <regex>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#define private public // generator only: reach VU1Interpreter's decoder
#include "runtime/ps2_vu1.h"
#undef private
#include "../ext/PS2Recomp/ps2xRuntime/src/lib/vu/ps2_vu1_detail.h"
#include "../ext/PS2Recomp/ps2xRuntime/src/lib/vu/ps2_vu1_jit.h"

#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace
{
    using Pair = VU1Interpreter::DecodedInstructionPair;
    using Usage = VU1Interpreter::InstructionUsage;

    struct Block
    {
        uint32_t pc = 0, pairs = 0;
        uint64_t hash = 0;
        std::vector<uint8_t> code; // the whole 16 KiB micro memory, block words in place
    };

    std::string out;
    bool g_lowerGeneric = false; // the block calls lowerGenericAt (no static schedule)
    std::string g_staticFns;     // the blocks' static variants
    size_t g_staticBlocks = 0;
    void emit(const char *format, ...)
    {
        char buffer[1024];
        va_list args;
        va_start(args, format);
        std::vsnprintf(buffer, sizeof(buffer), format, args);
        va_end(args);
        out += buffer;
    }

    uint8_t latencyOf(const Usage &usage, uint8_t specific) { return specific != 0u ? specific : usage.latency; }
    uint8_t laneBit(uint32_t component) { return static_cast<uint8_t>(1u << (3u - component)); }

    // lower instructions reading MAC/status/clip flags (FCEQ..FCGET), FSSET/FCSET included
    bool readsFlags(const Pair &d)
    {
        if (d.iBit || d.lowerNop)
            return false;
        const uint8_t opHi = (d.lower >> 25) & 0x7Fu;
        return opHi >= 0x10u && opHi <= 0x1Cu;
    }
    // the readers of what an FMAC entry writes: FSEQ..FSOR (status, FSSET included) and FMEQ..FMOR (MAC).
    // FCEQ, FCSET, FCAND, FCOR and FCGET only touch CLIP, which FMAC entries leave alone.
    bool readsMacOrStatus(const Pair &d)
    {
        if (d.iBit || d.lowerNop)
            return false;
        const uint8_t opHi = (d.lower >> 25) & 0x7Fu;
        return opHi >= 0x14u && opHi <= 0x1Bu;
    }
    bool setsFlags(const Pair &d) // FSSET / FCSET modify the entries issued in their own cycle
    {
        if (d.iBit || d.lowerNop)
            return false;
        const uint8_t opHi = (d.lower >> 25) & 0x7Fu;
        return opHi == 0x11u || opHi == 0x15u;
    }
    // upper writing MAC and status for sure: the fast arithmetic kinds (not MAX/MINI) with a destination, OPMULA,
    // OPMSUB. Returns 1 for a fast one, 2 for a generic one, 0 otherwise.
    int flagWriter(const Pair &d)
    {
        const uint32_t upper = d.upper;
        if (DEST(upper) == 0u)
            return 0;
        if (d.fastKind >= vu1fast::FastAdd && d.fastKind <= vu1fast::FastMsub)
            return 1;
        const uint8_t op = upper & 0x3Fu;
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        if (op == 0x2Eu || (op >= 0x3Cu && special == 0x2Eu))
            return 2;
        return 0;
    }
    bool readsQ(const Pair &d) { return d.fastKind != 0u && d.fastSrc == vu1fast::SrcQ; }

    // could the pair write VF0 (the run loop then restores it)? VI0 writes are all guarded by "reg != 0".
    bool writesVf0(const Pair &d)
    {
        const uint32_t upper = d.upper;
        const uint8_t op = upper & 0x3Fu;
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        if (op <= 0x2Fu && FD(upper) == 0u)
            return true;
        if (op >= 0x3Cu && ((special >= 0x10u && special <= 0x17u) || special == 0x1Du) && FT(upper) == 0u)
            return true;
        if (d.iBit || d.lowerNop)
            return false;
        const uint32_t lower = d.lower;
        const uint8_t opHi = (lower >> 25) & 0x7Fu;
        if (opHi == 0x00u)
            return FT(lower) == 0u;
        if (opHi != 0x40u)
            return false;
        const uint8_t funct = lower & 0x3Fu;
        if (funct < 0x3Cu)
            return false;
        const uint8_t funct2 = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
        switch (funct2)
        {
        case 0x30: case 0x31: case 0x34: case 0x36: case 0x3D: case 0x40: case 0x41: case 0x64:
            return FT(lower) == 0u;
        default:
            return false;
        }
    }

    // the lower instruction as execLower does it (stores written at issue); generic call otherwise
    void emitLower(uint32_t pc, uint32_t instr, uint32_t upper)
    {
        const uint8_t opHi = (instr >> 25) & 0x7F;
        const uint8_t dest = (instr >> 21) & 0xF;
        const uint32_t mask = 0x3FFFu;
        const auto rel = [&]() { return static_cast<uint32_t>((pc + 8 + IMM11(instr) * 8) & mask); };
        switch (opHi)
        {
        case 0x00:
            emit("    J::loadNow(vu, c, %u, %u, J::qwordAt(vu, %u, %d));\n", FT(instr), dest, VIS(instr), IMM11(instr));
            return;
        case 0x01:
            emit("    J::storeNow(c, vu.m_state.vf[%u], %u, J::qwordAt(vu, %u, %d));\n", FS(instr), dest, VIT(instr), IMM11(instr));
            return;
        case 0x04:
            emit("    J::ilwNow(vu, c, %u, %u, J::qwordAt(vu, %u, %d));\n", VIT(instr), dest, VIS(instr), IMM11(instr));
            return;
        case 0x05:
            emit("    J::storeViNow(vu, c, %u, %u, J::qwordAt(vu, %u, %d));\n", VIT(instr), dest, VIS(instr), IMM11(instr));
            return;
        case 0x08:
        case 0x09:
        {
            const int16_t imm = (int16_t)(instr & 0x7FF) | ((instr >> 10) & 0x7800);
            if (VIT(instr) != 0)
                emit("    vu.m_state.vi[%u] = (int16_t)(vu.m_state.vi[%u] %c (int16_t)%d);\n", VIT(instr), VIS(instr),
                     opHi == 0x08 ? '+' : '-', imm);
            return;
        }
        case 0x20:
            emit("    J::branchTo(vu, 0x%xu);\n", rel());
            return;
        case 0x21:
            if (VIT(instr) != 0)
                emit("    vu.m_state.vi[%u] = %d;\n", VIT(instr), static_cast<int32_t>((pc + 16) / 8));
            emit("    J::branchTo(vu, 0x%xu);\n", rel());
            return;
        case 0x24:
            emit("    J::branchTo(vu, ((uint32_t)(uint16_t)J::branchVi(vu, %u) * 8u) & 0x3FFFu);\n", VIS(instr));
            return;
        case 0x25:
            emit("    {\n        const uint32_t target = ((uint32_t)(uint16_t)J::branchVi(vu, %u) * 8u) & 0x3FFFu;\n", VIS(instr));
            if (VIT(instr) != 0)
                emit("        vu.m_state.vi[%u] = %d;\n", VIT(instr), static_cast<int32_t>((pc + 16) / 8));
            emit("        J::branchTo(vu, target);\n    }\n");
            return;
        case 0x28:
        case 0x29:
            emit("    if ((int16_t)J::branchVi(vu, %u) %s (int16_t)J::branchVi(vu, %u))\n        J::branchTo(vu, 0x%xu);\n",
                 VIS(instr), opHi == 0x28 ? "==" : "!=", VIT(instr), rel());
            return;
        case 0x10: // FCEQ
        case 0x12: // FCAND
        case 0x13: // FCOR
        case 0x14: // FSEQ
        case 0x16: // FSAND
        case 0x17: // FSOR
        case 0x18: // FMEQ
        case 0x1A: // FMAND
        case 0x1B: // FMOR
        case 0x1C: // FCGET
            emit("    J::flagReadAt(vu, 0x%08xu, c0 + o);\n", instr);
            return;
        case 0x2C:
        case 0x2D:
        case 0x2E:
        case 0x2F:
        {
            static const char *cmp[4] = {"< 0", "> 0", "<= 0", ">= 0"};
            emit("    if ((int16_t)J::branchVi(vu, %u) %s)\n        J::branchTo(vu, 0x%xu);\n", VIS(instr), cmp[opHi - 0x2C], rel());
            return;
        }
        case 0x40:
        {
            const uint8_t funct = instr & 0x3Fu;
            const uint8_t vfT = FT(instr), vfS = FS(instr), viT = VIT(instr), viS = VIS(instr), viD = VID(instr);
            switch (funct)
            {
            case 0x30:
            case 0x31:
                if (viD != 0)
                    emit("    vu.m_state.vi[%u] = (int16_t)(vu.m_state.vi[%u] %c vu.m_state.vi[%u]);\n", viD, viS,
                         funct == 0x30 ? '+' : '-', viT);
                return;
            case 0x32:
            {
                const int16_t imm5 = (int16_t)((int32_t)((instr >> 6) & 0x1F) << 27 >> 27);
                if (viT != 0)
                    emit("    vu.m_state.vi[%u] = (int16_t)(vu.m_state.vi[%u] + (int16_t)%d);\n", viT, viS, imm5);
                return;
            }
            case 0x34:
            case 0x35:
                if (viD != 0)
                    emit("    vu.m_state.vi[%u] = vu.m_state.vi[%u] %c vu.m_state.vi[%u];\n", viD, viS, funct == 0x34 ? '&' : '|', viT);
                return;
            case 0x3C:
            case 0x3D:
            case 0x3E:
            case 0x3F:
            {
                const uint8_t funct2 = (uint8_t)((instr & 0x3u) | ((instr >> 4) & 0x7Cu));
                switch (funct2)
                {
                case 0x30:
                    emit("    J::move(vu, %u, %u, %u);\n", vfT, vfS, dest);
                    return;
                case 0x31:
                    emit("    J::mr32(vu, %u, %u, %u);\n", vfT, vfS, dest);
                    return;
                case 0x34:
                    emit("    J::loadNow(vu, c, %u, %u, J::qwordOf(vu, %u));\n    J::viInc(vu, %u, 1);\n", vfT, dest, viS, viS);
                    return;
                case 0x35:
                    emit("    J::storeNow(c, vu.m_state.vf[%u], %u, J::qwordOf(vu, %u));\n    J::viInc(vu, %u, 1);\n", vfS, dest,
                         viT, viT);
                    return;
                case 0x36:
                    emit("    J::viInc(vu, %u, -1);\n    J::loadNow(vu, c, %u, %u, J::qwordOf(vu, %u));\n", viS, vfT, dest, viS);
                    return;
                case 0x37:
                    emit("    J::viInc(vu, %u, -1);\n    J::storeNow(c, vu.m_state.vf[%u], %u, J::qwordOf(vu, %u));\n", viT, vfS,
                         dest, viT);
                    return;
                case 0x38: // DIV
                    emit("    J::divAt(vu, %u, %u, %u, %u, c0 + o);\n", vfS, (instr >> 21) & 0x3u, vfT, (instr >> 23) & 0x3u);
                    return;
                case 0x39: // SQRT
                    emit("    J::sqrtAt(vu, %u, %u, c0 + o);\n", vfT, (instr >> 23) & 0x3u);
                    return;
                case 0x3A: // RSQRT
                    emit("    J::rsqrtAt(vu, %u, %u, %u, %u, c0 + o);\n", vfS, (instr >> 21) & 0x3u, vfT, (instr >> 23) & 0x3u);
                    return;
                case 0x3B: // WAITQ
                case 0x7B: // WAITP
                    return;
                case 0x3C:
                    emit("    J::mtir(vu, %u, %u, %u);\n", viT, vfS, (instr >> 21) & 0x3u);
                    return;
                case 0x3D:
                    emit("    J::mfir(vu, %u, %u, %u);\n", vfT, viS, dest);
                    return;
                case 0x3E:
                    emit("    J::ilwNow(vu, c, %u, %u, J::qwordOf(vu, %u));\n", viT, dest, viS);
                    return;
                case 0x3F:
                    emit("    J::storeViNow(vu, c, %u, %u, J::qwordOf(vu, %u));\n", viT, dest, viS);
                    return;
                case 0x68:
                case 0x69:
                    if (viT != 0)
                        emit("    vu.m_state.vi[%u] = (int32_t)(vu.m_state.%s & 0x3FFu);\n", viT, funct2 == 0x68 ? "top" : "itop");
                    return;
                default:
                    break;
                }
                break;
            }
            default:
                break;
            }
            break;
        }
        default:
            break;
        }
        emit("    J::lowerGenericAt(vu, c, 0x%08xu, 0x%08xu, c0 + o, 0x%xu);\n", instr, upper, pc);
        g_lowerGeneric = true;
    }

    void emitUpper(const Pair &d, bool dead, uint8_t normalInputs)
    {
        const uint32_t instr = d.upper;
        const uint8_t op = instr & 0x3Fu;
        const uint8_t special = static_cast<uint8_t>((instr & 3u) | ((instr >> 4) & 0x7Cu));
        if (readsQ(d))
            emit("    J::commitQ(vu, c0 + o);\n");
        if (d.fastKind != 0u)
            emit("    if (!J::upperFast<J::%s, %uu>(vu, 0x%08xu, %u, %u, %u, %s, c0 + o, &acc))\n        J::upperGenericAt(vu, 0x%08xu, c0 + o, acc);\n",
                 dead ? "FlagsDead" : "FlagsLive", normalInputs, instr, d.fastKind, d.fastSrc, d.fastBc, d.fastToAcc ? "true" : "false", instr);
        else if (op >= 0x3Cu && (special == 0x2Fu || special == 0x30u)) // NOP: execUpper only records the word
            emit("    vu.m_currentUpperInstruction = 0x%08xu;\n", instr);
        else if (op >= 0x3Cu && special == 0x1Fu)
            emit("    J::clipAt(vu, 0x%08xu, c0 + o);\n", instr);
        else if (op >= 0x3Cu && special >= 0x10u && special <= 0x13u)
            emit("    J::itof(vu, 0x%08xu);\n", instr);
        else if (op >= 0x3Cu && special >= 0x14u && special <= 0x17u)
            emit("    J::ftoi(vu, 0x%08xu);\n", instr);
        else
            emit("    J::upperGenericAt(vu, 0x%08xu, c0 + o, acc);\n", instr);
    }

    void emitBlock(const Block &block, const std::vector<Pair> &pairs)
    {
        const uint32_t n = block.pairs;

        // flag liveness: a fast writer's entry is dead when the next writer comes at most at n-4 (so it is ready
        // by the exit) and nothing reads the flags from just after it to 3 pairs after that writer
        std::vector<bool> dead(n, false);
        for (uint32_t i = 0; i < n; ++i)
        {
            if (flagWriter(pairs[i]) != 1 || setsFlags(pairs[i]))
                continue;
            uint32_t j = i + 1;
            while (j < n && flagWriter(pairs[j]) == 0)
                ++j;
            if (j >= n || j + 4u > n)
                continue;
            bool observed = false;
            for (uint32_t m = i + 1; m <= j + 3u && m < n; ++m)
                observed = observed || readsMacOrStatus(pairs[m]);
            dead[i] = !observed;
        }

        // operand sources: last writer pair per lane (-1: from before the block)
        int vfWriter[32][4], viWriter[16], accWriter[4];
        uint8_t vfLat[32][4] = {}, viLat[16] = {};
        for (auto &r : vfWriter)
            for (int &w : r)
                w = -1;
        for (int &w : viWriter)
            w = -1;
        for (int &w : accWriter)
            w = -1;
        std::map<int, std::vector<std::string>> regReady; // every VF write's ready cycle per register
        std::map<std::pair<int, int>, std::string> entryVars; // (reg | kind << 8, lanes) -> local
        std::string entryCode;
        std::map<std::string, std::vector<std::string>> entryBound;
        const auto entryVar = [&](int kind, int reg, int lanes) -> std::string
        {
            const auto key = std::make_pair(reg | (kind << 8), lanes);
            auto found = entryVars.find(key);
            if (found != entryVars.end())
                return found->second;
            char name[32], line[160];
            std::snprintf(name, sizeof(name), "e%zu", entryVars.size());
            if (kind == 0)
                std::snprintf(line, sizeof(line), "    const int64_t %s = J::vfLate(vu, %d, 0x%x, c0);\n", name, reg, lanes);
            else if (kind == 1)
                std::snprintf(line, sizeof(line), "    const int64_t %s = J::rel(vu.m_viReady[%d], c0);\n", name, reg);
            else
                std::snprintf(line, sizeof(line), "    const int64_t %s = J::accLate(vu, 0x%x, c0);\n", name, lanes);
            entryCode += line;
            entryVars.emplace(key, name);
            // the same readiness as an upper bound read straight from the tables (the static schedule's test)
            if (kind == 0)
                entryBound[name] = {"vu.m_vfRegReady[" + std::to_string(reg) + "]"};
            else if (kind == 1)
                entryBound[name] = {"vu.m_viReady[" + std::to_string(reg) + "]"};
            else
                for (uint32_t comp = 0; comp < 4u; ++comp)
                    if (lanes & laneBit(comp))
                        entryBound[name].push_back("vu.m_accReady[" + std::to_string(comp) + "]");
            return name;
        };

        std::string body;
        std::swap(out, body); // the pairs first (the entry locals are collected meanwhile)
        uint64_t bound = 60u;
        // Static schedule: the issue offsets when nothing from before the block delays it. They are the real ones
        // when every entry operand is ready by its first use (e <= threshold), FDIV from before the block (if any)
        // too, and PATH1 is idle (no tick to make): the block then skips its per-pair maxima and ticks.
        std::vector<int64_t> staticOffset(n, 0);
        std::map<std::string, int64_t> entryThreshold;
        int64_t fdivThreshold = INT64_MAX, fdivStatic = -1;
        bool staticOk = true;
        bool afterEbit = false;
        // Only values produced inside this block can be trusted. FMAC writes
        // normalize their selected output lanes, including the generic fallback.
        // Loads, moves and other writes invalidate those lanes conservatively.
        uint8_t normalVf[32] = {}, normalAcc = 0u;
        bool normalI = false;
        for (uint32_t k = 0; k < n; ++k)
        {
            const Pair &d = pairs[k];
            const uint32_t pc = block.pc + k * 8u;
            const Usage &lu = d.lowerUsage;
            const uint8_t dest = DEST(d.upper);
            uint8_t normalInputs = 0u;
            if ((normalVf[FS(d.upper)] & dest) == dest)
                normalInputs |= Vu1Jit::NormalVs;
            if ((normalAcc & dest) == dest)
                normalInputs |= Vu1Jit::NormalAcc;
            if ((d.fastSrc == vu1fast::SrcVt && (normalVf[FT(d.upper)] & dest) == dest) ||
                (d.fastSrc == vu1fast::SrcBc && (normalVf[FT(d.upper)] & laneBit(d.fastBc)) != 0u) ||
                (d.fastSrc == vu1fast::SrcI && normalI))
                normalInputs |= Vu1Jit::NormalSrc;
            emit("    // 0x%04x: lower 0x%08x upper 0x%08x%s\n", pc, d.lower, d.upper, dead[k] ? " (flags dead)" : "");

            // issue offset: max(previous + 1, operand ready offsets, pipeline resources)
            std::vector<std::string> terms;
            terms.push_back(k == 0 ? "0" : "o + 1");
            char term[64];
            for (uint32_t i = 0; i < d.vfReadCount; ++i)
            {
                const uint8_t reg = d.vfReads[i].reg, lanes = d.vfReads[i].lanes;
                uint8_t entryLanes = 0;
                for (uint32_t comp = 0; comp < 4u; ++comp)
                {
                    if ((lanes & laneBit(comp)) == 0u)
                        continue;
                    if (vfWriter[reg][comp] < 0)
                        entryLanes |= laneBit(comp);
                    else
                    {
                        std::snprintf(term, sizeof(term), "o%d + %u", vfWriter[reg][comp], vfLat[reg][comp]);
                        terms.push_back(term);
                    }
                }
                if (entryLanes != 0u)
                    terms.push_back(entryVar(0, reg, entryLanes));
            }
            for (uint32_t bits = d.viReads; bits != 0u; bits &= bits - 1u)
            {
                const int reg = __builtin_ctz(bits);
                if (viWriter[reg] < 0)
                    terms.push_back(entryVar(1, reg, 0));
                else
                {
                    std::snprintf(term, sizeof(term), "o%d + %u", viWriter[reg], viLat[reg]);
                    terms.push_back(term);
                }
            }
            if (d.accReads != 0u)
            {
                uint8_t entryLanes = 0;
                for (uint32_t comp = 0; comp < 4u; ++comp)
                {
                    if ((d.accReads & laneBit(comp)) == 0u)
                        continue;
                    if (accWriter[comp] < 0)
                        entryLanes |= laneBit(comp);
                    else
                    {
                        std::snprintf(term, sizeof(term), "o%d + 1", accWriter[comp]);
                        terms.push_back(term);
                    }
                }
                if (entryLanes != 0u)
                    terms.push_back(entryVar(2, 0, entryLanes));
            }
            const bool fdivWait = lu.pipeline == VU1Interpreter::PipelineFdiv || lu.waitQ;
            const bool xgkick = lu.pipeline == VU1Interpreter::PipelineXgkick;
            emit("    {\n        const int64_t prev = %s;\n", k == 0 ? "0" : "o");
            std::sort(terms.begin() + 1, terms.end());
            terms.erase(std::unique(terms.begin() + 1, terms.end()), terms.end());
            {
                int64_t st = k == 0 ? 0 : staticOffset[k - 1] + 1;
                std::vector<std::string> entries;
                for (size_t t = 1; t < terms.size(); ++t)
                {
                    int writer = 0;
                    unsigned lat = 0;
                    if (std::sscanf(terms[t].c_str(), "o%d + %u", &writer, &lat) == 2)
                        st = std::max<int64_t>(st, staticOffset[writer] + lat);
                    else
                        entries.push_back(terms[t]); // eN: 0 in the static schedule
                }
                if (fdivWait)
                {
                    if (fdivStatic >= 0)
                        st = std::max(st, fdivStatic);
                }
                if (lu.pipeline == VU1Interpreter::PipelineEfu || lu.waitP || xgkick)
                    staticOk = false;
                staticOffset[k] = st;
                for (const std::string &e : entries)
                {
                    auto found = entryThreshold.find(e);
                    entryThreshold[e] = found == entryThreshold.end() ? st : std::min(found->second, st);
                }
                if (fdivWait && fdivStatic < 0)
                    fdivThreshold = std::min(fdivThreshold, st);
                const uint8_t funct2 = static_cast<uint8_t>((d.lower & 3u) | ((d.lower >> 4) & 0x7Cu));
                if (!d.iBit && !d.lowerNop && ((d.lower >> 25) & 0x7Fu) == 0x40u && (d.lower & 0x3Cu) == 0x3Cu &&
                    (funct2 == 0x38u || funct2 == 0x39u || funct2 == 0x3Au))
                    fdivStatic = st + (funct2 == 0x3Au ? 13 : 7);
                emit("        //@F o = %lld;\n", static_cast<long long>(st)); // static / dynamic variants, split below
            }
            if (terms.size() == 1u)
                emit("        o = %s;\n", terms[0].c_str());
            else
            {
                // nested two-operand maxima stay in registers (an initializer list is built in memory)
                emit("        o = %s;\n", terms[0].c_str());
                for (size_t t = 1; t < terms.size(); ++t)
                    emit("        o = std::max<int64_t>(o, %s);\n", terms[t].c_str());
            }
            if (fdivWait)
                emit("        if (vu.m_fdiv.valid)\n            o = std::max(o, J::rel(vu.m_fdiv.readyCycle, c0));\n");
            if (lu.pipeline == VU1Interpreter::PipelineEfu)
                emit("        o = std::max(o, J::rel(vu.m_efuResourceReady, c0));\n");
            if (lu.waitP)
                emit("        o = std::max(o, J::waitPLate(vu, c0));\n");
            emit("        J::ticks(vu, c0 + o, o - prev);\n");
            if (xgkick)
                emit("        J::waitXgkick(vu, c0, o);\n");
            emit("        //@E\n    }\n    const int64_t o%u = o;\n", k);
            bound += xgkick ? 8300u : 60u;

            // execution: one iteration of the run loop
            uint8_t writtenVi = 0u;
            if ((lu.viWrite & 0xFFFEu) != 0u)
                writtenVi = static_cast<uint8_t>(__builtin_ctz(lu.viWrite & 0xFFFEu));
            emit("    {\n");
            if (writtenVi != 0u)
                emit("    const int32_t oldVi = vu.m_state.vi[%u];\n", writtenVi);
            if (d.iBit)
            {
                emitUpper(d, dead[k], normalInputs);
                emit("    J::setI(vu, 0x%08xu);\n", d.lower);
            }
            else if (d.upperVfShadowReg != 0u)
            {
                const uint8_t reg = d.upperVfShadowReg;
                emit("    float oldVf[4], upperVf[4];\n    std::memcpy(oldVf, vu.m_state.vf[%u], 16);\n", reg);
                emitUpper(d, dead[k], normalInputs);
                emit("    std::memcpy(upperVf, vu.m_state.vf[%u], 16);\n    std::memcpy(vu.m_state.vf[%u], oldVf, 16);\n", reg, reg);
                if (!d.lowerNop)
                    emitLower(pc, d.lower, d.upper);
                emit("    std::memcpy(vu.m_state.vf[%u], upperVf, 16);\n", reg);
            }
            else
            {
                emitUpper(d, dead[k], normalInputs);
                if (!d.lowerNop)
                    emitLower(pc, d.lower, d.upper);
            }
            emit("    vu.m_viBranchBackupValid = false;\n");
            if (writtenVi != 0u)
                emit("    vu.m_state.vi[%u] = (int16_t)vu.m_state.vi[%u];\n", writtenVi, writtenVi);
            if (writtenVi != 0u && lu.delaysNextBranchRead)
                emit("    J::recordViForBranch(vu, %u, oldVi);\n", writtenVi);
            if (writesVf0(d))
                emit("    J::resetZero(vu);\n");
            if (vu1LowerIsBranch(d.upper, d.lower))
                emit("    J::branchStep(vu);\n");
            if (afterEbit)
                emit("    c.programEnded = true;\n");
            else if (d.eBit)
                emit("    vu.m_state.ebit = true;\n");
            emit("    }\n");

            const auto &uw = d.upperUsage.vfWrite;
            normalVf[uw.reg] &= static_cast<uint8_t>(~uw.lanes);
            normalAcc &= static_cast<uint8_t>(~d.upperUsage.accWrite);
            if (flagWriter(d) == 1)
            {
                if (d.fastToAcc) normalAcc |= dest;
                else normalVf[FD(d.upper)] |= dest;
            }
            // Clear even suppressed lower writes: underestimating normality
            // costs a check, while trusting an overwritten lane is incorrect.
            normalVf[lu.vfWrite.reg] &= static_cast<uint8_t>(~lu.vfWrite.lanes);
            normalAcc &= static_cast<uint8_t>(~lu.accWrite);
            if (d.iBit) normalI = true;
            if (writesVf0(d)) normalVf[0] = 0xFu;

            // the pair's writes become the sources of later reads (markPairWrites)
            char ready[48];
            const VU1Interpreter::VfAccess lowerWrite = lu.vfWrite;
            if (lowerWrite.reg != 0u && d.suppressedLowerVf != lowerWrite.reg)
            {
                const uint8_t lat = latencyOf(lu, lu.vfLatency);
                for (uint32_t comp = 0; comp < 4u; ++comp)
                    if (lowerWrite.lanes & laneBit(comp))
                    {
                        vfWriter[lowerWrite.reg][comp] = static_cast<int>(k);
                        vfLat[lowerWrite.reg][comp] = lat;
                    }
                std::snprintf(ready, sizeof(ready), "c0 + o%u + %u", k, lat);
                regReady[lowerWrite.reg].push_back(ready);
            }
            const VU1Interpreter::VfAccess upperWrite = d.upperUsage.vfWrite;
            if (upperWrite.reg != 0u)
            {
                const uint8_t lat = latencyOf(d.upperUsage, d.upperUsage.vfLatency);
                for (uint32_t comp = 0; comp < 4u; ++comp)
                    if (upperWrite.lanes & laneBit(comp))
                    {
                        vfWriter[upperWrite.reg][comp] = static_cast<int>(k);
                        vfLat[upperWrite.reg][comp] = lat;
                    }
                std::snprintf(ready, sizeof(ready), "c0 + o%u + %u", k, lat);
                regReady[upperWrite.reg].push_back(ready);
            }
            for (uint32_t bits = lu.viWrite & 0xFFFEu; bits != 0u; bits &= bits - 1u)
            {
                const int reg = __builtin_ctz(bits);
                viWriter[reg] = static_cast<int>(k);
                viLat[reg] = latencyOf(lu, lu.viLatency);
            }
            for (uint32_t comp = 0; comp < 4u; ++comp)
                if (d.upperUsage.accWrite & laneBit(comp))
                    accWriter[comp] = static_cast<int>(k);
            afterEbit = d.eBit;
        }

        // exit: the last pair's tick, the ready tables, pc, cycle
        emit("    J::ticks(vu, c0 + o + 1, 1);\n");
        for (int reg = 1; reg < 32; ++reg)
        {
            for (uint32_t comp = 0; comp < 4u; ++comp)
                if (vfWriter[reg][comp] >= 0)
                    emit("    vu.m_vfReady[%d][%u] = c0 + o%d + %u;\n", reg, comp, vfWriter[reg][comp], vfLat[reg][comp]);
            const auto found = regReady.find(reg);
            if (found != regReady.end())
            {
                // nested two-operand maxima (an initializer list may not be inlined in large functions)
                std::string value = "vu.m_vfRegReady[" + std::to_string(reg) + "]";
                for (const std::string &t : found->second)
                    value = "std::max<uint64_t>(" + value + ", " + t + ")";
                emit("    vu.m_vfRegReady[%d] = %s;\n", reg, value.c_str());
            }
        }
        for (int reg = 1; reg < 16; ++reg)
            if (viWriter[reg] >= 0)
                emit("    vu.m_viReady[%d] = c0 + o%d + %u;\n", reg, viWriter[reg], viLat[reg]);
        for (uint32_t comp = 0; comp < 4u; ++comp)
            if (accWriter[comp] >= 0)
                emit("    vu.m_accReady[%u] = c0 + o%d + 1;\n", comp, accWriter[comp]);
        const uint32_t lastPc = block.pc + (n - 1u) * 8u;
        emit("    vu.m_state.pc = 0x%xu;\n", (lastPc + 8u) >= 0x4000u ? 0u : lastPc + 8u);
        if (n >= 2u && vu1LowerIsBranch(pairs[n - 2u].upper, pairs[n - 2u].lower))
            emit("    J::branchStep(vu);\n");
        emit("    c.pairs += %u;\n    J::leaveR(vu, c0 + o + 1);\n    return true;\n", n);

        std::swap(out, body);
        emit("\n    static bool b_%04x_%016" PRIx64 "(VU1Interpreter &vu, Vu1BlockCtx &c)\n    {\n", block.pc, block.hash);
        emit("    const uint64_t c0 = vu.m_cycle;\n    if (c0 + %" PRIu64 "u > c.budgetEnd || vu.m_stopRequested)\n        return false;\n", bound);
        emit("    J::enterR(vu);\n    uint32_t acc = 0;\n    int64_t o = 0;\n");
        if (staticOk && !g_lowerGeneric)
        {
            std::string condition = "!vu.m_xgkick.active";
            char clause[160];
            for (const auto &[name, threshold] : entryThreshold)
                for (const std::string &bound : entryBound[name])
                {
                    std::snprintf(clause, sizeof(clause), " && %s <= c0 + %lluu", bound.c_str(), static_cast<unsigned long long>(threshold));
                    condition += clause;
                }
            if (fdivThreshold != INT64_MAX)
            {
                std::snprintf(clause, sizeof(clause), " && (!vu.m_fdiv.valid || J::rel(vu.m_fdiv.readyCycle, c0) <= %lld)",
                              static_cast<long long>(fdivThreshold));
                condition += clause;
            }
            // the static variant (constant offsets the compiler folds, no ticks) is a function of its own, so that
            // neither function outgrows the inlining limits
            char name[64];
            std::snprintf(name, sizeof(name), "b_%04x_%016" PRIx64 "_s", block.pc, block.hash);
            g_staticFns += std::string("\n    static bool ") + name + "(VU1Interpreter &vu, Vu1BlockCtx &c, const uint64_t c0)\n    {\n" +
                           "    uint32_t acc = 0;\n    int64_t o = 0;\n" +
                           std::regex_replace(body, std::regex("        //@F (o = -?[0-9]+;)\n[^@]*?        //@E\n"), "        $1\n") +
                           "    }\n";
            out += "    if (" + condition + ")\n        return " + name + "(vu, c, c0);\n";
            ++g_staticBlocks;
        }
        g_lowerGeneric = false;
        out += entryCode;
        out += std::regex_replace(body, std::regex("        //@F o = -?[0-9]+;\n([^@]*?)        //@E\n"), "$1");
        emit("    }\n");
    }
}

int main(int argc, char **argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "usage: vu1recomp out.cpp dump.bin...\n");
        return 1;
    }
    std::map<uint64_t, Block> blocks;
    for (int a = 2; a < argc; ++a)
    {
        FILE *f = std::fopen(argv[a], "rb");
        if (!f)
        {
            std::fprintf(stderr, "cannot open %s\n", argv[a]);
            return 1;
        }
        uint32_t header[2];
        while (std::fread(header, sizeof(header), 1, f) == 1)
        {
            Block block;
            block.pc = header[0];
            block.pairs = header[1];
            block.code.assign(0x4000u, 0u);
            if (block.pc + block.pairs * 8u > 0x4000u ||
                std::fread(block.code.data() + block.pc, 8u, block.pairs, f) != block.pairs)
                break;
            block.hash = vu1BlockHash(block.code.data(), block.pc, block.pairs);
            blocks.emplace(block.hash, std::move(block));
        }
        std::fclose(f);
    }

    VU1Interpreter vu(VU1Interpreter::Unit::VU1);
    emit("// generated by tools/vu1recomp from PS2X_VU1_BLOCK_DUMP recordings: do not edit\n");
    emit("#include \"ps2_vu1_jit.h\"\n\n#pragma GCC diagnostic ignored \"-Wunused-variable\"\n\n");
    emit("struct Vu1JitGenerated\n{\n    using J = Vu1Jit;\n");
    std::vector<const Block *> emitted;
    size_t pairsTotal = 0, skipped = 0;
    for (const auto &[hash, block] : blocks)
    {
        const uint32_t scanned = vu1ScanBlock(block.code.data(), 0x4000u, block.pc);
        std::vector<Pair> pairs;
        bool ok = scanned == block.pairs;
        for (uint32_t i = 0; ok && i < block.pairs; ++i)
        {
            pairs.push_back(vu.decodeInstructionPair(block.code.data(), block.pc + i * 8u));
            if (pairs.back().upperUsage.reserved || pairs.back().lowerUsage.reserved || pairs.back().dBit || pairs.back().tBit)
                ok = false;
        }
        if (!ok)
        {
            ++skipped;
            continue;
        }
        emitBlock(block, pairs);
        emitted.push_back(&block);
        pairsTotal += block.pairs;
    }
    out += g_staticFns;
    emit("};\n\nconst Vu1BlockEntry g_buzzVu1Blocks[] = {\n");
    for (const Block *block : emitted)
        emit("    {0x%04xu, %uu, 0x%016" PRIx64 "ull, &Vu1JitGenerated::b_%04x_%016" PRIx64 "},\n", block->pc, block->pairs,
             block->hash, block->pc, block->hash);
    if (emitted.empty())
        emit("    {0u, 0u, 0ull, nullptr},\n");
    emit("};\nconst size_t g_buzzVu1BlockCount = %zu;\n", emitted.size());

    FILE *f = std::fopen(argv[1], "w");
    if (!f)
        return 1;
    std::fwrite(out.data(), 1, out.size(), f);
    std::fclose(f);
    std::printf("%zu blocks (%zu pairs, %zu with a static schedule) written to %s, %zu skipped\n", emitted.size(), pairsTotal,
                g_staticBlocks, argv[1], skipped);
    return 0;
}
