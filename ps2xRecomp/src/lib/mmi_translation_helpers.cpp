#include "ps2recomp/code_generator.h"
#include "ps2recomp/codegen_helpers.h"
#include "ps2recomp/instructions.h"
#include "ps2recomp/types.h"
#include <fmt/format.h>
#include <sstream>
#include <cmath>

namespace ps2recomp
{
    // buzz-native: EE HI/LO are 128-bit (HI = hi1:hi, LO = lo1:lo). The MMI multiply/divide family works per lane on
    // words 0 and 2 (or on 8 halfwords), not on a single 64-bit accumulator. Emitted as scalar code on word arrays:
    // s_/t_ = rs/rt words, LO_/HI_ = HI/LO words 0..3, d_ = rd words.
    static std::string mmiLaneOp(uint8_t rs, uint8_t rt, uint8_t rd, const std::string &body, bool usesHiLo, bool writesRd)
    {
        std::string c = "{ alignas(16) int32_t s_[4], t_[4], d_[4] = {0, 0, 0, 0}; ";
        c += "_mm_store_si128((__m128i*)s_, GPR_VEC(ctx, " + std::to_string(rs) + ")); ";
        c += "_mm_store_si128((__m128i*)t_, GPR_VEC(ctx, " + std::to_string(rt) + ")); ";
        c += "const int16_t *sh_ = (const int16_t*)s_; const int16_t *th_ = (const int16_t*)t_; (void)sh_; (void)th_; ";
        if (usesHiLo)
        {
            c += "int32_t LO_[4] = {(int32_t)ctx->lo, (int32_t)(ctx->lo >> 32), (int32_t)ctx->lo1, (int32_t)(ctx->lo1 >> 32)}; ";
            c += "int32_t HI_[4] = {(int32_t)ctx->hi, (int32_t)(ctx->hi >> 32), (int32_t)ctx->hi1, (int32_t)(ctx->hi1 >> 32)}; ";
        }
        c += "\n   " + body + "\n   ";
        if (usesHiLo)
        {
            c += "ctx->lo = (uint32_t)LO_[0] | ((uint64_t)(uint32_t)LO_[1] << 32); ";
            c += "ctx->lo1 = (uint32_t)LO_[2] | ((uint64_t)(uint32_t)LO_[3] << 32); ";
            c += "ctx->hi = (uint32_t)HI_[0] | ((uint64_t)(uint32_t)HI_[1] << 32); ";
            c += "ctx->hi1 = (uint32_t)HI_[2] | ((uint64_t)(uint32_t)HI_[3] << 32); ";
        }
        if (writesRd)
            c += "SET_GPR_VEC(ctx, " + std::to_string(rd) + ", _mm_load_si128((const __m128i*)d_)); ";
        c += "}";
        return c;
    }

    // 64-bit lane result p (lanes i = 0, 2) -> LO_/HI_ words sign-extended, rd doubleword = p
    static const char *kMmiStoreLane64 =
        "LO_[i] = (int32_t)p; LO_[i + 1] = LO_[i] >> 31; HI_[i] = (int32_t)(p >> 32); HI_[i + 1] = HI_[i] >> 31; "
        "d_[i] = (int32_t)p; d_[i + 1] = (int32_t)(p >> 32);";


