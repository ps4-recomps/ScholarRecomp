#include "lifter.h"

#include <cstdio>
#include <cstring>

namespace ds2recomp {

namespace {

constexpr int kCtxYmmHiOff = 0x180;
constexpr int kCtxMxcsrOff = 0x2A8;
constexpr int kCtxPfOff    = 0x2B0;

// Must match enum in recomp/runtime/aot_runtime.c!
enum X87Op : uint32_t {
    X87_FLD_F32 = 1, X87_FLD_F64, X87_FLD_F80, X87_FLD_ST,
    X87_FLDZ, X87_FLD1, X87_FLDPI,
    X87_FILD_I16, X87_FILD_I32, X87_FILD_I64,
    X87_FST_F32, X87_FST_F64, X87_FST_ST,
    X87_FSTP_F32, X87_FSTP_F64, X87_FSTP_F80, X87_FSTP_ST,
    X87_FISTTP_I16, X87_FISTTP_I32, X87_FISTTP_I64,
    X87_FISTP_I16, X87_FISTP_I32, X87_FISTP_I64,
    X87_FXCH, X87_FCHS, X87_FABS, X87_FSQRT, X87_FRNDINT,
    X87_FSIN, X87_FCOS, X87_FSINCOS, X87_FSCALE, X87_FPREM1, X87_FPREM, X87_FXTRACT,
    X87_FADD, X87_FADDP, X87_FSUB, X87_FSUBP, X87_FSUBR, X87_FSUBRP,
    X87_FMUL, X87_FMULP, X87_FDIV, X87_FDIVP, X87_FDIVR, X87_FDIVRP,
    X87_FUCOMI, X87_FUCOMIP,
    X87_FCMOVNE, X87_FCMOVNBE, X87_FCMOVBE, X87_FCMOVNB, X87_FCMOVNU, X87_FCMOVU,
    X87_FNSTCW, X87_FLDCW, X87_FNSTSW_AX, X87_FNSTSW_MEM, X87_FNCLEX, X87_FNINIT,
};

bool is_vex_insn(const ZydisDecodedInstruction& insn) {
    return insn.encoding == ZYDIS_INSTRUCTION_ENCODING_VEX ||
           insn.encoding == ZYDIS_INSTRUCTION_ENCODING_EVEX;
}

void clear_ymm_hi(FuncLiftState& st, int xmm_idx) {
    if (!st.uses_ymm256 || xmm_idx < 0) return;
    int off = kCtxYmmHiOff + xmm_idx * 16;
    st.em.fmt("str xzr, [x28, #0x%x]", off);
    st.em.fmt("str xzr, [x28, #0x%x]", off + 8);
}

// Load 128-bit lane (`hi_lane=0` -> low 128b, `hi_lane=1` -> high 128b) from XMM/YMM reg or memory into `v<dst_v>`.
bool load_vec128(FuncLiftState& st, int dst_v, const ZydisDecodedInstruction& insn,
                 const ZydisDecodedOperand& op, uint64_t va, int hi_lane = 0) {
    auto& em = st.em;
    if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
        int r = em.xmm_index(op.reg.value);
        if (r < 0) return false;
        if (hi_lane == 0) {
            if (dst_v != r) em.fmt("mov v%d.16b, v%d.16b", dst_v, r);
        } else {
            em.fmt("ldr q%d, [x28, #0x%x]", dst_v, kCtxYmmHiOff + r * 16);
        }
        return true;
    }
    if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
        if (!em.compute_ea("x24", insn, op, va)) return false;
        if (hi_lane == 0) em.fmt("ldr q%d, [x24]", dst_v);
        else em.fmt("ldr q%d, [x24, #16]", dst_v);
        return true;
    }
    return false;
}

void store_vec128(FuncLiftState& st, int dst_r, int src_v, int hi_lane, bool vex_zero_hi) {
    auto& em = st.em;
    if (hi_lane == 0) {
        if (dst_r != src_v) em.fmt("mov v%d.16b, v%d.16b", dst_r, src_v);
        if (vex_zero_hi) clear_ymm_hi(st, dst_r);
    } else {
        em.fmt("str q%d, [x28, #0x%x]", src_v, kCtxYmmHiOff + dst_r * 16);
    }
}

// Load scalar 32-bit float (`s<dst_v>`) or 64-bit double (`d<dst_v>`) from XMM or memory
bool load_scalar_fp(FuncLiftState& st, int dst_v, const ZydisDecodedInstruction& insn,
                    const ZydisDecodedOperand& op, uint64_t va, bool is_double) {
    auto& em = st.em;
    if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
        int r = em.xmm_index(op.reg.value);
        if (r < 0) return false;
        if (dst_v != r) em.fmt("fmov %c%d, %c%d", is_double ? 'd' : 's', dst_v, is_double ? 'd' : 's', r);
        return true;
    }
    if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
        if (!em.compute_ea("x24", insn, op, va)) return false;
        em.fmt("ldr %c%d, [x24]", is_double ? 'd' : 's', dst_v);
        return true;
    }
    return false;
}

// Helper for 2-op (legacy SSE) vs 3-op (VEX) binary vector/scalar ops:
// Returns dst_r, src1_op, src2_op.
void split_binop_ops(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops,
                     int& dst_r, const ZydisDecodedOperand*& src1, const ZydisDecodedOperand*& src2) {
    dst_r = Arm64Emitter::xmm_index(ops[0].reg.value);
    if (insn.operand_count_visible >= 3 && ops[2].type != ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        src1 = &ops[1];
        src2 = &ops[2];
    } else {
        src1 = &ops[0];
        src2 = &ops[1];
    }
}

// Emit x86 AVX/SSE comparison predicate (0..31) on 4xf32 (is_double=false) or 2xf64 (is_double=true):
// Inputs: v<va_reg>, v<vb_reg>. Output mask (all-1s or all-0s per lane) into v<vd_reg>. Uses v20, v21 as scratch.
void emit_fp_cmp_mask(Arm64Emitter& em, int vd, int va_reg, int vb_reg, bool is_double, uint8_t imm8) {
    const char* arr = is_double ? "2d" : "4s";
    uint8_t pred = imm8 & 0x1fu;
    // Map AVX 32 predicates onto {EQ, LT, LE, UNORD, NEQ, NLT, NLE, ORD} (base pred & 7, plus AVX extensions)
    // Exact AVX predicate table:
    //   0,16: EQ_O   | 8,24: EQ_U    | 1,17: LT_O  | 9,25: NGE_U (LT|UNORD)
    //   2,18: LE_O   | 10,26: NGT_U  | 3,19: UNORD | 11,27: FALSE
    //   4,20: NEQ_U  | 12,28: NEQ_O  | 5,21: NLT_U | 13,29: GE_O
    //   6,22: NLE_U  | 14,30: GT_O   | 7,23: ORD   | 15,31: TRUE
    uint8_t p = pred & 0x0fu;
    switch (p) {
    case 0: // EQ_O: a == b
        em.fmt("fcmeq v%d.%s, v%d.%s, v%d.%s", vd, arr, va_reg, arr, vb_reg, arr);
        break;
    case 1: // LT_O: a < b
        em.fmt("fcmgt v%d.%s, v%d.%s, v%d.%s", vd, arr, vb_reg, arr, va_reg, arr);
        break;
    case 2: // LE_O: a <= b
        em.fmt("fcmge v%d.%s, v%d.%s, v%d.%s", vd, arr, vb_reg, arr, va_reg, arr);
        break;
    case 3: // UNORD: !(a==a) | !(b==b)
        em.fmt("fcmeq v20.%s, v%d.%s, v%d.%s", arr, va_reg, arr, va_reg, arr);
        em.fmt("fcmeq v21.%s, v%d.%s, v%d.%s", arr, vb_reg, arr, vb_reg, arr);
        em.line("and v20.16b, v20.16b, v21.16b");
        em.fmt("mvn v%d.16b, v20.16b", vd);
        break;
    case 4: // NEQ_U: !(a == b)
        em.fmt("fcmeq v20.%s, v%d.%s, v%d.%s", arr, va_reg, arr, vb_reg, arr);
        em.fmt("mvn v%d.16b, v20.16b", vd);
        break;
    case 5: // NLT_U: !(a < b)
        em.fmt("fcmgt v20.%s, v%d.%s, v%d.%s", arr, vb_reg, arr, va_reg, arr);
        em.fmt("mvn v%d.16b, v20.16b", vd);
        break;
    case 6: // NLE_U: !(a <= b)
        em.fmt("fcmge v20.%s, v%d.%s, v%d.%s", arr, vb_reg, arr, va_reg, arr);
        em.fmt("mvn v%d.16b, v20.16b", vd);
        break;
    case 7: // ORD: (a==a) & (b==b)
        em.fmt("fcmeq v20.%s, v%d.%s, v%d.%s", arr, va_reg, arr, va_reg, arr);
        em.fmt("fcmeq v21.%s, v%d.%s, v%d.%s", arr, vb_reg, arr, vb_reg, arr);
        em.fmt("and v%d.16b, v20.16b, v21.16b", vd);
        break;
    case 8: // EQ_U: (a == b) | UNORD
        em.fmt("fcmeq v20.%s, v%d.%s, v%d.%s", arr, va_reg, arr, vb_reg, arr);
        em.fmt("fcmeq v21.%s, v%d.%s, v%d.%s", arr, va_reg, arr, va_reg, arr);
        em.fmt("fcmeq v22.%s, v%d.%s, v%d.%s", arr, vb_reg, arr, vb_reg, arr);
        em.line("and v21.16b, v21.16b, v22.16b");
        em.line("mvn v21.16b, v21.16b");
        em.fmt("orr v%d.16b, v20.16b, v21.16b", vd);
        break;
    case 9: // NGE_U: !(a >= b)
        em.fmt("fcmge v20.%s, v%d.%s, v%d.%s", arr, va_reg, arr, vb_reg, arr);
        em.fmt("mvn v%d.16b, v20.16b", vd);
        break;
    case 10: // NGT_U: !(a > b)
        em.fmt("fcmgt v20.%s, v%d.%s, v%d.%s", arr, va_reg, arr, vb_reg, arr);
        em.fmt("mvn v%d.16b, v20.16b", vd);
        break;
    case 11: // FALSE
        em.fmt("eor v%d.16b, v%d.16b, v%d.16b", vd, vd, vd);
        break;
    case 12: // NEQ_O: (a < b) | (a > b)
        em.fmt("fcmgt v20.%s, v%d.%s, v%d.%s", arr, va_reg, arr, vb_reg, arr);
        em.fmt("fcmgt v21.%s, v%d.%s, v%d.%s", arr, vb_reg, arr, va_reg, arr);
        em.fmt("orr v%d.16b, v20.16b, v21.16b", vd);
        break;
    case 13: // GE_O: a >= b
        em.fmt("fcmge v%d.%s, v%d.%s, v%d.%s", vd, arr, va_reg, arr, vb_reg, arr);
        break;
    case 14: // GT_O: a > b
        em.fmt("fcmgt v%d.%s, v%d.%s, v%d.%s", vd, arr, va_reg, arr, vb_reg, arr);
        break;
    case 15: // TRUE
        em.fmt("movi v%d.16b, #0xff", vd);
        break;
    }
}

// Emit x86 VEX/SSE rounding mode into ARM64 frint*
const char* frint_mnemonic(uint8_t imm8) {
    // Bit 2: if 0 use imm8[1:0] (0=nearest even, 1=floor/-inf, 2=ceil/+inf, 3=trunc)
    switch (imm8 & 3u) {
    case 0: return "frintn";
    case 1: return "frintm";
    case 2: return "frintp";
    case 3: return "frintz";
    default: return "frintn";
    }
}

int x87_reg_idx(ZydisRegister r) {
    if (r >= ZYDIS_REGISTER_ST0 && r <= ZYDIS_REGISTER_ST7) return r - ZYDIS_REGISTER_ST0;
    return 0;
}

bool emit_x87_call(FuncLiftState& st, X87Op op, int dst_idx, int src_idx,
                   const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* mem_op, uint64_t va) {
    auto& em = st.em;
    uint64_t encoded = (uint64_t(op) << 16) | (uint64_t(dst_idx & 0xff) << 8) | uint64_t(src_idx & 0xff);
    em.mov_imm64("x24", encoded);
    if (mem_op && mem_op->type == ZYDIS_OPERAND_TYPE_MEMORY) {
        if (!em.compute_ea("x25", insn, *mem_op, va, "x19")) return false;
    } else {
        em.line("mov x25, xzr");
    }
    st.emit_helper_call("ds2_helper_x87");
    if (op == X87_FUCOMI || op == X87_FUCOMIP) {
        st.cf_mode = CfMode::SubBorrow;
    }
    return true;
}

bool lift_x87_insn(FuncLiftState& st, const ZydisDecodedInstruction& insn,
                   const ZydisDecodedOperand* ops, uint64_t va) {
    const auto mn = insn.mnemonic;
    const auto has_mem = [&](int idx) { return idx < insn.operand_count_visible && ops[idx].type == ZYDIS_OPERAND_TYPE_MEMORY; };

    switch (mn) {
    case ZYDIS_MNEMONIC_FLD:
        if (has_mem(0)) {
            X87Op op = (ops[0].size == 32) ? X87_FLD_F32 : (ops[0].size == 64 ? X87_FLD_F64 : X87_FLD_F80);
            return emit_x87_call(st, op, 0, ops[0].size / 8, insn, &ops[0], va);
        }
        return emit_x87_call(st, X87_FLD_ST, 0, x87_reg_idx(ops[0].reg.value), insn, nullptr, va);
    case ZYDIS_MNEMONIC_FLDZ: return emit_x87_call(st, X87_FLDZ, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FLD1: return emit_x87_call(st, X87_FLD1, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FLDPI: return emit_x87_call(st, X87_FLDPI, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FILD: {
        X87Op op = (ops[0].size == 16) ? X87_FILD_I16 : (ops[0].size == 32 ? X87_FILD_I32 : X87_FILD_I64);
        return emit_x87_call(st, op, 0, ops[0].size / 8, insn, &ops[0], va);
    }
    case ZYDIS_MNEMONIC_FST:
        if (has_mem(0)) return emit_x87_call(st, (ops[0].size == 32) ? X87_FST_F32 : X87_FST_F64, 0, ops[0].size / 8, insn, &ops[0], va);
        return emit_x87_call(st, X87_FST_ST, x87_reg_idx(ops[0].reg.value), 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FSTP:
        if (has_mem(0)) {
            X87Op op = (ops[0].size == 32) ? X87_FSTP_F32 : (ops[0].size == 64 ? X87_FSTP_F64 : X87_FSTP_F80);
            return emit_x87_call(st, op, 0, ops[0].size / 8, insn, &ops[0], va);
        }
        return emit_x87_call(st, X87_FSTP_ST, x87_reg_idx(ops[0].reg.value), 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FISTTP: {
        X87Op op = (ops[0].size == 16) ? X87_FISTTP_I16 : (ops[0].size == 32 ? X87_FISTTP_I32 : X87_FISTTP_I64);
        return emit_x87_call(st, op, 0, ops[0].size / 8, insn, &ops[0], va);
    }
    case ZYDIS_MNEMONIC_FISTP: {
        X87Op op = (ops[0].size == 16) ? X87_FISTP_I16 : (ops[0].size == 32 ? X87_FISTP_I32 : X87_FISTP_I64);
        return emit_x87_call(st, op, 0, ops[0].size / 8, insn, &ops[0], va);
    }
    case ZYDIS_MNEMONIC_FXCH:
        return emit_x87_call(st, X87_FXCH, 0, (insn.operand_count_visible >= 1) ? x87_reg_idx(ops[0].reg.value) : 1, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FCHS: return emit_x87_call(st, X87_FCHS, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FABS: return emit_x87_call(st, X87_FABS, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FSQRT: return emit_x87_call(st, X87_FSQRT, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FRNDINT: return emit_x87_call(st, X87_FRNDINT, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FSIN: return emit_x87_call(st, X87_FSIN, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FCOS: return emit_x87_call(st, X87_FCOS, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FSINCOS: return emit_x87_call(st, X87_FSINCOS, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FSCALE: return emit_x87_call(st, X87_FSCALE, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FPREM1: return emit_x87_call(st, X87_FPREM1, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FPREM: return emit_x87_call(st, X87_FPREM, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FXTRACT: return emit_x87_call(st, X87_FXTRACT, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FADD:  case ZYDIS_MNEMONIC_FADDP:
    case ZYDIS_MNEMONIC_FSUB:  case ZYDIS_MNEMONIC_FSUBP:
    case ZYDIS_MNEMONIC_FSUBR: case ZYDIS_MNEMONIC_FSUBRP:
    case ZYDIS_MNEMONIC_FMUL:  case ZYDIS_MNEMONIC_FMULP:
    case ZYDIS_MNEMONIC_FDIV:  case ZYDIS_MNEMONIC_FDIVP:
    case ZYDIS_MNEMONIC_FDIVR: case ZYDIS_MNEMONIC_FDIVRP: {
        X87Op op = X87_FADD;
        if (mn == ZYDIS_MNEMONIC_FADDP) op = X87_FADDP;
        else if (mn == ZYDIS_MNEMONIC_FSUB) op = X87_FSUB;
        else if (mn == ZYDIS_MNEMONIC_FSUBP) op = X87_FSUBP;
        else if (mn == ZYDIS_MNEMONIC_FSUBR) op = X87_FSUBR;
        else if (mn == ZYDIS_MNEMONIC_FSUBRP) op = X87_FSUBRP;
        else if (mn == ZYDIS_MNEMONIC_FMUL) op = X87_FMUL;
        else if (mn == ZYDIS_MNEMONIC_FMULP) op = X87_FMULP;
        else if (mn == ZYDIS_MNEMONIC_FDIV) op = X87_FDIV;
        else if (mn == ZYDIS_MNEMONIC_FDIVP) op = X87_FDIVP;
        else if (mn == ZYDIS_MNEMONIC_FDIVR) op = X87_FDIVR;
        else if (mn == ZYDIS_MNEMONIC_FDIVRP) op = X87_FDIVRP;
        if (has_mem(0)) return emit_x87_call(st, op, 0, ops[0].size / 8, insn, &ops[0], va);
        if (insn.operand_count_visible >= 2) {
            return emit_x87_call(st, op, x87_reg_idx(ops[0].reg.value), x87_reg_idx(ops[1].reg.value), insn, nullptr, va);
        }
        return emit_x87_call(st, op, 1, 0, insn, nullptr, va);
    }
    case ZYDIS_MNEMONIC_FUCOMI: case ZYDIS_MNEMONIC_FCOMI:
        return emit_x87_call(st, X87_FUCOMI, 0, (insn.operand_count_visible >= 2) ? x87_reg_idx(ops[1].reg.value) : 1, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FUCOMIP: case ZYDIS_MNEMONIC_FCOMIP:
        return emit_x87_call(st, X87_FUCOMIP, 0, (insn.operand_count_visible >= 2) ? x87_reg_idx(ops[1].reg.value) : 1, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FNSTCW: return emit_x87_call(st, X87_FNSTCW, 0, 2, insn, &ops[0], va);
    case ZYDIS_MNEMONIC_FLDCW:  return emit_x87_call(st, X87_FLDCW, 0, 2, insn, &ops[0], va);
    case ZYDIS_MNEMONIC_FNSTSW:
        if (has_mem(0)) return emit_x87_call(st, X87_FNSTSW_MEM, 0, 2, insn, &ops[0], va);
        return emit_x87_call(st, X87_FNSTSW_AX, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FNCLEX: return emit_x87_call(st, X87_FNCLEX, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FNINIT: return emit_x87_call(st, X87_FNINIT, 0, 0, insn, nullptr, va);
    case ZYDIS_MNEMONIC_FCMOVNE: case ZYDIS_MNEMONIC_FCMOVNBE: case ZYDIS_MNEMONIC_FCMOVBE:
    case ZYDIS_MNEMONIC_FCMOVNB: case ZYDIS_MNEMONIC_FCMOVNU: case ZYDIS_MNEMONIC_FCMOVU: {
        // Conditional copy of ST(i) -> ST(0) based on current NZCV / PF
        std::string skip = st.next_local_label("fcmov_sk");
        ZydisMnemonic inv = ZYDIS_MNEMONIC_JZ;
        if (mn == ZYDIS_MNEMONIC_FCMOVNE) inv = ZYDIS_MNEMONIC_JZ;
        else if (mn == ZYDIS_MNEMONIC_FCMOVNBE) inv = ZYDIS_MNEMONIC_JBE;
        else if (mn == ZYDIS_MNEMONIC_FCMOVBE) inv = ZYDIS_MNEMONIC_JNBE;
        else if (mn == ZYDIS_MNEMONIC_FCMOVNB) inv = ZYDIS_MNEMONIC_JB;
        else if (mn == ZYDIS_MNEMONIC_FCMOVNU) inv = ZYDIS_MNEMONIC_JP;
        else if (mn == ZYDIS_MNEMONIC_FCMOVU) inv = ZYDIS_MNEMONIC_JNP;
        st.em.emit_branch_cc(inv, st.cf_mode, skip);
        int src_i = (insn.operand_count_visible >= 2) ? x87_reg_idx(ops[1].reg.value) : 1;
        // Overwrite ST(0) with ST(src_i): use FSTP/FST? Wait: copy ST(i) -> ST(0) via FLD ST(i); FSTP ST(1)!
        emit_x87_call(st, X87_FLD_ST, 0, src_i, insn, nullptr, va);
        emit_x87_call(st, X87_FSTP_ST, 1, 0, insn, nullptr, va);
        st.em.label(skip);
        return true;
    }
    case ZYDIS_MNEMONIC_FNSTENV:
    case ZYDIS_MNEMONIC_FLDENV:
    case ZYDIS_MNEMONIC_FXSAVE:
        // Rare FPU env save/restore in libc: no-op safe stub
        return true;
    default:
        return false;
    }
}

} // namespace

bool lift_simd_or_x87_insn(FuncLiftState& st,
                           const ZydisDecodedInstruction& insn,
                           const ZydisDecodedOperand* ops,
                           uint64_t va) {
    auto& em = st.em;
    const auto mn = insn.mnemonic;

    // Dispatch x87 first (note: fcmov* has category CMOV and fxsave has category FXSAVE in Zydis!)
    if (insn.meta.category == ZYDIS_CATEGORY_X87_ALU || insn.meta.isa_set == ZYDIS_ISA_SET_X87 ||
        mn == ZYDIS_MNEMONIC_FXSAVE ||
        mn == ZYDIS_MNEMONIC_FCMOVNE || mn == ZYDIS_MNEMONIC_FCMOVNBE || mn == ZYDIS_MNEMONIC_FCMOVBE ||
        mn == ZYDIS_MNEMONIC_FCMOVNB || mn == ZYDIS_MNEMONIC_FCMOVNU  || mn == ZYDIS_MNEMONIC_FCMOVU ||
        mn == ZYDIS_MNEMONIC_FCMOVE  || mn == ZYDIS_MNEMONIC_FCMOVB) {
        return lift_x87_insn(st, insn, ops, va);
    }

    const bool vex = is_vex_insn(insn);
    const bool is_256 = (insn.avx.vector_length == 256);
    const int lanes = is_256 ? 2 : 1;

    // ------------------------------------------------------------------
    // 1. VZEROUPPER / MXCSR
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_VZEROUPPER) {
        if (st.uses_ymm256) {
            for (int r = 0; r < 16; ++r) clear_ymm_hi(st, r);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_STMXCSR || mn == ZYDIS_MNEMONIC_VSTMXCSR) {
        em.fmt("ldr w16, [x28, #0x%x]", kCtxMxcsrOff);
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }
    if (mn == ZYDIS_MNEMONIC_LDMXCSR || mn == ZYDIS_MNEMONIC_VLDMXCSR) {
        if (!em.load_operand("x16", "w16", insn, ops[0], va)) return false;
        em.fmt("str w16, [x28, #0x%x]", kCtxMxcsrOff);
        return true;
    }

    // ------------------------------------------------------------------
    // 2. Full 128-bit / 256-bit Vector Moves (aligned/unaligned/streaming)
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_VMOVAPS || mn == ZYDIS_MNEMONIC_VMOVUPS ||
        mn == ZYDIS_MNEMONIC_VMOVAPD || mn == ZYDIS_MNEMONIC_VMOVUPD ||
        mn == ZYDIS_MNEMONIC_VMOVDQA || mn == ZYDIS_MNEMONIC_VMOVDQU ||
        mn == ZYDIS_MNEMONIC_VLDDQU  || mn == ZYDIS_MNEMONIC_VMOVNTDQ ||
        mn == ZYDIS_MNEMONIC_VMOVNTDQA || mn == ZYDIS_MNEMONIC_VMOVNTPS ||
        mn == ZYDIS_MNEMONIC_MOVAPS || mn == ZYDIS_MNEMONIC_MOVUPS ||
        mn == ZYDIS_MNEMONIC_MOVAPD || mn == ZYDIS_MNEMONIC_MOVUPD ||
        mn == ZYDIS_MNEMONIC_MOVDQA || mn == ZYDIS_MNEMONIC_MOVDQU) {
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!em.compute_ea("x24", insn, ops[0], va)) return false;
            int src = em.xmm_index(ops[1].reg.value);
            em.fmt("str q%d, [x24]", src);
            if (is_256) {
                em.fmt("ldr q16, [x28, #0x%x]", kCtxYmmHiOff + src * 16);
                em.line("str q16, [x24, #16]");
            }
            return true;
        }
        int dst = em.xmm_index(ops[0].reg.value);
        for (int l = 0; l < lanes; ++l) {
            int tmp = (l == 0) ? dst : 16;
            if (!load_vec128(st, tmp, insn, ops[1], va, l)) return false;
            store_vec128(st, dst, tmp, l, vex && !is_256);
        }
        return true;
    }

    // VINSERTF128 / VEXTRACTF128 / VPERM2F128
    if (mn == ZYDIS_MNEMONIC_VPERM2F128) {
        int dst = em.xmm_index(ops[0].reg.value);
        uint8_t imm = static_cast<uint8_t>(ops[3].imm.value.u);
        auto emit_lane = [&](int out_v, uint8_t sel) {
            if (sel & 0x08u) {
                em.fmt("movi v%d.16b, #0", out_v);
            } else {
                const auto& src_op = ((sel & 2u) == 0) ? ops[1] : ops[2];
                int hi = (sel & 1u);
                load_vec128(st, out_v, insn, src_op, va, hi);
            }
        };
        emit_lane(18, imm & 0x0fu);
        emit_lane(19, (imm >> 4) & 0x0fu);
        store_vec128(st, dst, 18, 0, false);
        store_vec128(st, dst, 19, 1, false);
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VINSERTF128) {
        int dst = em.xmm_index(ops[0].reg.value);
        int src1 = em.xmm_index(ops[1].reg.value);
        uint8_t imm = static_cast<uint8_t>(ops[3].imm.value.u & 1u);
        if (!load_vec128(st, 16, insn, ops[2], va, 0)) return false;
        if (imm == 0) {
            // dst.hi = src1.hi, dst.lo = src2
            if (dst != src1) {
                em.fmt("ldr q17, [x28, #0x%x]", kCtxYmmHiOff + src1 * 16);
                em.fmt("str q17, [x28, #0x%x]", kCtxYmmHiOff + dst * 16);
            }
            em.fmt("mov v%d.16b, v16.16b", dst);
        } else {
            // dst.lo = src1.lo, dst.hi = src2
            if (dst != src1) em.fmt("mov v%d.16b, v%d.16b", dst, src1);
            em.fmt("str q16, [x28, #0x%x]", kCtxYmmHiOff + dst * 16);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VEXTRACTF128) {
        int src = em.xmm_index(ops[1].reg.value);
        uint8_t imm = static_cast<uint8_t>(ops[2].imm.value.u & 1u);
        if (imm == 0) em.fmt("mov v16.16b, v%d.16b", src);
        else em.fmt("ldr q16, [x28, #0x%x]", kCtxYmmHiOff + src * 16);
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!em.compute_ea("x24", insn, ops[0], va)) return false;
            em.line("str q16, [x24]");
        } else {
            store_vec128(st, em.xmm_index(ops[0].reg.value), 16, 0, true);
        }
        return true;
    }

    // VBROADCASTSS
    if (mn == ZYDIS_MNEMONIC_VBROADCASTSS) {
        int dst = em.xmm_index(ops[0].reg.value);
        if (!load_scalar_fp(st, 16, insn, ops[1], va, false)) return false;
        em.fmt("dup v%d.4s, v16.s[0]", dst);
        if (is_256) em.fmt("str q%d, [x28, #0x%x]", dst, kCtxYmmHiOff + dst * 16);
        else clear_ymm_hi(st, dst);
        return true;
    }

    // VMOVSS / MOVSS / VMOVSD / MOVSD
    if (mn == ZYDIS_MNEMONIC_VMOVSS || mn == ZYDIS_MNEMONIC_MOVSS ||
        mn == ZYDIS_MNEMONIC_VMOVSD || mn == ZYDIS_MNEMONIC_MOVSD) {
        bool is_d = (mn == ZYDIS_MNEMONIC_VMOVSD || mn == ZYDIS_MNEMONIC_MOVSD);
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!em.compute_ea("x24", insn, ops[0], va)) return false;
            int src = em.xmm_index(ops[1].reg.value);
            em.fmt("str %c%d, [x24]", is_d ? 'd' : 's', src);
            return true;
        }
        int dst = em.xmm_index(ops[0].reg.value);
        if (insn.operand_count_visible == 3) {
            // VEX 3-op reg-reg: vmovss dst, src1, src2 -> dst[0]=src2[0], dst[1..]=src1[1..]
            // Stage through v16 so dst == src2 does not clobber src2 before ins!
            int s1 = em.xmm_index(ops[1].reg.value);
            int s2 = em.xmm_index(ops[2].reg.value);
            em.fmt("mov v16.16b, v%d.16b", s1);
            if (is_d) em.fmt("ins v16.d[0], v%d.d[0]", s2);
            else em.fmt("ins v16.s[0], v%d.s[0]", s2);
            em.fmt("mov v%d.16b, v16.16b", dst);
            clear_ymm_hi(st, dst);
            return true;
        }
        if (ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            // Load scalar from memory and ZERO upper lanes! (ARM64 `ldr s/d` zeroes upper bits of Q-reg!)
            if (!em.compute_ea("x24", insn, ops[1], va)) return false;
            em.fmt("ldr %c%d, [x24]", is_d ? 'd' : 's', dst);
            if (vex) clear_ymm_hi(st, dst);
            return true;
        }
        // Legacy 2-op reg-reg: merge low lane, keep dst upper lanes
        int src = em.xmm_index(ops[1].reg.value);
        if (is_d) em.fmt("ins v%d.d[0], v%d.d[0]", dst, src);
        else em.fmt("ins v%d.s[0], v%d.s[0]", dst, src);
        return true;
    }

    // VMOVD / MOVD / VMOVQ / MOVQ
    if (mn == ZYDIS_MNEMONIC_VMOVD || mn == ZYDIS_MNEMONIC_MOVD ||
        mn == ZYDIS_MNEMONIC_VMOVQ || mn == ZYDIS_MNEMONIC_MOVQ) {
        bool is_q = (mn == ZYDIS_MNEMONIC_VMOVQ || mn == ZYDIS_MNEMONIC_MOVQ ||
                     ops[0].size == 64 || ops[1].size == 64);
        int d_xmm = (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) ? em.xmm_index(ops[0].reg.value) : -1;
        int s_xmm = (ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) ? em.xmm_index(ops[1].reg.value) : -1;
        if (d_xmm >= 0) {
            if (s_xmm >= 0) {
                // xmm <- xmm (movq zeroes upper 64b)
                em.fmt("fmov d%d, d%d", d_xmm, s_xmm);
            } else if (ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                if (!em.compute_ea("x24", insn, ops[1], va)) return false;
                em.fmt("ldr %c%d, [x24]", is_q ? 'd' : 's', d_xmm);
            } else {
                // xmm <- gpr
                em.read_gpr("x16", "w16", ops[1].reg.value);
                if (is_q) em.fmt("fmov d%d, x16", d_xmm);
                else em.fmt("fmov s%d, w16", d_xmm);
            }
            if (vex) clear_ymm_hi(st, d_xmm);
            return true;
        }
        // dst is GPR or memory, src is XMM
        if (s_xmm >= 0) {
            if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                if (!em.compute_ea("x24", insn, ops[0], va)) return false;
                em.fmt("str %c%d, [x24]", is_q ? 'd' : 's', s_xmm);
                return true;
            }
            if (is_q) em.fmt("fmov x16, d%d", s_xmm);
            else em.fmt("fmov w16, s%d", s_xmm);
            em.write_gpr(ops[0].reg.value, "x16", "w16");
            return true;
        }
    }

    // Half-vector moves: VMOVHLPS, VMOVLHPS, VMOVLPS, VMOVHPS, VMOVLPD, VMOVHPD, VMOVDDUP, VMOVSHDUP
    if (mn == ZYDIS_MNEMONIC_VMOVHLPS || mn == ZYDIS_MNEMONIC_MOVHLPS) {
        int dst, s1, s2;
        if (insn.operand_count_visible >= 3) { dst = em.xmm_index(ops[0].reg.value); s1 = em.xmm_index(ops[1].reg.value); s2 = em.xmm_index(ops[2].reg.value); }
        else { dst = s1 = em.xmm_index(ops[0].reg.value); s2 = em.xmm_index(ops[1].reg.value); }
        em.fmt("mov v16.16b, v%d.16b", s1);
        em.fmt("ins v16.d[0], v%d.d[1]", s2);
        store_vec128(st, dst, 16, 0, vex);
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VMOVLHPS || mn == ZYDIS_MNEMONIC_MOVLHPS) {
        int dst, s1, s2;
        if (insn.operand_count_visible >= 3) { dst = em.xmm_index(ops[0].reg.value); s1 = em.xmm_index(ops[1].reg.value); s2 = em.xmm_index(ops[2].reg.value); }
        else { dst = s1 = em.xmm_index(ops[0].reg.value); s2 = em.xmm_index(ops[1].reg.value); }
        em.fmt("mov v16.16b, v%d.16b", s1);
        em.fmt("ins v16.d[1], v%d.d[0]", s2);
        store_vec128(st, dst, 16, 0, vex);
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VMOVLPS || mn == ZYDIS_MNEMONIC_VMOVLPD ||
        mn == ZYDIS_MNEMONIC_VMOVHPS || mn == ZYDIS_MNEMONIC_VMOVHPD) {
        bool hi = (mn == ZYDIS_MNEMONIC_VMOVHPS || mn == ZYDIS_MNEMONIC_VMOVHPD);
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!em.compute_ea("x24", insn, ops[0], va)) return false;
            int src = em.xmm_index(ops[1].reg.value);
            if (!hi) em.fmt("str d%d, [x24]", src);
            else { em.fmt("umov x16, v%d.d[1]", src); em.line("str x16, [x24]"); }
            return true;
        }
        int dst = em.xmm_index(ops[0].reg.value);
        int s1 = em.xmm_index(ops[1].reg.value);
        if (!em.compute_ea("x24", insn, ops[2], va)) return false;
        em.line("ldr x16, [x24]");
        em.fmt("mov v16.16b, v%d.16b", s1);
        em.fmt("ins v16.d[%d], x16", hi ? 1 : 0);
        store_vec128(st, dst, 16, 0, vex);
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VMOVDDUP) {
        int dst = em.xmm_index(ops[0].reg.value);
        for (int l = 0; l < lanes; ++l) {
            if (ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY && !is_256) {
                if (!em.compute_ea("x24", insn, ops[1], va)) return false;
                em.line("ld1r {v16.2d}, [x24]");
            } else {
                if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
                em.line("dup v16.2d, v16.d[0]");
            }
            store_vec128(st, dst, 16, l, vex && !is_256);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VMOVSHDUP) {
        int dst = em.xmm_index(ops[0].reg.value);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            em.line("trn2 v16.4s, v16.4s, v16.4s");
            store_vec128(st, dst, 16, l, vex && !is_256);
        }
        return true;
    }

    // ------------------------------------------------------------------
    // 3. Scalar FP Arithmetic: ADD/SUB/MUL/DIV/SQRT/MIN/MAX/CMP/UCOMI/ROUND (SS & SD)
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_VADDSS || mn == ZYDIS_MNEMONIC_VSUBSS || mn == ZYDIS_MNEMONIC_VMULSS ||
        mn == ZYDIS_MNEMONIC_VDIVSS || mn == ZYDIS_MNEMONIC_VMINSS || mn == ZYDIS_MNEMONIC_VMAXSS ||
        mn == ZYDIS_MNEMONIC_VADDSD || mn == ZYDIS_MNEMONIC_VSUBSD || mn == ZYDIS_MNEMONIC_VMULSD ||
        mn == ZYDIS_MNEMONIC_VDIVSD || mn == ZYDIS_MNEMONIC_VMINSD || mn == ZYDIS_MNEMONIC_VMAXSD ||
        mn == ZYDIS_MNEMONIC_ADDSS  || mn == ZYDIS_MNEMONIC_SUBSS  || mn == ZYDIS_MNEMONIC_MULSS  ||
        mn == ZYDIS_MNEMONIC_DIVSS  || mn == ZYDIS_MNEMONIC_ADDSD  || mn == ZYDIS_MNEMONIC_SUBSD  ||
        mn == ZYDIS_MNEMONIC_MULSD  || mn == ZYDIS_MNEMONIC_DIVSD) {
        bool is_d = (mn == ZYDIS_MNEMONIC_VADDSD || mn == ZYDIS_MNEMONIC_VSUBSD || mn == ZYDIS_MNEMONIC_VMULSD ||
                     mn == ZYDIS_MNEMONIC_VDIVSD || mn == ZYDIS_MNEMONIC_VMINSD || mn == ZYDIS_MNEMONIC_VMAXSD ||
                     mn == ZYDIS_MNEMONIC_ADDSD  || mn == ZYDIS_MNEMONIC_SUBSD  || mn == ZYDIS_MNEMONIC_MULSD  ||
                     mn == ZYDIS_MNEMONIC_DIVSD);
        char fc = is_d ? 'd' : 's';
        int dst; const ZydisDecodedOperand *s1, *s2;
        split_binop_ops(insn, ops, dst, s1, s2);
        int s1_r = em.xmm_index(s1->reg.value);
        if (!load_scalar_fp(st, 17, insn, *s2, va, is_d)) return false;
        if (mn == ZYDIS_MNEMONIC_VMINSS || mn == ZYDIS_MNEMONIC_VMINSD ||
            mn == ZYDIS_MNEMONIC_VMAXSS || mn == ZYDIS_MNEMONIC_VMAXSD) {
            // Exact x86 min/max: (a < b ? a : b) / (a > b ? a : b), returns b on NaN or equal signed zeros!
            bool is_min = (mn == ZYDIS_MNEMONIC_VMINSS || mn == ZYDIS_MNEMONIC_VMINSD);
            em.line("mrs x20, nzcv"); // preserve integer flags!
            em.fmt("fcmp %c%d, %c17", fc, s1_r, fc);
            em.fmt("fcsel %c16, %c%d, %c17, %s", fc, fc, s1_r, fc, is_min ? "mi" : "gt");
            em.line("msr nzcv, x20");
        } else {
            const char* aop = "fadd";
            if (mn == ZYDIS_MNEMONIC_VSUBSS || mn == ZYDIS_MNEMONIC_VSUBSD || mn == ZYDIS_MNEMONIC_SUBSS || mn == ZYDIS_MNEMONIC_SUBSD) aop = "fsub";
            else if (mn == ZYDIS_MNEMONIC_VMULSS || mn == ZYDIS_MNEMONIC_VMULSD || mn == ZYDIS_MNEMONIC_MULSS || mn == ZYDIS_MNEMONIC_MULSD) aop = "fmul";
            else if (mn == ZYDIS_MNEMONIC_VDIVSS || mn == ZYDIS_MNEMONIC_VDIVSD || mn == ZYDIS_MNEMONIC_DIVSS || mn == ZYDIS_MNEMONIC_DIVSD) aop = "fdiv";
            em.fmt("%s %c16, %c%d, %c17", aop, fc, fc, s1_r, fc);
        }
        if (dst != s1_r) em.fmt("mov v%d.16b, v%d.16b", dst, s1_r);
        em.fmt("ins v%d.%c[0], v16.%c[0]", dst, fc, fc);
        if (vex) clear_ymm_hi(st, dst);
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_VSQRTSS || mn == ZYDIS_MNEMONIC_VSQRTSD ||
        mn == ZYDIS_MNEMONIC_SQRTSS  || mn == ZYDIS_MNEMONIC_SQRTSD) {
        bool is_d = (mn == ZYDIS_MNEMONIC_VSQRTSD || mn == ZYDIS_MNEMONIC_SQRTSD);
        char fc = is_d ? 'd' : 's';
        int dst = em.xmm_index(ops[0].reg.value);
        int s1_r = vex ? em.xmm_index(ops[1].reg.value) : dst;
        const auto& s2 = vex ? ops[2] : ops[1];
        if (!load_scalar_fp(st, 17, insn, s2, va, is_d)) return false;
        em.fmt("fsqrt %c16, %c17", fc, fc);
        if (dst != s1_r) em.fmt("mov v%d.16b, v%d.16b", dst, s1_r);
        em.fmt("ins v%d.%c[0], v16.%c[0]", dst, fc, fc);
        if (vex) clear_ymm_hi(st, dst);
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_VROUNDSS || mn == ZYDIS_MNEMONIC_VROUNDSD) {
        bool is_d = (mn == ZYDIS_MNEMONIC_VROUNDSD);
        char fc = is_d ? 'd' : 's';
        int dst = em.xmm_index(ops[0].reg.value);
        int s1_r = em.xmm_index(ops[1].reg.value);
        if (!load_scalar_fp(st, 17, insn, ops[2], va, is_d)) return false;
        em.fmt("%s %c16, %c17", frint_mnemonic(static_cast<uint8_t>(ops[3].imm.value.u)), fc, fc);
        if (dst != s1_r) em.fmt("mov v%d.16b, v%d.16b", dst, s1_r);
        em.fmt("ins v%d.%c[0], v16.%c[0]", dst, fc, fc);
        clear_ymm_hi(st, dst);
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_VCMPSS || mn == ZYDIS_MNEMONIC_VCMPSD) {
        bool is_d = (mn == ZYDIS_MNEMONIC_VCMPSD);
        char fc = is_d ? 'd' : 's';
        int dst = em.xmm_index(ops[0].reg.value);
        int s1_r = em.xmm_index(ops[1].reg.value);
        if (!load_scalar_fp(st, 17, insn, ops[2], va, is_d)) return false;
        em.fmt("fmov %c16, %c%d", fc, fc, s1_r);
        emit_fp_cmp_mask(em, 18, 16, 17, is_d, static_cast<uint8_t>(ops[3].imm.value.u));
        if (dst != s1_r) em.fmt("mov v%d.16b, v%d.16b", dst, s1_r);
        em.fmt("ins v%d.%c[0], v18.%c[0]", dst, fc, fc);
        clear_ymm_hi(st, dst);
        return true;
    }

    // VUCOMISS / VUCOMISD / UCOMISS / UCOMISD (exact ZF, CF, PF including NaN!)
    if (mn == ZYDIS_MNEMONIC_VUCOMISS || mn == ZYDIS_MNEMONIC_VUCOMISD ||
        mn == ZYDIS_MNEMONIC_UCOMISS  || mn == ZYDIS_MNEMONIC_UCOMISD) {
        bool is_d = (mn == ZYDIS_MNEMONIC_VUCOMISD || mn == ZYDIS_MNEMONIC_UCOMISD);
        char fc = is_d ? 'd' : 's';
        int s1_r = em.xmm_index(ops[0].reg.value);
        if (!load_scalar_fp(st, 17, insn, ops[1], va, is_d)) return false;
        em.fmt("fcmp %c%d, %c17", fc, s1_r, fc);
        // Convert ARM64 fcmp NZCV -> canonical SubBorrow x86 NZCV (Z=ZF, C=!CF, N=0, V=0) + ctx->pf!
        //   VS (NaN):     Z=1, C=0 (0x40000000), pf=1
        //   EQ (a == b):  Z=1, C=1 (0x60000000), pf=0
        //   MI (a < b):   Z=0, C=0 (0x00000000), pf=0
        //   GT (a > b):   Z=0, C=1 (0x20000000), pf=0
        em.line("cset w19, vs");                // pf = unordered
        em.fmt("str w19, [x28, #0x%x]", kCtxPfOff);
        em.line("cset w20, eq");                // eq
        em.line("orr w20, w20, w19");           // ZF = eq | unordered
        em.line("cset w21, ge");                // ARM64 `ge` is true iff (N==V), true for EQ and GT, false for MI and VS!
        // Verify: VS has N=0,Z=0,C=1,V=1 -> N!=V -> ge=0 (C=0 -> CF=1)!
        //         MI has N=1,Z=0,C=0,V=0 -> N!=V -> ge=0 (C=0 -> CF=1)!
        //         EQ has N=0,Z=1,C=1,V=0 -> N==V -> ge=1 (C=1 -> CF=0)!
        //         GT has N=0,Z=0,C=1,V=0 -> N==V -> ge=1 (C=1 -> CF=0)!
        // 100% EXACT IN 4 INSTRUCTIONS!!
        em.line("lsl x20, x20, #30");
        em.line("orr x20, x20, x21, lsl #29");
        em.line("msr nzcv, x20");
        st.cf_mode = CfMode::SubBorrow;
        return true;
    }

    // ------------------------------------------------------------------
    // 4. Packed FP Arithmetic & Bitwise (128b & 256b PS / PD)
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_VADDPS || mn == ZYDIS_MNEMONIC_VSUBPS || mn == ZYDIS_MNEMONIC_VMULPS ||
        mn == ZYDIS_MNEMONIC_VDIVPS || mn == ZYDIS_MNEMONIC_VMINPS || mn == ZYDIS_MNEMONIC_VMAXPS ||
        mn == ZYDIS_MNEMONIC_VADDPD || mn == ZYDIS_MNEMONIC_VSUBPD || mn == ZYDIS_MNEMONIC_VMULPD ||
        mn == ZYDIS_MNEMONIC_VDIVPD || mn == ZYDIS_MNEMONIC_VMINPD || mn == ZYDIS_MNEMONIC_VMAXPD ||
        mn == ZYDIS_MNEMONIC_VANDPS || mn == ZYDIS_MNEMONIC_VANDPD || mn == ZYDIS_MNEMONIC_VANDNPS ||
        mn == ZYDIS_MNEMONIC_VANDNPD || mn == ZYDIS_MNEMONIC_VORPS || mn == ZYDIS_MNEMONIC_VORPD ||
        mn == ZYDIS_MNEMONIC_ORPD   || mn == ZYDIS_MNEMONIC_VXORPS || mn == ZYDIS_MNEMONIC_VXORPD) {
        int dst; const ZydisDecodedOperand *s1, *s2;
        split_binop_ops(insn, ops, dst, s1, s2);
        bool is_d = (mn == ZYDIS_MNEMONIC_VADDPD || mn == ZYDIS_MNEMONIC_VSUBPD || mn == ZYDIS_MNEMONIC_VMULPD ||
                     mn == ZYDIS_MNEMONIC_VDIVPD || mn == ZYDIS_MNEMONIC_VMINPD || mn == ZYDIS_MNEMONIC_VMAXPD);
        const char* arr = is_d ? "2d" : "4s";

        // Fast idiom: vxorps/vxorpd dst, reg, reg -> movi v_dst.16b, #0
        if ((mn == ZYDIS_MNEMONIC_VXORPS || mn == ZYDIS_MNEMONIC_VXORPD) &&
            s1->type == ZYDIS_OPERAND_TYPE_REGISTER && s2->type == ZYDIS_OPERAND_TYPE_REGISTER &&
            s1->reg.value == s2->reg.value) {
            em.fmt("movi v%d.16b, #0", dst);
            clear_ymm_hi(st, dst);
            return true;
        }

        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, *s1, va, l)) return false;
            if (!load_vec128(st, 17, insn, *s2, va, l)) return false;
            if (mn == ZYDIS_MNEMONIC_VANDPS || mn == ZYDIS_MNEMONIC_VANDPD) em.line("and v18.16b, v16.16b, v17.16b");
            else if (mn == ZYDIS_MNEMONIC_VANDNPS || mn == ZYDIS_MNEMONIC_VANDNPD) em.line("bic v18.16b, v17.16b, v16.16b");
            else if (mn == ZYDIS_MNEMONIC_VORPS || mn == ZYDIS_MNEMONIC_VORPD || mn == ZYDIS_MNEMONIC_ORPD) em.line("orr v18.16b, v16.16b, v17.16b");
            else if (mn == ZYDIS_MNEMONIC_VXORPS || mn == ZYDIS_MNEMONIC_VXORPD) em.line("eor v18.16b, v16.16b, v17.16b");
            else if (mn == ZYDIS_MNEMONIC_VMINPS || mn == ZYDIS_MNEMONIC_VMINPD) {
                em.fmt("fcmgt v18.%s, v17.%s, v16.%s", arr, arr, arr); // mask = (s1 < s2)
                em.line("bsl v18.16b, v16.16b, v17.16b");
            } else if (mn == ZYDIS_MNEMONIC_VMAXPS || mn == ZYDIS_MNEMONIC_VMAXPD) {
                em.fmt("fcmgt v18.%s, v16.%s, v17.%s", arr, arr, arr); // mask = (s1 > s2)
                em.line("bsl v18.16b, v16.16b, v17.16b");
            } else {
                const char* aop = "fadd";
                if (mn == ZYDIS_MNEMONIC_VSUBPS || mn == ZYDIS_MNEMONIC_VSUBPD) aop = "fsub";
                else if (mn == ZYDIS_MNEMONIC_VMULPS || mn == ZYDIS_MNEMONIC_VMULPD) aop = "fmul";
                else if (mn == ZYDIS_MNEMONIC_VDIVPS || mn == ZYDIS_MNEMONIC_VDIVPD) aop = "fdiv";
                em.fmt("%s v18.%s, v16.%s, v17.%s", aop, arr, arr, arr);
            }
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }

    // VSQRTPS / VSQRTPD / VRCPPS / VRSQRTPS / VROUNDPS / VHADDPS / VHADDPD / VADDSUBPD / VDPPS / VDPPD / VCMPPS / VCMPPD
    if (mn == ZYDIS_MNEMONIC_VSQRTPS || mn == ZYDIS_MNEMONIC_VSQRTPD) {
        bool is_d = (mn == ZYDIS_MNEMONIC_VSQRTPD);
        int dst = em.xmm_index(ops[0].reg.value);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            em.fmt("fsqrt v18.%s, v16.%s", is_d ? "2d" : "4s", is_d ? "2d" : "4s");
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VRCPPS || mn == ZYDIS_MNEMONIC_VRSQRTPS) {
        bool is_rsqrt = (mn == ZYDIS_MNEMONIC_VRSQRTPS);
        int dst = em.xmm_index(ops[0].reg.value);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            if (is_rsqrt) {
                // frsqrte + 1 Newton step -> >16 bits precision (better than x86 12-bit rsqrtps!)
                em.line("frsqrte v18.4s, v16.4s");
                em.line("fmul v19.4s, v18.4s, v18.4s");
                em.line("frsqrts v19.4s, v16.4s, v19.4s");
                em.line("fmul v18.4s, v18.4s, v19.4s");
            } else {
                em.line("frecpe v18.4s, v16.4s");
                em.line("frecps v19.4s, v16.4s, v18.4s");
                em.line("fmul v18.4s, v18.4s, v19.4s");
            }
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VROUNDPS || mn == ZYDIS_MNEMONIC_VROUNDPD) {
        bool is_d = (mn == ZYDIS_MNEMONIC_VROUNDPD);
        int dst = em.xmm_index(ops[0].reg.value);
        const char* rmn = frint_mnemonic(static_cast<uint8_t>(ops[2].imm.value.u));
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            em.fmt("%s v18.%s, v16.%s", rmn, is_d ? "2d" : "4s", is_d ? "2d" : "4s");
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VHADDPS || mn == ZYDIS_MNEMONIC_VHADDPD) {
        bool is_d = (mn == ZYDIS_MNEMONIC_VHADDPD);
        int dst = em.xmm_index(ops[0].reg.value);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            if (!load_vec128(st, 17, insn, ops[2], va, l)) return false;
            em.fmt("faddp v18.%s, v16.%s, v17.%s", is_d ? "2d" : "4s", is_d ? "2d" : "4s", is_d ? "2d" : "4s");
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VADDSUBPD) {
        int dst = em.xmm_index(ops[0].reg.value);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            if (!load_vec128(st, 17, insn, ops[2], va, l)) return false;
            em.line("fsub v18.2d, v16.2d, v17.2d");
            em.line("fadd v19.2d, v16.2d, v17.2d");
            em.line("ins v18.d[1], v19.d[1]");
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VDPPS) {
        int dst = em.xmm_index(ops[0].reg.value);
        uint8_t imm = static_cast<uint8_t>(ops[3].imm.value.u);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            if (!load_vec128(st, 17, insn, ops[2], va, l)) return false;
            em.line("fmul v18.4s, v16.4s, v17.4s");
            // Zero unselected input lanes (imm[7:4])
            em.line("movi v19.4s, #0");
            for (int i = 0; i < 4; ++i) {
                if (!(imm & (0x10u << i))) em.fmt("ins v18.s[%d], v19.s[0]", i);
            }
            // Horizontal sum of all 4 lanes -> s18
            em.line("faddp v18.4s, v18.4s, v18.4s");
            em.line("faddp s18, v18.2s");
            // Broadcast to selected output lanes (imm[3:0]), zero unselected output lanes
            em.line("movi v20.4s, #0");
            for (int i = 0; i < 4; ++i) {
                if (imm & (1u << i)) em.fmt("ins v20.s[%d], v18.s[0]", i);
            }
            store_vec128(st, dst, 20, l, vex && !is_256);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VDPPD) {
        int dst = em.xmm_index(ops[0].reg.value);
        uint8_t imm = static_cast<uint8_t>(ops[3].imm.value.u);
        if (!load_vec128(st, 16, insn, ops[1], va, 0)) return false;
        if (!load_vec128(st, 17, insn, ops[2], va, 0)) return false;
        em.line("fmul v18.2d, v16.2d, v17.2d");
        em.line("movi v19.2d, #0");
        if (!(imm & 0x10u)) em.line("ins v18.d[0], v19.d[0]");
        if (!(imm & 0x20u)) em.line("ins v18.d[1], v19.d[0]");
        em.line("faddp d18, v18.2d");
        em.line("movi v20.2d, #0");
        if (imm & 1u) em.line("ins v20.d[0], v18.d[0]");
        if (imm & 2u) em.line("ins v20.d[1], v18.d[0]");
        store_vec128(st, dst, 20, 0, true);
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VCMPPS || mn == ZYDIS_MNEMONIC_VCMPPD) {
        bool is_d = (mn == ZYDIS_MNEMONIC_VCMPPD);
        int dst = em.xmm_index(ops[0].reg.value);
        uint8_t imm = static_cast<uint8_t>(ops[3].imm.value.u);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            if (!load_vec128(st, 17, insn, ops[2], va, l)) return false;
            emit_fp_cmp_mask(em, 18, 16, 17, is_d, imm);
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }

    // ------------------------------------------------------------------
    // 5. Shuffles, Unpacks, Blends, Inserts, Extracts, Masks
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_VPSHUFD) {
        int dst = em.xmm_index(ops[0].reg.value);
        uint8_t imm = static_cast<uint8_t>(ops[2].imm.value.u);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            for (int i = 0; i < 4; ++i) {
                em.fmt("ins v18.s[%d], v16.s[%u]", i, (imm >> (i * 2)) & 3u);
            }
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VPSHUFLW || mn == ZYDIS_MNEMONIC_VPSHUFHW) {
        bool hi = (mn == ZYDIS_MNEMONIC_VPSHUFHW);
        int dst = em.xmm_index(ops[0].reg.value);
        uint8_t imm = static_cast<uint8_t>(ops[2].imm.value.u);
        int base = hi ? 4 : 0;
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            em.line("mov v18.16b, v16.16b");
            for (int i = 0; i < 4; ++i) {
                em.fmt("ins v18.h[%d], v16.h[%u]", base + i, base + ((imm >> (i * 2)) & 3u));
            }
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VSHUFPS) {
        int dst = em.xmm_index(ops[0].reg.value);
        uint8_t imm = static_cast<uint8_t>(ops[3].imm.value.u);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            if (!load_vec128(st, 17, insn, ops[2], va, l)) return false;
            em.fmt("ins v18.s[0], v16.s[%u]", (imm >> 0) & 3u);
            em.fmt("ins v18.s[1], v16.s[%u]", (imm >> 2) & 3u);
            em.fmt("ins v18.s[2], v17.s[%u]", (imm >> 4) & 3u);
            em.fmt("ins v18.s[3], v17.s[%u]", (imm >> 6) & 3u);
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VSHUFPD) {
        int dst = em.xmm_index(ops[0].reg.value);
        uint8_t imm = static_cast<uint8_t>(ops[3].imm.value.u);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            if (!load_vec128(st, 17, insn, ops[2], va, l)) return false;
            em.fmt("ins v18.d[0], v16.d[%u]", (imm >> (l * 2 + 0)) & 1u);
            em.fmt("ins v18.d[1], v17.d[%u]", (imm >> (l * 2 + 1)) & 1u);
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VPERMILPD) {
        int dst = em.xmm_index(ops[0].reg.value);
        if (ops[2].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            uint8_t imm = static_cast<uint8_t>(ops[2].imm.value.u);
            for (int l = 0; l < lanes; ++l) {
                if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
                em.fmt("ins v18.d[0], v16.d[%u]", (imm >> (l * 2 + 0)) & 1u);
                em.fmt("ins v18.d[1], v16.d[%u]", (imm >> (l * 2 + 1)) & 1u);
                store_vec128(st, dst, 18, l, vex && !is_256);
            }
        } else {
            for (int l = 0; l < lanes; ++l) {
                if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
                if (!load_vec128(st, 17, insn, ops[2], va, l)) return false;
                // bit 1 of each 64-bit control element selects lane 0 or 1 (without clobbering NZCV!)
                em.line("umov x16, v16.d[0]");
                em.line("umov x17, v16.d[1]");
                std::string p0 = st.next_local_label("pm0");
                std::string p1 = st.next_local_label("pm1");
                em.line("umov x19, v17.d[0]");
                em.line("mov x20, x16");
                em.fmt("tbz x19, #1, %s", p0.c_str());
                em.line("mov x20, x17");
                em.label(p0);
                em.line("ins v18.d[0], x20");
                em.line("umov x19, v17.d[1]");
                em.line("mov x20, x16");
                em.fmt("tbz x19, #1, %s", p1.c_str());
                em.line("mov x20, x17");
                em.label(p1);
                em.line("ins v18.d[1], x20");
                store_vec128(st, dst, 18, l, vex && !is_256);
            }
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VPSHUFB) {
        // ARM64 `tbl` zeroes lanes where index >= 16! In x86 pshufb, bit 7=1 zeroes lane, else index & 0x0f!
        int dst = em.xmm_index(ops[0].reg.value);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            if (!load_vec128(st, 17, insn, ops[2], va, l)) return false;
            em.line("movi v19.16b, #0x8f"); // keep bit 7 (zero-flag >= 128) and low 4 bits (0..15)!
            em.line("and v17.16b, v17.16b, v19.16b");
            em.line("tbl v18.16b, {v16.16b}, v17.16b");
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VPALIGNR) {
        int dst = em.xmm_index(ops[0].reg.value);
        uint8_t imm = static_cast<uint8_t>(ops[3].imm.value.u);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            if (!load_vec128(st, 17, insn, ops[2], va, l)) return false;
            if (imm == 0) em.line("mov v18.16b, v17.16b");
            else if (imm < 16) em.fmt("ext v18.16b, v17.16b, v16.16b, #%u", imm);
            else if (imm == 16) em.line("mov v18.16b, v16.16b");
            else if (imm < 32) { em.line("movi v19.16b, #0"); em.fmt("ext v18.16b, v16.16b, v19.16b, #%u", imm - 16u); }
            else em.line("movi v18.16b, #0");
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }

    // Unpacks: VUNPCKLPS/HPS/LPD/HPD, VPUNPCKLBW/WD/DQ/QDQ/HBW/HWD/HDQ/HQDQ
    if (mn == ZYDIS_MNEMONIC_VUNPCKLPS || mn == ZYDIS_MNEMONIC_VUNPCKHPS ||
        mn == ZYDIS_MNEMONIC_VUNPCKLPD || mn == ZYDIS_MNEMONIC_VUNPCKHPD ||
        mn == ZYDIS_MNEMONIC_VPUNPCKLBW || mn == ZYDIS_MNEMONIC_VPUNPCKHBW ||
        mn == ZYDIS_MNEMONIC_VPUNPCKLWD || mn == ZYDIS_MNEMONIC_VPUNPCKHWD ||
        mn == ZYDIS_MNEMONIC_VPUNPCKLDQ || mn == ZYDIS_MNEMONIC_VPUNPCKHDQ ||
        mn == ZYDIS_MNEMONIC_VPUNPCKLQDQ || mn == ZYDIS_MNEMONIC_VPUNPCKHQDQ) {
        int dst = em.xmm_index(ops[0].reg.value);
        bool hi = (mn == ZYDIS_MNEMONIC_VUNPCKHPS || mn == ZYDIS_MNEMONIC_VUNPCKHPD ||
                   mn == ZYDIS_MNEMONIC_VPUNPCKHBW || mn == ZYDIS_MNEMONIC_VPUNPCKHWD ||
                   mn == ZYDIS_MNEMONIC_VPUNPCKHDQ || mn == ZYDIS_MNEMONIC_VPUNPCKHQDQ);
        const char* arr = "4s";
        if (mn == ZYDIS_MNEMONIC_VPUNPCKLBW || mn == ZYDIS_MNEMONIC_VPUNPCKHBW) arr = "16b";
        else if (mn == ZYDIS_MNEMONIC_VPUNPCKLWD || mn == ZYDIS_MNEMONIC_VPUNPCKHWD) arr = "8h";
        else if (mn == ZYDIS_MNEMONIC_VUNPCKLPD || mn == ZYDIS_MNEMONIC_VUNPCKHPD ||
                 mn == ZYDIS_MNEMONIC_VPUNPCKLQDQ || mn == ZYDIS_MNEMONIC_VPUNPCKHQDQ) arr = "2d";
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            if (!load_vec128(st, 17, insn, ops[2], va, l)) return false;
            em.fmt("%s v18.%s, v16.%s, v17.%s", hi ? "zip2" : "zip1", arr, arr, arr);
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }

    // VINSERTPS / VEXTRACTPS
    if (mn == ZYDIS_MNEMONIC_VINSERTPS) {
        int dst = em.xmm_index(ops[0].reg.value);
        int s1 = em.xmm_index(ops[1].reg.value);
        uint8_t imm = static_cast<uint8_t>(ops[3].imm.value.u);
        uint8_t src_sel = (imm >> 6) & 3u;
        uint8_t dst_sel = (imm >> 4) & 3u;
        uint8_t zmask = imm & 0x0fu;
        em.fmt("mov v18.16b, v%d.16b", s1);
        if (ops[2].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!em.compute_ea("x24", insn, ops[2], va)) return false;
            em.line("ldr s17, [x24]");
            em.fmt("ins v18.s[%u], v17.s[0]", dst_sel);
        } else {
            int s2 = em.xmm_index(ops[2].reg.value);
            em.fmt("ins v18.s[%u], v%d.s[%u]", dst_sel, s2, src_sel);
        }
        if (zmask) {
            em.line("movi v19.4s, #0");
            for (int i = 0; i < 4; ++i) if (zmask & (1u << i)) em.fmt("ins v18.s[%d], v19.s[0]", i);
        }
        store_vec128(st, dst, 18, 0, true);
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VEXTRACTPS) {
        int src = em.xmm_index(ops[1].reg.value);
        uint8_t idx = static_cast<uint8_t>(ops[2].imm.value.u & 3u);
        em.fmt("umov w16, v%d.s[%u]", src, idx);
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    // VPINSRB/W/D/Q & VPEXTRB/W/D/Q (+ legacy PEXTRW)
    if (mn == ZYDIS_MNEMONIC_VPINSRB || mn == ZYDIS_MNEMONIC_VPINSRW ||
        mn == ZYDIS_MNEMONIC_VPINSRD || mn == ZYDIS_MNEMONIC_VPINSRQ) {
        int dst = em.xmm_index(ops[0].reg.value);
        int s1 = em.xmm_index(ops[1].reg.value);
        if (!em.load_operand("x16", "w16", insn, ops[2], va)) return false;
        uint8_t imm = static_cast<uint8_t>(ops[3].imm.value.u);
        em.fmt("mov v18.16b, v%d.16b", s1);
        if (mn == ZYDIS_MNEMONIC_VPINSRB) em.fmt("ins v18.b[%u], w16", imm & 15u);
        else if (mn == ZYDIS_MNEMONIC_VPINSRW) em.fmt("ins v18.h[%u], w16", imm & 7u);
        else if (mn == ZYDIS_MNEMONIC_VPINSRD) em.fmt("ins v18.s[%u], w16", imm & 3u);
        else em.fmt("ins v18.d[%u], x16", imm & 1u);
        store_vec128(st, dst, 18, 0, true);
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VPEXTRB || mn == ZYDIS_MNEMONIC_VPEXTRW || mn == ZYDIS_MNEMONIC_PEXTRW ||
        mn == ZYDIS_MNEMONIC_VPEXTRD || mn == ZYDIS_MNEMONIC_VPEXTRQ) {
        int src = em.xmm_index(ops[1].reg.value);
        uint8_t imm = static_cast<uint8_t>(ops[2].imm.value.u);
        if (mn == ZYDIS_MNEMONIC_VPEXTRB) em.fmt("umov w16, v%d.b[%u]", src, imm & 15u);
        else if (mn == ZYDIS_MNEMONIC_VPEXTRW || mn == ZYDIS_MNEMONIC_PEXTRW) em.fmt("umov w16, v%d.h[%u]", src, imm & 7u);
        else if (mn == ZYDIS_MNEMONIC_VPEXTRD) em.fmt("umov w16, v%d.s[%u]", src, imm & 3u);
        else em.fmt("umov x16, v%d.d[%u]", src, imm & 1u);
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    // Blends: VBLENDPS, VBLENDPD, VPBLENDW, VBLENDVPS, VBLENDVPD, VPBLENDVB
    if (mn == ZYDIS_MNEMONIC_VBLENDPS || mn == ZYDIS_MNEMONIC_VBLENDPD || mn == ZYDIS_MNEMONIC_VPBLENDW) {
        int dst = em.xmm_index(ops[0].reg.value);
        uint8_t imm = static_cast<uint8_t>(ops[3].imm.value.u);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            if (!load_vec128(st, 17, insn, ops[2], va, l)) return false;
            em.line("mov v18.16b, v16.16b");
            if (mn == ZYDIS_MNEMONIC_VBLENDPS) {
                for (int i = 0; i < 4; ++i) if (imm & (1u << (l * 4 + i))) em.fmt("ins v18.s[%d], v17.s[%d]", i, i);
            } else if (mn == ZYDIS_MNEMONIC_VBLENDPD) {
                for (int i = 0; i < 2; ++i) if (imm & (1u << (l * 2 + i))) em.fmt("ins v18.d[%d], v17.d[%d]", i, i);
            } else {
                for (int i = 0; i < 8; ++i) if (imm & (1u << i)) em.fmt("ins v18.h[%d], v17.h[%d]", i, i);
            }
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_VBLENDVPS || mn == ZYDIS_MNEMONIC_VBLENDVPD || mn == ZYDIS_MNEMONIC_VPBLENDVB) {
        int dst = em.xmm_index(ops[0].reg.value);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            if (!load_vec128(st, 17, insn, ops[2], va, l)) return false;
            if (!load_vec128(st, 18, insn, ops[3], va, l)) return false; // mask
            // Expand MSB of each element to full lane mask via cmlt #0!
            if (mn == ZYDIS_MNEMONIC_VBLENDVPS) em.line("cmlt v18.4s, v18.4s, #0");
            else if (mn == ZYDIS_MNEMONIC_VBLENDVPD) em.line("cmlt v18.2d, v18.2d, #0");
            else em.line("cmlt v18.16b, v18.16b, #0");
            em.line("bsl v18.16b, v17.16b, v16.16b"); // mask==1 -> src2 (v17), mask==0 -> src1 (v16)
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }

    // VMOVMSKPS / VMOVMSKPD
    if (mn == ZYDIS_MNEMONIC_VMOVMSKPS || mn == ZYDIS_MNEMONIC_VMOVMSKPD) {
        bool is_d = (mn == ZYDIS_MNEMONIC_VMOVMSKPD);
        em.line("mov w16, wzr");
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            int cnt = is_d ? 2 : 4;
            for (int i = 0; i < cnt; ++i) {
                if (is_d) {
                    em.fmt("umov x17, v16.d[%d]", i);
                    em.line("lsr x17, x17, #63");
                } else {
                    em.fmt("umov w17, v16.s[%d]", i);
                    em.line("lsr w17, w17, #31");
                }
                em.fmt("orr w16, w16, w17, lsl #%d", l * cnt + i);
            }
        }
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    // VPTEST (sets ZF = ((src1 & src2) == 0), CF = ((~src1 & src2) == 0), OF=SF=PF=0)
    if (mn == ZYDIS_MNEMONIC_VPTEST) {
        em.line("movi v20.16b, #0"); // accum for (s1 & s2)
        em.line("movi v21.16b, #0"); // accum for (~s1 & s2)
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[0], va, l)) return false;
            if (!load_vec128(st, 17, insn, ops[1], va, l)) return false;
            em.line("and v18.16b, v16.16b, v17.16b");
            em.line("bic v19.16b, v17.16b, v16.16b");
            em.line("orr v20.16b, v20.16b, v18.16b");
            em.line("orr v21.16b, v21.16b, v19.16b");
        }
        em.line("umov x16, v20.d[0]"); em.line("umov x17, v20.d[1]"); em.line("orr x16, x16, x17");
        em.line("cmp x16, #0"); em.line("cset x19, eq"); // ZF
        em.line("umov x16, v21.d[0]"); em.line("umov x17, v21.d[1]"); em.line("orr x16, x16, x17");
        em.line("cmp x16, #0"); em.line("cset x20, eq"); // CF (Direct)
        em.line("lsl x21, x19, #30");
        em.line("orr x21, x21, x20, lsl #29");
        em.line("msr nzcv, x21");
        st.cf_mode = CfMode::Direct;
        return true;
    }

    // VMASKMOVDQU (conditional byte store to [RDI] where MSB of mask byte == 1)
    if (mn == ZYDIS_MNEMONIC_VMASKMOVDQU) {
        if (!load_vec128(st, 16, insn, ops[0], va, 0)) return false; // src
        if (!load_vec128(st, 17, insn, ops[1], va, 0)) return false; // mask
        for (int i = 0; i < 16; ++i) {
            std::string sk = st.next_local_label("mm_sk");
            em.fmt("smov w19, v17.b[%d]", i);
            em.fmt("tbz w19, #7, %s", sk.c_str());
            em.fmt("umov w20, v16.b[%d]", i);
            em.fmt("strb w20, [x7, #%d]", i);
            em.label(sk);
        }
        return true;
    }

    // ------------------------------------------------------------------
    // 6. Conversions (Scalar & Packed FP <-> Int, F32 <-> F64)
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_VCVTSI2SS || mn == ZYDIS_MNEMONIC_CVTSI2SS ||
        mn == ZYDIS_MNEMONIC_VCVTSI2SD || mn == ZYDIS_MNEMONIC_CVTSI2SD) {
        bool is_d = (mn == ZYDIS_MNEMONIC_VCVTSI2SD || mn == ZYDIS_MNEMONIC_CVTSI2SD);
        char fc = is_d ? 'd' : 's';
        int dst = em.xmm_index(ops[0].reg.value);
        int s1_r = vex ? em.xmm_index(ops[1].reg.value) : dst;
        const auto& src_op = vex ? ops[2] : ops[1];
        if (!em.load_operand("x16", "w16", insn, src_op, va)) return false;
        if (src_op.size == 64) em.fmt("scvtf %c16, x16", fc);
        else em.fmt("scvtf %c16, w16", fc);
        if (dst != s1_r) em.fmt("mov v%d.16b, v%d.16b", dst, s1_r);
        em.fmt("ins v%d.%c[0], v16.%c[0]", dst, fc, fc);
        if (vex) clear_ymm_hi(st, dst);
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_VCVTTSS2SI || mn == ZYDIS_MNEMONIC_VCVTSS2SI || mn == ZYDIS_MNEMONIC_CVTSS2SI ||
        mn == ZYDIS_MNEMONIC_VCVTTSD2SI || mn == ZYDIS_MNEMONIC_VCVTSD2SI || mn == ZYDIS_MNEMONIC_CVTSD2SI) {
        bool is_d = (mn == ZYDIS_MNEMONIC_VCVTTSD2SI || mn == ZYDIS_MNEMONIC_VCVTSD2SI || mn == ZYDIS_MNEMONIC_CVTSD2SI);
        bool is_trunc = (mn == ZYDIS_MNEMONIC_VCVTTSS2SI || mn == ZYDIS_MNEMONIC_VCVTTSD2SI);
        if (!load_scalar_fp(st, 16, insn, ops[1], va, is_d)) return false;
        const char* cvt = is_trunc ? "fcvtzs" : "fcvtns";
        // Exact x86 indefinite-integer (INT_MIN / INT64_MIN) on NaN or >= 2^(bits-1), preserving NZCV!
        em.line("mrs x20, nzcv");
        if (ops[0].size == 64) {
            em.fmt("%s x16, %c16", cvt, is_d ? 'd' : 's');
            if (is_d) {
                em.mov_imm64("x19", 0x43e0000000000000ULL); // 2^63 as f64
                em.line("fmov d17, x19");
                em.line("fcmp d16, d17");
            } else {
                em.mov_imm32("w19", 0x5f000000u); // 2^63 as f32
                em.line("fmov s17, w19");
                em.line("fcmp s16, s17");
            }
            em.mov_imm64("x19", 0x8000000000000000ULL);
            em.line("csel x16, x16, x19, mi");
        } else {
            em.fmt("%s w16, %c16", cvt, is_d ? 'd' : 's');
            if (is_d) {
                em.mov_imm64("x19", 0x41e0000000000000ULL); // 2^31 as f64
                em.line("fmov d17, x19");
                em.line("fcmp d16, d17");
            } else {
                em.mov_imm32("w19", 0x4f000000u); // 2^31 as f32
                em.line("fmov s17, w19");
                em.line("fcmp s16, s17");
            }
            em.mov_imm32("w19", 0x80000000u);
            em.line("csel w16, w16, w19, mi");
        }
        em.line("msr nzcv, x20");
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    if (mn == ZYDIS_MNEMONIC_VCVTSS2SD || mn == ZYDIS_MNEMONIC_VCVTSD2SS) {
        bool s2d = (mn == ZYDIS_MNEMONIC_VCVTSS2SD);
        int dst = em.xmm_index(ops[0].reg.value);
        int s1_r = em.xmm_index(ops[1].reg.value);
        if (!load_scalar_fp(st, 17, insn, ops[2], va, !s2d)) return false;
        if (s2d) em.line("fcvt d16, s17"); else em.line("fcvt s16, d17");
        if (dst != s1_r) em.fmt("mov v%d.16b, v%d.16b", dst, s1_r);
        em.fmt("ins v%d.%c[0], v16.%c[0]", dst, s2d ? 'd' : 's', s2d ? 'd' : 's');
        clear_ymm_hi(st, dst);
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_VCVTDQ2PS || mn == ZYDIS_MNEMONIC_VCVTTPS2DQ || mn == ZYDIS_MNEMONIC_VCVTPS2DQ) {
        int dst = em.xmm_index(ops[0].reg.value);
        const char* op = (mn == ZYDIS_MNEMONIC_VCVTDQ2PS) ? "scvtf" : (mn == ZYDIS_MNEMONIC_VCVTTPS2DQ ? "fcvtzs" : "fcvtns");
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            em.fmt("%s v18.4s, v16.4s", op);
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_VCVTPS2PD || mn == ZYDIS_MNEMONIC_VCVTDQ2PD) {
        int dst = em.xmm_index(ops[0].reg.value);
        bool from_i32 = (mn == ZYDIS_MNEMONIC_VCVTDQ2PD);
        if (!is_256) {
            if (ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                if (!em.compute_ea("x24", insn, ops[1], va)) return false;
                em.line("ldr d16, [x24]");
            } else {
                em.fmt("fmov d16, d%d", em.xmm_index(ops[1].reg.value));
            }
            if (from_i32) { em.line("sxtl v18.2d, v16.2s"); em.line("scvtf v18.2d, v18.2d"); }
            else em.line("fcvtl v18.2d, v16.2s");
            store_vec128(st, dst, 18, 0, true);
        } else {
            if (!load_vec128(st, 16, insn, ops[1], va, 0)) return false;
            if (from_i32) {
                em.line("sxtl v18.2d, v16.2s"); em.line("scvtf v18.2d, v18.2d");
                em.line("sxtl2 v19.2d, v16.4s"); em.line("scvtf v19.2d, v19.2d");
            } else {
                em.line("fcvtl v18.2d, v16.2s");
                em.line("fcvtl2 v19.2d, v16.4s");
            }
            store_vec128(st, dst, 18, 0, false);
            store_vec128(st, dst, 19, 1, false);
        }
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_VCVTPD2PS || mn == ZYDIS_MNEMONIC_VCVTTPD2DQ) {
        int dst = em.xmm_index(ops[0].reg.value);
        bool to_i32 = (mn == ZYDIS_MNEMONIC_VCVTTPD2DQ);
        if (!is_256) {
            if (!load_vec128(st, 16, insn, ops[1], va, 0)) return false;
            if (to_i32) { em.line("fcvtzs v16.2d, v16.2d"); em.line("xtn v18.2s, v16.2d"); }
            else em.line("fcvtn v18.2s, v16.2d");
            em.line("fmov d18, d18"); // zero upper 64 bits
            store_vec128(st, dst, 18, 0, true);
        } else {
            if (!load_vec128(st, 16, insn, ops[1], va, 0)) return false;
            if (!load_vec128(st, 17, insn, ops[1], va, 1)) return false;
            if (to_i32) {
                em.line("fcvtzs v16.2d, v16.2d"); em.line("xtn v18.2s, v16.2d");
                em.line("fcvtzs v17.2d, v17.2d"); em.line("xtn2 v18.4s, v17.2d");
            } else {
                em.line("fcvtn v18.2s, v16.2d");
                em.line("fcvtn2 v18.4s, v17.2d");
            }
            store_vec128(st, dst, 18, 0, true);
        }
        return true;
    }

    // ------------------------------------------------------------------
    // 7. Integer SIMD (VPAND/OR/XOR, VPADD/SUB/MUL, Shifts, Compares, Min/Max, Pack, Extend)
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_VPAND || mn == ZYDIS_MNEMONIC_VPANDN ||
        mn == ZYDIS_MNEMONIC_VPOR  || mn == ZYDIS_MNEMONIC_VPXOR ||
        mn == ZYDIS_MNEMONIC_VPADDB || mn == ZYDIS_MNEMONIC_VPADDW || mn == ZYDIS_MNEMONIC_PADDW ||
        mn == ZYDIS_MNEMONIC_VPADDD || mn == ZYDIS_MNEMONIC_VPADDQ || mn == ZYDIS_MNEMONIC_VPADDUSW ||
        mn == ZYDIS_MNEMONIC_VPSUBB || mn == ZYDIS_MNEMONIC_VPSUBW || mn == ZYDIS_MNEMONIC_PSUBW ||
        mn == ZYDIS_MNEMONIC_VPSUBD || mn == ZYDIS_MNEMONIC_VPSUBQ ||
        mn == ZYDIS_MNEMONIC_VPMULLD || mn == ZYDIS_MNEMONIC_VPMULUDQ ||
        mn == ZYDIS_MNEMONIC_VPCMPEQB || mn == ZYDIS_MNEMONIC_VPCMPEQW ||
        mn == ZYDIS_MNEMONIC_VPCMPEQD || mn == ZYDIS_MNEMONIC_VPCMPEQQ ||
        mn == ZYDIS_MNEMONIC_VPCMPGTW || mn == ZYDIS_MNEMONIC_VPCMPGTD || mn == ZYDIS_MNEMONIC_VPCMPGTQ ||
        mn == ZYDIS_MNEMONIC_VPMAXSD || mn == ZYDIS_MNEMONIC_VPMINSD ||
        mn == ZYDIS_MNEMONIC_VPMAXUD || mn == ZYDIS_MNEMONIC_VPMINUD ||
        mn == ZYDIS_MNEMONIC_VPHADDD || mn == ZYDIS_MNEMONIC_VPSADBW ||
        mn == ZYDIS_MNEMONIC_VPACKSSDW || mn == ZYDIS_MNEMONIC_VPACKUSWB ||
        mn == ZYDIS_MNEMONIC_VPSIGND) {
        int dst; const ZydisDecodedOperand *s1, *s2;
        split_binop_ops(insn, ops, dst, s1, s2);
        if (mn == ZYDIS_MNEMONIC_VPXOR && s1->type == ZYDIS_OPERAND_TYPE_REGISTER &&
            s2->type == ZYDIS_OPERAND_TYPE_REGISTER && s1->reg.value == s2->reg.value) {
            em.fmt("movi v%d.16b, #0", dst);
            clear_ymm_hi(st, dst);
            return true;
        }
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, *s1, va, l)) return false;
            if (!load_vec128(st, 17, insn, *s2, va, l)) return false;
            switch (mn) {
            case ZYDIS_MNEMONIC_VPAND:    em.line("and v18.16b, v16.16b, v17.16b"); break;
            case ZYDIS_MNEMONIC_VPANDN:   em.line("bic v18.16b, v17.16b, v16.16b"); break;
            case ZYDIS_MNEMONIC_VPOR:     em.line("orr v18.16b, v16.16b, v17.16b"); break;
            case ZYDIS_MNEMONIC_VPXOR:    em.line("eor v18.16b, v16.16b, v17.16b"); break;
            case ZYDIS_MNEMONIC_VPADDB:   em.line("add v18.16b, v16.16b, v17.16b"); break;
            case ZYDIS_MNEMONIC_VPADDW:   case ZYDIS_MNEMONIC_PADDW: em.line("add v18.8h, v16.8h, v17.8h"); break;
            case ZYDIS_MNEMONIC_VPADDD:   em.line("add v18.4s, v16.4s, v17.4s"); break;
            case ZYDIS_MNEMONIC_VPADDQ:   em.line("add v18.2d, v16.2d, v17.2d"); break;
            case ZYDIS_MNEMONIC_VPADDUSW: em.line("uqadd v18.8h, v16.8h, v17.8h"); break;
            case ZYDIS_MNEMONIC_VPSUBB:   em.line("sub v18.16b, v16.16b, v17.16b"); break;
            case ZYDIS_MNEMONIC_VPSUBW:   case ZYDIS_MNEMONIC_PSUBW: em.line("sub v18.8h, v16.8h, v17.8h"); break;
            case ZYDIS_MNEMONIC_VPSUBD:   em.line("sub v18.4s, v16.4s, v17.4s"); break;
            case ZYDIS_MNEMONIC_VPSUBQ:   em.line("sub v18.2d, v16.2d, v17.2d"); break;
            case ZYDIS_MNEMONIC_VPMULLD:  em.line("mul v18.4s, v16.4s, v17.4s"); break;
            case ZYDIS_MNEMONIC_VPMULUDQ:
                em.line("uzp1 v16.4s, v16.4s, v16.4s");
                em.line("uzp1 v17.4s, v17.4s, v17.4s");
                em.line("umull v18.2d, v16.2s, v17.2s");
                break;
            case ZYDIS_MNEMONIC_VPCMPEQB: em.line("cmeq v18.16b, v16.16b, v17.16b"); break;
            case ZYDIS_MNEMONIC_VPCMPEQW: em.line("cmeq v18.8h, v16.8h, v17.8h"); break;
            case ZYDIS_MNEMONIC_VPCMPEQD: em.line("cmeq v18.4s, v16.4s, v17.4s"); break;
            case ZYDIS_MNEMONIC_VPCMPEQQ: em.line("cmeq v18.2d, v16.2d, v17.2d"); break;
            case ZYDIS_MNEMONIC_VPCMPGTW: em.line("cmgt v18.8h, v16.8h, v17.8h"); break;
            case ZYDIS_MNEMONIC_VPCMPGTD: em.line("cmgt v18.4s, v16.4s, v17.4s"); break;
            case ZYDIS_MNEMONIC_VPCMPGTQ: em.line("cmgt v18.2d, v16.2d, v17.2d"); break;
            case ZYDIS_MNEMONIC_VPMAXSD:  em.line("smax v18.4s, v16.4s, v17.4s"); break;
            case ZYDIS_MNEMONIC_VPMINSD:  em.line("smin v18.4s, v16.4s, v17.4s"); break;
            case ZYDIS_MNEMONIC_VPMAXUD:  em.line("umax v18.4s, v16.4s, v17.4s"); break;
            case ZYDIS_MNEMONIC_VPMINUD:  em.line("umin v18.4s, v16.4s, v17.4s"); break;
            case ZYDIS_MNEMONIC_VPHADDD:  em.line("addp v18.4s, v16.4s, v17.4s"); break;
            case ZYDIS_MNEMONIC_VPSADBW:
                em.line("uabd v19.16b, v16.16b, v17.16b");
                em.line("uaddlp v19.8h, v19.16b");
                em.line("uaddlp v19.4s, v19.8h");
                em.line("uaddlp v18.2d, v19.4s");
                break;
            case ZYDIS_MNEMONIC_VPACKSSDW:
                em.line("sqxtn v18.4h, v16.4s");
                em.line("sqxtn2 v18.8h, v17.4s");
                break;
            case ZYDIS_MNEMONIC_VPACKUSWB:
                em.line("sqxtun v18.8b, v16.8h");
                em.line("sqxtun2 v18.16b, v17.8h");
                break;
            case ZYDIS_MNEMONIC_VPSIGND:
                em.line("cmgt v19.4s, v17.4s, #0"); // pos mask
                em.line("cmlt v20.4s, v17.4s, #0"); // neg mask
                em.line("neg v21.4s, v16.4s");
                em.line("and v18.16b, v16.16b, v19.16b");
                em.line("and v21.16b, v21.16b, v20.16b");
                em.line("orr v18.16b, v18.16b, v21.16b");
                break;
            default: break;
            }
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_VPABSD) {
        int dst = em.xmm_index(ops[0].reg.value);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            em.line("abs v18.4s, v16.4s");
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }

    // Byte shifts: VPSLLDQ / VPSRLDQ
    if (mn == ZYDIS_MNEMONIC_VPSLLDQ || mn == ZYDIS_MNEMONIC_VPSRLDQ) {
        int dst = em.xmm_index(ops[0].reg.value);
        uint32_t cnt = static_cast<uint32_t>(ops[2].imm.value.u);
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            if (cnt == 0) em.line("mov v18.16b, v16.16b");
            else if (cnt >= 16) em.line("movi v18.16b, #0");
            else {
                em.line("movi v19.16b, #0");
                if (mn == ZYDIS_MNEMONIC_VPSLLDQ) em.fmt("ext v18.16b, v19.16b, v16.16b, #%u", 16u - cnt);
                else em.fmt("ext v18.16b, v16.16b, v19.16b, #%u", cnt);
            }
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }

    // Element shifts: VPSLLW/D/Q, VPSRLW/D/Q, VPSRAW/D (both immediate and XMM/mem count!)
    if (mn == ZYDIS_MNEMONIC_VPSLLW || mn == ZYDIS_MNEMONIC_VPSLLD || mn == ZYDIS_MNEMONIC_VPSLLQ ||
        mn == ZYDIS_MNEMONIC_VPSRLW || mn == ZYDIS_MNEMONIC_VPSRLD || mn == ZYDIS_MNEMONIC_VPSRLQ ||
        mn == ZYDIS_MNEMONIC_VPSRAW || mn == ZYDIS_MNEMONIC_VPSRAD) {
        int dst = em.xmm_index(ops[0].reg.value);
        int ebits = (mn == ZYDIS_MNEMONIC_VPSLLW || mn == ZYDIS_MNEMONIC_VPSRLW || mn == ZYDIS_MNEMONIC_VPSRAW) ? 16 :
                    (mn == ZYDIS_MNEMONIC_VPSLLQ || mn == ZYDIS_MNEMONIC_VPSRLQ) ? 64 : 32;
        const char* arr = (ebits == 16) ? "8h" : (ebits == 64 ? "2d" : "4s");
        bool is_left = (mn == ZYDIS_MNEMONIC_VPSLLW || mn == ZYDIS_MNEMONIC_VPSLLD || mn == ZYDIS_MNEMONIC_VPSLLQ);
        bool is_arith = (mn == ZYDIS_MNEMONIC_VPSRAW || mn == ZYDIS_MNEMONIC_VPSRAD);

        if (ops[2].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            uint32_t cnt = static_cast<uint32_t>(ops[2].imm.value.u);
            for (int l = 0; l < lanes; ++l) {
                if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
                if (cnt == 0) {
                    em.line("mov v18.16b, v16.16b");
                } else if (cnt >= static_cast<uint32_t>(ebits)) {
                    if (is_arith) em.fmt("sshr v18.%s, v16.%s, #%d", arr, arr, ebits - 1);
                    else em.line("movi v18.16b, #0");
                } else {
                    if (is_left) em.fmt("shl v18.%s, v16.%s, #%u", arr, arr, cnt);
                    else if (is_arith) em.fmt("sshr v18.%s, v16.%s, #%u", arr, arr, cnt);
                    else em.fmt("ushr v18.%s, v16.%s, #%u", arr, arr, cnt);
                }
                store_vec128(st, dst, 18, l, vex && !is_256);
            }
            return true;
        }
        // Register/memory 64-bit shift count in ops[2] (preserve NZCV!)
        if (!load_scalar_fp(st, 19, insn, ops[2], va, true)) return false;
        em.line("fmov x16, d19");
        // Clamp count to [0, ebits] (or [0, ebits-1] for arithmetic)
        em.line("mrs x20, nzcv");
        em.fmt("mov x17, #%d", is_arith ? (ebits - 1) : ebits);
        em.line("cmp x16, x17");
        em.line("csel x16, x17, x16, hi");
        em.line("msr nzcv, x20");
        if (!is_left) em.line("neg x16, x16"); // ARM64 ushl/sshl uses negative count for right shift!
        if (ebits == 64) em.line("dup v19.2d, x16");
        else if (ebits == 32) em.line("dup v19.4s, w16");
        else em.line("dup v19.8h, w16");
        for (int l = 0; l < lanes; ++l) {
            if (!load_vec128(st, 16, insn, ops[1], va, l)) return false;
            em.fmt("%s v18.%s, v16.%s, v19.%s", is_arith ? "sshl" : "ushl", arr, arr, arr);
            store_vec128(st, dst, 18, l, vex && !is_256);
        }
        return true;
    }

    // Zero/Sign-extend vector loads: VPMOVZX* / VPMOVSX*
    if (mn == ZYDIS_MNEMONIC_VPMOVZXBW || mn == ZYDIS_MNEMONIC_VPMOVZXBD || mn == ZYDIS_MNEMONIC_VPMOVZXBQ ||
        mn == ZYDIS_MNEMONIC_VPMOVZXWD || mn == ZYDIS_MNEMONIC_VPMOVZXWQ || mn == ZYDIS_MNEMONIC_VPMOVZXDQ ||
        mn == ZYDIS_MNEMONIC_VPMOVSXBW || mn == ZYDIS_MNEMONIC_VPMOVSXBD || mn == ZYDIS_MNEMONIC_VPMOVSXBQ ||
        mn == ZYDIS_MNEMONIC_VPMOVSXWD || mn == ZYDIS_MNEMONIC_VPMOVSXWQ || mn == ZYDIS_MNEMONIC_VPMOVSXDQ) {
        int dst = em.xmm_index(ops[0].reg.value);
        bool is_s = (mn == ZYDIS_MNEMONIC_VPMOVSXBW || mn == ZYDIS_MNEMONIC_VPMOVSXBD || mn == ZYDIS_MNEMONIC_VPMOVSXBQ ||
                     mn == ZYDIS_MNEMONIC_VPMOVSXWD || mn == ZYDIS_MNEMONIC_VPMOVSXWQ || mn == ZYDIS_MNEMONIC_VPMOVSXDQ);
        const char* pfx = is_s ? "sxtl" : "uxtl";
        // Load source bytes (may be 2, 4, or 8 bytes from memory, or low bytes of XMM)
        if (ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!em.compute_ea("x24", insn, ops[1], va)) return false;
            if (ops[1].size == 16) { em.line("ldrh w16, [x24]"); em.line("fmov s16, w16"); }
            else if (ops[1].size == 32) em.line("ldr s16, [x24]");
            else em.line("ldr d16, [x24]");
        } else {
            int s = em.xmm_index(ops[1].reg.value);
            em.fmt("mov v16.16b, v%d.16b", s);
        }
        switch (mn) {
        case ZYDIS_MNEMONIC_VPMOVZXBW: case ZYDIS_MNEMONIC_VPMOVSXBW:
            em.fmt("%s v18.8h, v16.8b", pfx); break;
        case ZYDIS_MNEMONIC_VPMOVZXBD: case ZYDIS_MNEMONIC_VPMOVSXBD:
            em.fmt("%s v16.8h, v16.8b", pfx); em.fmt("%s v18.4s, v16.4h", pfx); break;
        case ZYDIS_MNEMONIC_VPMOVZXBQ: case ZYDIS_MNEMONIC_VPMOVSXBQ:
            em.fmt("%s v16.8h, v16.8b", pfx); em.fmt("%s v16.4s, v16.4h", pfx); em.fmt("%s v18.2d, v16.2s", pfx); break;
        case ZYDIS_MNEMONIC_VPMOVZXWD: case ZYDIS_MNEMONIC_VPMOVSXWD:
            em.fmt("%s v18.4s, v16.4h", pfx); break;
        case ZYDIS_MNEMONIC_VPMOVZXWQ: case ZYDIS_MNEMONIC_VPMOVSXWQ:
            em.fmt("%s v16.4s, v16.4h", pfx); em.fmt("%s v18.2d, v16.2s", pfx); break;
        case ZYDIS_MNEMONIC_VPMOVZXDQ: case ZYDIS_MNEMONIC_VPMOVSXDQ:
            em.fmt("%s v18.2d, v16.2s", pfx); break;
        default: break;
        }
        store_vec128(st, dst, 18, 0, true);
        return true;
    }

    return false;
}

} // namespace ds2recomp