    std::string CodeGenerator::translateMMI0Instruction(const Instruction &inst)
    {
        uint8_t subfunc = inst.sa;
        uint8_t rs = inst.rs;
        uint8_t rt = inst.rt;
        uint8_t rd = inst.rd;
        switch (subfunc)
        {
        case MMI0_PADDW:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PADDW(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PSUBW:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PSUBW(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PCGTW:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PCGTW(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PMAXW:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PMAXW(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PADDH:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PADDH(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PSUBH:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PSUBH(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PCGTH:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PCGTH(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PMAXH:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PMAXH(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PADDB:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PADDB(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PSUBB:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PSUBB(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PCGTB:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PCGTB(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PADDSW:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PADDSW(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PSUBSW:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PSUBSW(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PEXTLW:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PEXTLW(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PPACW:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PPACW(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PADDSH:
            return fmt::format("SET_GPR_VEC(ctx, {}, _mm_adds_epi16(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PSUBSH:
            return fmt::format("SET_GPR_VEC(ctx, {}, _mm_subs_epi16(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PEXTLH:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PEXTLH(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PPACH:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PPACH(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PADDSB:
            return fmt::format("SET_GPR_VEC(ctx, {}, _mm_adds_epi8(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PSUBSB:
            return fmt::format("SET_GPR_VEC(ctx, {}, _mm_subs_epi8(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PEXTLB:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PEXTLB(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PPACB:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PPACB(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI0_PEXT5:
            return translatePEXT5(inst);
        case MMI0_PPAC5:
            return translatePPAC5(inst);
        default:
            return emitUnhandledInstruction(inst, fmt::format("Unhandled MMI0 instruction: function 0x{:X}", subfunc));
        }
    }


    std::string CodeGenerator::translateMMI1Instruction(const Instruction &inst)
    {
        uint8_t subfunc = inst.sa;
        uint8_t rs = inst.rs;
        uint8_t rt = inst.rt;
        uint8_t rd = inst.rd;
        switch (subfunc)
        {
        case MMI1_PABSW:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PABSW(GPR_VEC(ctx, {})));", rd, rs);
        case MMI1_PCEQW:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PCEQW(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI1_PMINW:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PMINW(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI1_PADSBH:
            return translatePADSBH(inst);
        case MMI1_PABSH:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PABSH(GPR_VEC(ctx, {})));", rd, rs);
        case MMI1_PCEQH:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PCEQH(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI1_PMINH:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PMINH(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI1_PCEQB:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PCEQB(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI1_PADDUW:
            return fmt::format(
                "SET_GPR_VEC(ctx, {}, ps2_paddu32(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI1_PSUBUW:
            return fmt::format(
                "SET_GPR_VEC(ctx, {}, ps2_psubu32(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI1_PEXTUW:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PEXTUW(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI1_PADDUH:
            return fmt::format("SET_GPR_VEC(ctx, {}, _mm_add_epi16(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI1_PSUBUH:
            return fmt::format("SET_GPR_VEC(ctx, {}, _mm_sub_epi16(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI1_PEXTUH:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PEXTUH(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI1_PADDUB:
            return fmt::format("SET_GPR_VEC(ctx, {}, _mm_adds_epu8(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI1_PSUBUB:
            return fmt::format("SET_GPR_VEC(ctx, {}, _mm_subs_epu8(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI1_PEXTUB:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PEXTUB(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI1_QFSRV:
            return translateQFSRV(inst);
        default:
            return emitUnhandledInstruction(inst, fmt::format("Unhandled MMI1 instruction: function 0x{:X}", subfunc));
        }
    }


    std::string CodeGenerator::translateMMI2Instruction(const Instruction &inst)
    {
        uint8_t subfunc = inst.sa;
        uint8_t rs = inst.rs;
        uint8_t rt = inst.rt;
        uint8_t rd = inst.rd;
        switch (subfunc)
        {
        case MMI2_PMADDW:
            return translatePMADDW(inst);
        case MMI2_PSLLVW:
            return mmiLaneOp(rs, rt, rd, "for (int i = 0; i < 4; i += 2) { d_[i] = (int32_t)((uint32_t)t_[i] << (s_[i] & 31)); d_[i + 1] = d_[i] >> 31; }", false, true);
        case MMI2_PSRLVW:
            return mmiLaneOp(rs, rt, rd, "for (int i = 0; i < 4; i += 2) { d_[i] = (int32_t)((uint32_t)t_[i] >> (s_[i] & 31)); d_[i + 1] = d_[i] >> 31; }", false, true);
        case MMI2_PMSUBW:
            return translatePMSUBW(inst);
        case MMI2_PMFHI:
            return fmt::format("SET_GPR_VEC(ctx, {}, _mm_set_epi64x((long long)ctx->hi1, (long long)ctx->hi));", rd);
        case MMI2_PMFLO:
            return fmt::format("SET_GPR_VEC(ctx, {}, _mm_set_epi64x((long long)ctx->lo1, (long long)ctx->lo));", rd);
        case MMI2_PINTH:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PINTH(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI2_PMULTW:
            return translatePMULTW(inst);
        case MMI2_PDIVW:
            return translatePDIVW(inst);
        case MMI2_PCPYLD:
            return translatePCPYLD(inst);
        case MMI2_PAND:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PAND(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI2_PXOR:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PXOR(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI2_PMADDH:
            return translatePMADDH(inst);
        case MMI2_PHMADH:
            return translatePHMADH(inst);
        case MMI2_PMSUBH:
            return translatePMSUBH(inst);
        case MMI2_PHMSBH:
            return translatePHMSBH(inst);
        case MMI2_PEXEH:
            return translatePEXEH(inst);
        case MMI2_PREVH:
            return translatePREVH(inst);
        case MMI2_PMULTH:
            return translatePMULTH(inst);
        case MMI2_PDIVBW:
            return translatePDIVBW(inst);
        case MMI2_PEXEW:
            return translatePEXEW(inst);
        case MMI2_PROT3W:
            return translatePROT3W(inst);
        default:
            return emitUnhandledInstruction(inst, fmt::format("Unhandled MMI2 instruction: function 0x{:X}", subfunc));
        }
    }


    std::string CodeGenerator::translateMMI3Instruction(const Instruction &inst)
    {
        uint8_t subfunc = inst.sa;
        uint8_t rs = inst.rs;
        uint8_t rt = inst.rt;
        uint8_t rd = inst.rd;
        switch (subfunc)
        {
        case MMI3_PMADDUW:
            return translatePMADDUW(inst);
        case MMI3_PSRAVW:
            return mmiLaneOp(rs, rt, rd, "for (int i = 0; i < 4; i += 2) { d_[i] = t_[i] >> (s_[i] & 31); d_[i + 1] = d_[i] >> 31; }", false, true);
        case MMI3_PMTHI:
            return translatePMTHI(inst);
        case MMI3_PMTLO:
            return translatePMTLO(inst);
        case MMI3_PINTEH:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PINTEH(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI3_PMULTUW:
            return translatePMULTUW(inst);
        case MMI3_PDIVUW:
            return translatePDIVUW(inst);
        case MMI3_PCPYUD:
            return translatePCPYUD(inst);
        case MMI3_POR:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_POR(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI3_PNOR:
            return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PNOR(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));", rd, rs, rt);
        case MMI3_PEXCH:
            return translatePEXCH(inst);
        case MMI3_PCPYH:
            return translatePCPYH(inst);
        case MMI3_PEXCW:
            return translatePEXCW(inst);
        default:
            return emitUnhandledInstruction(inst, fmt::format("Unhandled MMI3 instruction: function 0x{:X}", subfunc));
        }
    }


    std::string CodeGenerator::translatePMFHLInstruction(const Instruction &inst)
    {
        uint8_t subfunc = inst.sa;
        switch (subfunc)
        {
        case PMFHL_LW:
            return mmiLaneOp(0, 0, inst.rd, "d_[0] = LO_[0]; d_[1] = HI_[0]; d_[2] = LO_[2]; d_[3] = HI_[2];", true, true);
        case PMFHL_UW:
            return mmiLaneOp(0, 0, inst.rd, "d_[0] = LO_[1]; d_[1] = HI_[1]; d_[2] = LO_[3]; d_[3] = HI_[3];", true, true);
        case PMFHL_SLW:
            return mmiLaneOp(0, 0, inst.rd,
                             "for (int i = 0; i < 4; i += 2) { int64_t v = (int64_t)(((uint64_t)(uint32_t)HI_[i] << 32) | (uint32_t)LO_[i]); "
                             "int32_t w = v > INT32_MAX ? INT32_MAX : (v < INT32_MIN ? INT32_MIN : (int32_t)v); d_[i] = w; d_[i + 1] = w >> 31; }",
                             true, true);
        case PMFHL_LH:
            return mmiLaneOp(0, 0, inst.rd,
                             "int16_t *dh_ = (int16_t*)d_; const int16_t *lh_ = (const int16_t*)LO_, *hh_ = (const int16_t*)HI_; "
                             "dh_[0] = lh_[0]; dh_[1] = lh_[2]; dh_[2] = hh_[0]; dh_[3] = hh_[2]; "
                             "dh_[4] = lh_[4]; dh_[5] = lh_[6]; dh_[6] = hh_[4]; dh_[7] = hh_[6];",
                             true, true);
        case PMFHL_SH:
            return mmiLaneOp(0, 0, inst.rd,
                             "int16_t *dh_ = (int16_t*)d_; const int32_t src_[8] = {LO_[0], LO_[1], HI_[0], HI_[1], LO_[2], LO_[3], HI_[2], HI_[3]}; "
                             "for (int k = 0; k < 8; ++k) dh_[k] = (int16_t)(src_[k] > 32767 ? 32767 : (src_[k] < -32768 ? -32768 : src_[k]));",
                             true, true);
        default:
            return emitUnhandledInstruction(inst, fmt::format("Unhandled PMFHL instruction: function 0x{:X}", subfunc));
        }
    }


    std::string CodeGenerator::translatePMTHLInstruction(const Instruction &inst)
    {
        uint8_t subfunc = inst.sa;
        switch (subfunc)
        {
        case PMFHL_LW:
            return mmiLaneOp(inst.rs, 0, 0, "LO_[0] = s_[0]; HI_[0] = s_[1]; LO_[2] = s_[2]; HI_[2] = s_[3];", true, false);
        default:
            return emitUnhandledInstruction(inst, fmt::format("Unhandled PMTHL instruction: function 0x{:X}", subfunc));
        }
    }


    std::string CodeGenerator::translatePEXT5(const Instruction &inst)
    {
        return fmt::format(
            "{{ __m128i rt = GPR_VEC(ctx, {}); \n"
            "   __m128i m1 = _mm_set1_epi32(0x0000001F); \n"
            "   __m128i m2 = _mm_set1_epi32(0x000003E0); \n"
            "   __m128i m3 = _mm_set1_epi32(0x00007C00); \n"
            "   __m128i m4 = _mm_set1_epi32(0x00008000); \n"
            "   __m128i a1 = _mm_slli_epi32(_mm_and_si128(rt, m1), 3); \n"
            "   __m128i a2 = _mm_slli_epi32(_mm_and_si128(rt, m2), 6); \n"
            "   __m128i a3 = _mm_slli_epi32(_mm_and_si128(rt, m3), 9); \n"
            "   __m128i a4 = _mm_slli_epi32(_mm_and_si128(rt, m4), 16); \n"
            "   SET_GPR_VEC(ctx, {}, _mm_or_si128(_mm_or_si128(a1, a2), _mm_or_si128(a3, a4))); }}",
            inst.rt, inst.rd);
    }


    std::string CodeGenerator::translatePPAC5(const Instruction &inst)
    {
        return fmt::format(
            "{{ __m128i rt = GPR_VEC(ctx, {}); \n"
            "   __m128i m1 = _mm_set1_epi32(0x0000001F); \n"
            "   __m128i m2 = _mm_set1_epi32(0x000003E0); \n"
            "   __m128i m3 = _mm_set1_epi32(0x00007C00); \n"
            "   __m128i m4 = _mm_set1_epi32(0x00008000); \n"
            "   __m128i a1 = _mm_and_si128(_mm_srli_epi32(rt, 3), m1); \n"
            "   __m128i a2 = _mm_and_si128(_mm_srli_epi32(rt, 6), m2); \n"
            "   __m128i a3 = _mm_and_si128(_mm_srli_epi32(rt, 9), m3); \n"
            "   __m128i a4 = _mm_and_si128(_mm_srli_epi32(rt, 16), m4); \n"
            "   SET_GPR_VEC(ctx, {}, _mm_or_si128(_mm_or_si128(a1, a2), _mm_or_si128(a3, a4))); }}",
            inst.rt, inst.rd);
    }


    std::string CodeGenerator::translatePADSBH(const Instruction &inst)
    {
        return fmt::format(
            "{{ __m128i rs = GPR_VEC(ctx, {}); __m128i rt = GPR_VEC(ctx, {}); \n"
            "   __m128i sub = _mm_sub_epi16(rs, rt); \n"
            "   __m128i add = _mm_add_epi16(rs, rt); \n"
            "   SET_GPR_VEC(ctx, {}, _mm_unpacklo_epi64(sub, _mm_unpackhi_epi64(add, add))); }}",
            inst.rs, inst.rt, inst.rd);
    }


    std::string CodeGenerator::translatePMADDW(const Instruction &inst)
    {
        return mmiLaneOp(inst.rs, inst.rt, inst.rd, std::string("for (int i = 0; i < 4; i += 2) { int64_t p = (int64_t)(((uint64_t)(uint32_t)HI_[i] << 32) | (uint32_t)LO_[i]) + (int64_t)s_[i] * (int64_t)t_[i]; ") + kMmiStoreLane64 + " }", true, true);
    }


    std::string CodeGenerator::translatePMSUBW(const Instruction &inst)
    {
        return mmiLaneOp(inst.rs, inst.rt, inst.rd, std::string("for (int i = 0; i < 4; i += 2) { int64_t p = (int64_t)(((uint64_t)(uint32_t)HI_[i] << 32) | (uint32_t)LO_[i]) - (int64_t)s_[i] * (int64_t)t_[i]; ") + kMmiStoreLane64 + " }", true, true);
    }


    std::string CodeGenerator::translatePMULTW(const Instruction &inst)
    {
        return mmiLaneOp(inst.rs, inst.rt, inst.rd, std::string("for (int i = 0; i < 4; i += 2) { int64_t p = (int64_t)s_[i] * (int64_t)t_[i]; ") + kMmiStoreLane64 + " }", true, true);
    }


    std::string CodeGenerator::translatePMADDUW(const Instruction &inst)
    {
        return mmiLaneOp(inst.rs, inst.rt, inst.rd, std::string("for (int i = 0; i < 4; i += 2) { uint64_t p = (((uint64_t)(uint32_t)HI_[i] << 32) | (uint32_t)LO_[i]) + (uint64_t)(uint32_t)s_[i] * (uint32_t)t_[i]; ") + kMmiStoreLane64 + " }", true, true);
    }


    std::string CodeGenerator::translatePDIVW(const Instruction &inst)
    {
        return mmiLaneOp(inst.rs, inst.rt, inst.rd,
                         "for (int i = 0; i < 4; i += 2) { int32_t a = s_[i], b = t_[i]; "
                         "if (b == 0) { LO_[i] = a < 0 ? 1 : -1; HI_[i] = a; } "
                         "else if (b == -1 && a == INT32_MIN) { LO_[i] = INT32_MIN; HI_[i] = 0; } "
                         "else { LO_[i] = a / b; HI_[i] = a % b; } "
                         "LO_[i + 1] = LO_[i] >> 31; HI_[i + 1] = HI_[i] >> 31; }",
                         true, false);
    }


    std::string CodeGenerator::translatePCPYLD(const Instruction &inst)
    {
        // PCPYLD uses rs as the upper source and rt as the lower source.
        return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PCPYLD(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));",
                           inst.rd, inst.rs, inst.rt);
    }


    std::string CodeGenerator::translatePMADDH(const Instruction &inst)
    {
        return mmiLaneOp(inst.rs, inst.rt, inst.rd, "int32_t p_[8]; for (int k = 0; k < 8; ++k) p_[k] = (int32_t)sh_[k] * (int32_t)th_[k]; LO_[0] += p_[0]; LO_[1] += p_[1]; HI_[0] += p_[2]; HI_[1] += p_[3]; LO_[2] += p_[4]; LO_[3] += p_[5]; HI_[2] += p_[6]; HI_[3] += p_[7]; d_[0] = LO_[0]; d_[1] = HI_[0]; d_[2] = LO_[2]; d_[3] = HI_[2];", true, true);
    }


    std::string CodeGenerator::translatePHMADH(const Instruction &inst)
    {
        return mmiLaneOp(inst.rs, inst.rt, inst.rd, "int32_t p_[8]; for (int k = 0; k < 8; ++k) p_[k] = (int32_t)sh_[k] * (int32_t)th_[k]; LO_[0] = p_[1] + p_[0]; HI_[0] = p_[3] + p_[2]; LO_[2] = p_[5] + p_[4]; HI_[2] = p_[7] + p_[6]; d_[0] = LO_[0]; d_[1] = HI_[0]; d_[2] = LO_[2]; d_[3] = HI_[2];", true, true);
    }


    std::string CodeGenerator::translatePMSUBH(const Instruction &inst)
    {
        return mmiLaneOp(inst.rs, inst.rt, inst.rd, "int32_t p_[8]; for (int k = 0; k < 8; ++k) p_[k] = (int32_t)sh_[k] * (int32_t)th_[k]; LO_[0] -= p_[0]; LO_[1] -= p_[1]; HI_[0] -= p_[2]; HI_[1] -= p_[3]; LO_[2] -= p_[4]; LO_[3] -= p_[5]; HI_[2] -= p_[6]; HI_[3] -= p_[7]; d_[0] = LO_[0]; d_[1] = HI_[0]; d_[2] = LO_[2]; d_[3] = HI_[2];", true, true);
    }


    std::string CodeGenerator::translatePHMSBH(const Instruction &inst)
    {
        return mmiLaneOp(inst.rs, inst.rt, inst.rd, "int32_t p_[8]; for (int k = 0; k < 8; ++k) p_[k] = (int32_t)sh_[k] * (int32_t)th_[k]; LO_[0] = p_[1] - p_[0]; HI_[0] = p_[3] - p_[2]; LO_[2] = p_[5] - p_[4]; HI_[2] = p_[7] - p_[6]; d_[0] = LO_[0]; d_[1] = HI_[0]; d_[2] = LO_[2]; d_[3] = HI_[2];", true, true);
    }


    std::string CodeGenerator::translatePEXEH(const Instruction &inst)
    {
        // Exchange even halfwords: in each doubleword, halfwords 0 <-> 2 (1 and 3 unchanged)
        return fmt::format("SET_GPR_VEC(ctx, {}, _mm_shufflelo_epi16(_mm_shufflehi_epi16(GPR_VEC(ctx, {}), _MM_SHUFFLE(3,0,1,2)), _MM_SHUFFLE(3,0,1,2)));",
                           inst.rd, inst.rt);
    }


    std::string CodeGenerator::translatePREVH(const Instruction &inst)
    {
        // Reverses the order of the 4 halfwords within each doubleword
        return fmt::format("{{ __m128i mask = _mm_setr_epi8(6,7, 4,5, 2,3, 0,1, 14,15, 12,13, 10,11, 8,9); "
                           "SET_GPR_VEC(ctx, {}, PS2_SHUFFLE_EPI8(GPR_VEC(ctx, {}), mask)); }}",
                           inst.rd, inst.rt);
    }


    std::string CodeGenerator::translatePMULTH(const Instruction &inst)
    {
        return mmiLaneOp(inst.rs, inst.rt, inst.rd, "int32_t p_[8]; for (int k = 0; k < 8; ++k) p_[k] = (int32_t)sh_[k] * (int32_t)th_[k]; LO_[0] = p_[0]; LO_[1] = p_[1]; HI_[0] = p_[2]; HI_[1] = p_[3]; LO_[2] = p_[4]; LO_[3] = p_[5]; HI_[2] = p_[6]; HI_[3] = p_[7]; d_[0] = p_[0]; d_[1] = p_[2]; d_[2] = p_[4]; d_[3] = p_[6];", true, true);
    }


    std::string CodeGenerator::translatePDIVBW(const Instruction &inst)
    {
        return mmiLaneOp(inst.rs, inst.rt, inst.rd,
                         "const int32_t b = th_[0]; for (int i = 0; i < 4; ++i) { const int32_t a = s_[i]; "
                         "if (b == 0) { LO_[i] = a < 0 ? 1 : -1; HI_[i] = a; } "
                         "else if (b == -1 && a == INT32_MIN) { LO_[i] = INT32_MIN; HI_[i] = 0; } "
                         "else { LO_[i] = a / b; HI_[i] = (int16_t)(a % b); } }",
                         true, false);
    }


    std::string CodeGenerator::translatePEXEW(const Instruction &inst)
    {
        return fmt::format("SET_GPR_VEC(ctx, {}, PS2_PEXEW(GPR_VEC(ctx, {})));",
                           inst.rd, inst.rt);
    }


    std::string CodeGenerator::translatePROT3W(const Instruction &inst)
    {
        // Rotate the 3 low words: rd = {w3, w0, w2, w1} (word 3 unchanged)
        return fmt::format("SET_GPR_VEC(ctx, {}, _mm_shuffle_epi32(GPR_VEC(ctx, {}), _MM_SHUFFLE(3,0,2,1)));",
                           inst.rd, inst.rt);
    }


    std::string CodeGenerator::translatePMULTUW(const Instruction &inst)
    {
        return mmiLaneOp(inst.rs, inst.rt, inst.rd, std::string("for (int i = 0; i < 4; i += 2) { uint64_t p = (uint64_t)(uint32_t)s_[i] * (uint32_t)t_[i]; ") + kMmiStoreLane64 + " }", true, true);
    }


    std::string CodeGenerator::translatePDIVUW(const Instruction &inst)
    {
        return mmiLaneOp(inst.rs, inst.rt, inst.rd,
                         "for (int i = 0; i < 4; i += 2) { uint32_t a = (uint32_t)s_[i], b = (uint32_t)t_[i]; "
                         "if (b == 0) { LO_[i] = -1; HI_[i] = (int32_t)a; } else { LO_[i] = (int32_t)(a / b); HI_[i] = (int32_t)(a % b); } "
                         "LO_[i + 1] = LO_[i] >> 31; HI_[i + 1] = HI_[i] >> 31; }",
                         true, false);
    }


    std::string CodeGenerator::translatePCPYUD(const Instruction &inst)
    {
        // Copies upper 64 of rs to lower 64 of rd, upper 64 of rt to upper 64 of rd
        return fmt::format("SET_GPR_VEC(ctx, {}, _mm_unpackhi_epi64(GPR_VEC(ctx, {}), GPR_VEC(ctx, {})));",
                           inst.rd, inst.rs, inst.rt); // Order matters
    }


    std::string CodeGenerator::translatePEXCH(const Instruction &inst)
    {
        // Exchange center halfwords: in each doubleword, halfwords 1 <-> 2 (0 and 3 unchanged)
        return fmt::format("SET_GPR_VEC(ctx, {}, _mm_shufflelo_epi16(_mm_shufflehi_epi16(GPR_VEC(ctx, {}), _MM_SHUFFLE(3,1,2,0)), _MM_SHUFFLE(3,1,2,0)));",
                           inst.rd, inst.rt);
    }


    std::string CodeGenerator::translatePCPYH(const Instruction &inst)
    {
        // Parallel Copy Halfword (Broadcast lower 16 bits of each 64-bit half)
        return fmt::format("{{ __m128i src = GPR_VEC(ctx, {}); uint16_t l = _mm_extract_epi16(src, 0); uint16_t h = _mm_extract_epi16(src, 4); \n"
                           "   SET_GPR_VEC(ctx, {}, _mm_set_epi16(h,h,h,h, l,l,l,l)); }}",
                           inst.rt, inst.rd);
    }


    std::string CodeGenerator::translatePEXCW(const Instruction &inst)
    {
        // Parallel Exchange Center Word: words 1 <-> 2 (0 and 3 unchanged)
        return fmt::format("SET_GPR_VEC(ctx, {}, _mm_shuffle_epi32(GPR_VEC(ctx, {}), _MM_SHUFFLE(3,1,2,0)));",
                           inst.rd, inst.rt);
    }


    std::string CodeGenerator::translatePMTHI(const Instruction &inst)
    {
        return fmt::format("{{ __m128i v_ = GPR_VEC(ctx, {}); ctx->hi = (uint64_t)_mm_cvtsi128_si64(v_); ctx->hi1 = (uint64_t)_mm_extract_epi64(v_, 1); }}", inst.rs);
    }


    std::string CodeGenerator::translatePMTLO(const Instruction &inst)
    {
        return fmt::format("{{ __m128i v_ = GPR_VEC(ctx, {}); ctx->lo = (uint64_t)_mm_cvtsi128_si64(v_); ctx->lo1 = (uint64_t)_mm_extract_epi64(v_, 1); }}", inst.rs);
    }


    std::string CodeGenerator::translateQFSRV(const Instruction &inst)
    {
        uint8_t rd = inst.rd;
        uint8_t rs = inst.rs;
        uint8_t rt = inst.rt;
        // QFSRV semantics are centralized in runtime macro helpers.
        return fmt::format("SET_GPR_VEC(ctx, {}, PS2_QFSRV(GPR_VEC(ctx, {}), GPR_VEC(ctx, {}), ctx->sa & 0x7F));",
                           rd, rs, rt);
    }

}
