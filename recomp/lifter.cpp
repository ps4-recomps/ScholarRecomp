#include "lifter.h"
#include "arm64_asm.h"
#include "runtime/aot_bundle.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace ds2recomp {

namespace {

constexpr int kCtxDfOff = 0x2AC;
constexpr int kCtxPfOff = 0x2B0;

struct LiftedInsn {
    uint64_t va = 0;
    uint8_t len = 0;
    ZydisDecodedInstruction insn;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    bool flags_live_after = true;
    bool cf_live_after = true;
    bool pf_live_after = true;
};

struct SwitchTableInfo {
    uint64_t jmp_va = 0;
    uint64_t load_va = 0;
    ZydisRegister index_reg = ZYDIS_REGISTER_NONE;
    uint64_t table_va = 0;
    std::vector<uint64_t> targets;
};

ZydisRegister canonical_gpr64(ZydisRegister r) {
    if (r >= ZYDIS_REGISTER_RAX && r <= ZYDIS_REGISTER_R15) return r;
    if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_R15D) {
        return static_cast<ZydisRegister>(ZYDIS_REGISTER_RAX + (r - ZYDIS_REGISTER_EAX));
    }
    return ZYDIS_REGISTER_NONE;
}

bool is_ymm_operand(const ZydisDecodedOperand& op) {
    return op.type == ZYDIS_OPERAND_TYPE_REGISTER &&
           op.reg.value >= ZYDIS_REGISTER_YMM0 && op.reg.value <= ZYDIS_REGISTER_YMM15;
}

// Emit 8-bit/16-bit parity flag update for low byte of `src_w` into ctx->pf (only when pf_live is true!)
void emit_update_pf(FuncLiftState& st, const char* src_w) {
    if (!st.pf_live) return;
    auto& em = st.em;
    // PF = 1 iff popcount(low8) is EVEN.
    // Fast bit-fold without touching NZCV:
    //   t = x ^ (x >> 4); t ^= (t >> 2); t ^= (t >> 1); pf = (~t) & 1
    em.fmt("eor w19, %s, %s, lsr #4", src_w, src_w);
    em.line("eor w19, w19, w19, lsr #2");
    em.line("eor w19, w19, w19, lsr #1");
    em.line("mvn w19, w19");
    em.line("and w19, w19, #1");
    em.fmt("str w19, [x28, #0x%x]", kCtxPfOff);
}

// Emit exact NZCV flags for logical ops (AND/OR/XOR/TEST): SF=msb, ZF=(res==0), CF=0, OF=0, PF=even_parity(low8).
// Leaves CfMode::Direct (since ARM64 `tst`/`ands` clears C=0 and V=0!).
void emit_logical_flags(FuncLiftState& st, const char* res_x, const char* res_w, int bits) {
    auto& em = st.em;
    if (bits == 64) {
        em.fmt("tst %s, %s", res_x, res_x);
    } else if (bits == 32) {
        em.fmt("tst %s, %s", res_w, res_w);
    } else if (bits == 16) {
        em.fmt("lsl w24, %s, #16", res_w);
        em.line("tst w24, w24");
    } else {
        em.fmt("lsl w24, %s, #24", res_w);
        em.line("tst w24, w24");
    }
    st.cf_mode = CfMode::Direct; // C = 0 == x86 CF, V = 0 == x86 OF
    emit_update_pf(st, res_w);
}

// Emit ADD / SUB / CMP with exact flags for 8, 16, 32, 64 bits.
// Inputs: lhs in x16/w16, rhs in x17/w17. Result placed in x16/w16 (except CMP).
void emit_add_sub_cmp(FuncLiftState& st, ZydisMnemonic mn, int bits, bool set_flags) {
    auto& em = st.em;
    const bool is_add = (mn == ZYDIS_MNEMONIC_ADD);
    const bool is_cmp = (mn == ZYDIS_MNEMONIC_CMP);

    if (!set_flags && !is_cmp) {
        if (bits == 64) em.fmt("%s x16, x16, x17", is_add ? "add" : "sub");
        else em.fmt("%s w16, w16, w17", is_add ? "add" : "sub");
        return;
    }

    if (bits == 64) {
        if (is_cmp) em.line("cmp x16, x17");
        else em.fmt("%s x16, x16, x17", is_add ? "adds" : "subs");
    } else if (bits == 32) {
        if (is_cmp) em.line("cmp w16, w17");
        else em.fmt("%s w16, w16, w17", is_add ? "adds" : "subs");
    } else {
        int sh = (bits == 8) ? 24 : 16;
        em.fmt("lsl w19, w16, #%d", sh);
        em.fmt("lsl w20, w17, #%d", sh);
        if (is_cmp) {
            em.line("subs w19, w19, w20");
        } else {
            em.fmt("%s w19, w19, w20", is_add ? "adds" : "subs");
            em.fmt("lsr w16, w19, #%d", sh);
        }
    }
    st.cf_mode = is_add ? CfMode::Direct : CfMode::SubBorrow;
    if (st.pf_live) {
        if (is_cmp) {
            if (bits == 8 || bits == 16) {
                em.fmt("lsr w20, w19, #%d", (bits == 8) ? 24 : 16);
                emit_update_pf(st, "w20");
            } else {
                em.line("sub w20, w16, w17");
                emit_update_pf(st, "w20");
            }
        } else {
            emit_update_pf(st, "w16");
        }
    }
}

// Emit ADC / SBB with exact flags for 8, 16, 32, 64 bits.
// Inputs: lhs in x16/w16, rhs in x17/w17. Output: x16/w16.
void emit_adc_sbb(FuncLiftState& st, bool is_adc, int bits) {
    auto& em = st.em;
    if (bits == 64 || bits == 32) {
        // Native ARM64 adcs needs C == x86_CF (Direct); sbcs needs C == !x86_CF (SubBorrow).
        em.ensure_cf_mode(st.cf_mode, is_adc ? CfMode::Direct : CfMode::SubBorrow);
        if (bits == 64) {
            em.fmt("%s x16, x16, x17", is_adc ? "adcs" : "sbcs");
        } else {
            em.fmt("%s w16, w16, w17", is_adc ? "adcs" : "sbcs");
        }
        emit_update_pf(st, "w16");
        return;
    }

    // Exact 8-bit or 16-bit ADC / SBB in 32-bit scratch registers:
    // Extract x86 CF (0 or 1) into w19
    em.fmt("cset w19, %s", (st.cf_mode == CfMode::SubBorrow) ? "lo" : "hs");
    uint32_t mask = (bits == 8) ? 0xffu : 0xffffu;
    em.fmt("and w16, w16, #0x%x", mask);
    em.fmt("and w17, w17, #0x%x", mask);
    if (is_adc) {
        em.line("add w20, w16, w17");
        em.line("add w20, w20, w19"); // full sum in w20
        em.fmt("and w21, w20, #0x%x", mask); // masked result
        // CF = (w20 >> bits) & 1
        em.fmt("lsr w22, w20, #%d", bits);
        em.line("and w22, w22, #1");
        // OF = (((a ^ res) & (b ^ res)) >> (bits-1)) & 1
        em.line("eor w23, w16, w21");
        em.line("eor w24, w17, w21");
        em.line("and w23, w23, w24");
        em.fmt("lsr w23, w23, #%d", bits - 1);
        em.line("and w23, w23, #1");
    } else {
        em.line("add w20, w17, w19"); // b + cf
        em.line("sub w21, w16, w20"); // raw diff
        em.fmt("and w21, w21, #0x%x", mask);
        // CF (borrow) = (a <u (b + cf)) ? 1 : 0
        em.line("cmp w16, w20");
        em.line("cset w22, lo");
        // OF = (((a ^ b) & (a ^ res)) >> (bits-1)) & 1
        em.line("eor w23, w16, w17");
        em.line("eor w24, w16, w21");
        em.line("and w23, w23, w24");
        em.fmt("lsr w23, w23, #%d", bits - 1);
        em.line("and w23, w23, #1");
    }
    // Pack NZCV (Direct mode: C = x86_CF):
    // N = (res >> (bits-1)) & 1 -> bit 31
    // Z = (res == 0)            -> bit 30
    // C = w22                   -> bit 29
    // V = w23                   -> bit 28
    em.fmt("lsr w24, w21, #%d", bits - 1);
    em.line("lsl w24, w24, #31");
    em.line("cmp w21, #0");
    em.line("cset w25, eq");
    em.line("orr w24, w24, w25, lsl #30");
    em.line("orr w24, w24, w22, lsl #29");
    em.line("orr w24, w24, w23, lsl #28");
    em.line("msr nzcv, x24");
    em.line("mov w16, w21");
    st.cf_mode = CfMode::Direct;
    emit_update_pf(st, "w16");
}

// Emit INC / DEC preserving CF when cf_live is true.
void emit_inc_dec(FuncLiftState& st, bool is_inc, int bits) {
    auto& em = st.em;
    if (!st.flags_live) {
        if (bits == 64) em.fmt("%s x16, x16, #1", is_inc ? "add" : "sub");
        else em.fmt("%s w16, w16, #1", is_inc ? "add" : "sub");
        return;
    }
    if (st.cf_live) {
        em.line("mrs x20, nzcv");
        em.line("and x20, x20, #(1 << 29)"); // preserve existing ARM64 C bit + CfMode!
    }
    if (bits == 64) {
        em.fmt("%s x16, x16, #1", is_inc ? "adds" : "subs");
    } else if (bits == 32) {
        em.fmt("%s w16, w16, #1", is_inc ? "adds" : "subs");
    } else {
        int sh = (bits == 8) ? 24 : 16;
        em.fmt("lsl w19, w16, #%d", sh);
        em.mov_imm32("w21", 1u << sh);
        em.fmt("%s w19, w19, w21", is_inc ? "adds" : "subs");
        em.fmt("lsr w16, w19, #%d", sh);
    }
    if (st.cf_live) {
        em.line("mrs x21, nzcv");
        em.line("bic x21, x21, #(1 << 29)");
        em.line("orr x21, x21, x20");
        em.line("msr nzcv, x21");
        // st.cf_mode remains UNCHANGED because we restored the old C bit!
    } else {
        st.cf_mode = is_inc ? CfMode::Direct : CfMode::SubBorrow;
    }
    emit_update_pf(st, "w16");
}

// Emit NEG: dst = -src, sets CF = (src != 0), plus exact N, Z, V (same as 0 - src!).
void emit_neg(FuncLiftState& st, int bits) {
    auto& em = st.em;
    if (!st.flags_live) {
        if (bits == 64) em.line("neg x16, x16");
        else em.line("neg w16, w16");
        return;
    }
    if (bits == 64) {
        em.line("negs x16, x16");
    } else if (bits == 32) {
        em.line("negs w16, w16");
    } else {
        int sh = (bits == 8) ? 24 : 16;
        em.fmt("lsl w19, w16, #%d", sh);
        em.line("negs w19, w19");
        em.fmt("lsr w16, w19, #%d", sh);
    }
    // ARM64 `negs x` is `subs x, xzr, x`, so C = (0 >=u x) = (x == 0) = !x86_CF! Exact SubBorrow!
    st.cf_mode = CfMode::SubBorrow;
    emit_update_pf(st, "w16");
}

// Emit shifts (SHL/SHR/SAR) on x16/w16 by count in w17 (register or immediate).
void emit_shift(FuncLiftState& st, ZydisMnemonic mn, int bits, bool imm_count, uint32_t imm_val) {
    auto& em = st.em;
    uint32_t mask = (bits == 64) ? 63u : 31u;
    const bool is_shl = (mn == ZYDIS_MNEMONIC_SHL);
    const bool is_shr = (mn == ZYDIS_MNEMONIC_SHR);
    const bool is_sar = (mn == ZYDIS_MNEMONIC_SAR);

    if (imm_count) {
        uint32_t cnt = imm_val & mask;
        if (cnt == 0) return; // x86 shift by 0 is a no-op and preserves all flags!

        if (!st.flags_live) {
            if (bits == 64) {
                em.fmt("%s x16, x16, #%u", is_shl ? "lsl" : (is_shr ? "lsr" : "asr"), cnt);
            } else if (bits == 32) {
                em.fmt("%s w16, w16, #%u", is_shl ? "lsl" : (is_shr ? "lsr" : "asr"), cnt);
            } else {
                if (is_sar) {
                    em.fmt("%s w16, w16", (bits == 8) ? "sxtb" : "sxth");
                    em.fmt("asr w16, w16, #%u", cnt);
                } else if (is_shr) {
                    em.fmt("%s w16, w16", (bits == 8) ? "uxtb" : "uxth");
                    em.fmt("lsr w16, w16, #%u", cnt);
                } else {
                    em.fmt("lsl w16, w16, #%u", cnt);
                }
            }
            return;
        }

        // With flags live (cnt > 0 guaranteed):
        // Save original value in x19 for CF/OF calculation
        em.line("mov x19, x16");
        if (bits == 64) {
            em.fmt("%s x16, x16, #%u", is_shl ? "lsl" : (is_shr ? "lsr" : "asr"), cnt);
            // Set N, Z via tst
            em.line("tst x16, x16");
            em.line("mrs x20, nzcv");
            // CF = last bit shifted out
            if (is_shl) {
                em.fmt("ubfx x21, x19, #%u, #1", 64u - cnt);
            } else {
                em.fmt("ubfx x21, x19, #%u, #1", cnt - 1u);
            }
            em.line("orr x20, x20, x21, lsl #29");
            if (cnt == 1) {
                if (is_shl) {
                    // OF = msb(result) ^ CF
                    em.line("lsr x22, x16, #63");
                    em.line("eor x22, x22, x21");
                    em.line("orr x20, x20, x22, lsl #28");
                } else if (is_shr) {
                    // OF = msb(original)
                    em.line("lsr x22, x19, #63");
                    em.line("orr x20, x20, x22, lsl #28");
                }
                // SAR by 1: OF = 0 (already 0 from tst)
            }
            em.line("msr nzcv, x20");
        } else {
            // 8, 16, 32-bit
            if (is_sar && bits < 32) em.fmt("%s w16, w16", (bits == 8) ? "sxtb" : "sxth");
            else if (is_shr && bits < 32) em.fmt("%s w16, w16", (bits == 8) ? "uxtb" : "uxth");
            em.fmt("%s w16, w16, #%u", is_shl ? "lsl" : (is_shr ? "lsr" : "asr"), cnt);
            int sh = 32 - bits;
            if (sh > 0) em.fmt("lsl w22, w16, #%d", sh);
            else em.line("mov w22, w16");
            em.line("tst w22, w22");
            em.line("mrs x20, nzcv");
            if (cnt <= static_cast<uint32_t>(bits)) {
                if (is_shl) em.fmt("ubfx w21, w19, #%u, #1", static_cast<uint32_t>(bits) - cnt);
                else em.fmt("ubfx w21, w19, #%u, #1", cnt - 1u);
                em.line("orr x20, x20, x21, lsl #29");
            } else if (is_sar) {
                em.fmt("ubfx w21, w19, #%d, #1", bits - 1);
                em.line("orr x20, x20, x21, lsl #29");
            }
            if (cnt == 1) {
                if (is_shl) {
                    em.fmt("ubfx w22, w16, #%d, #1", bits - 1);
                    em.line("eor w22, w22, w21");
                    em.line("orr x20, x20, x22, lsl #28");
                } else if (is_shr) {
                    em.fmt("ubfx w22, w19, #%d, #1", bits - 1);
                    em.line("orr x20, x20, x22, lsl #28");
                }
            }
            em.line("msr nzcv, x20");
        }
        st.cf_mode = CfMode::Direct;
        emit_update_pf(st, "w16");
        return;
    }

    // Variable count in w17 (CL): mask to & 63 (64b) or & 31 (8/16/32b).
    em.fmt("and w17, w17, #%u", mask);
    if (!st.flags_live) {
        if (bits == 64) {
            em.fmt("%s x16, x16, x17", is_shl ? "lsl" : (is_shr ? "lsr" : "asr"));
        } else if (bits == 32) {
            em.fmt("%s w16, w16, w17", is_shl ? "lsl" : (is_shr ? "lsr" : "asr"));
        } else {
            if (is_sar) em.fmt("%s w16, w16", (bits == 8) ? "sxtb" : "sxth");
            else if (is_shr) em.fmt("%s w16, w16", (bits == 8) ? "uxtb" : "uxth");
            em.fmt("%s w16, w16, w17", is_shl ? "lsl" : (is_shr ? "lsr" : "asr"));
        }
        return;
    }

    // Variable shift with live flags: if count == 0, preserve flags!
    // Normalize current cf_mode to Direct BEFORE skipping so both paths end in CfMode::Direct!
    em.ensure_cf_mode(st.cf_mode, CfMode::Direct);
    std::string skip_lbl = st.next_local_label("sh_zero");
    em.fmt("cbz w17, %s", skip_lbl.c_str());
    em.line("mov x19, x16");
    if (bits == 64) {
        em.fmt("%s x16, x16, x17", is_shl ? "lsl" : (is_shr ? "lsr" : "asr"));
        em.line("tst x16, x16");
        em.line("mrs x20, nzcv");
        if (is_shl) {
            em.line("mov w22, #64");
            em.line("sub w22, w22, w17");
            em.line("lsr x21, x19, x22");
        } else {
            em.line("sub w22, w17, #1");
            em.line("lsr x21, x19, x22");
        }
        em.line("and x21, x21, #1");
        em.line("orr x20, x20, x21, lsl #29");
        em.line("msr nzcv, x20");
    } else {
        if (is_sar && bits < 32) em.fmt("%s w16, w16", (bits == 8) ? "sxtb" : "sxth");
        else if (is_shr && bits < 32) em.fmt("%s w16, w16", (bits == 8) ? "uxtb" : "uxth");
        em.fmt("%s w16, w16, w17", is_shl ? "lsl" : (is_shr ? "lsr" : "asr"));
        int sh = 32 - bits;
        if (sh > 0) em.fmt("lsl w22, w16, #%d", sh);
        else em.line("mov w22, w16");
        em.line("tst w22, w22");
        em.line("mrs x20, nzcv");
        if (is_shl) {
            em.fmt("mov w22, #%d", bits);
            em.line("sub w22, w22, w17");
            em.line("lsr w21, w19, w22");
        } else {
            em.line("sub w22, w17, #1");
            em.line("lsr w21, w19, w22");
        }
        em.line("and x21, x21, #1");
        em.line("orr x20, x20, x21, lsl #29");
        em.line("msr nzcv, x20");
    }
    emit_update_pf(st, "w16");
    em.label(skip_lbl);
    st.cf_mode = CfMode::Direct;
}

// Emit ROL / ROR on x16/w16 by count in w17 (or immediate).
void emit_rotate(FuncLiftState& st, bool is_rol, int bits, bool imm_count, uint32_t imm_val) {
    auto& em = st.em;
    uint32_t mask = (bits == 64) ? 63u : 31u;
    if (imm_count) {
        uint32_t raw_cnt = imm_val & mask;
        if (raw_cnt == 0) return;
        uint32_t cnt = raw_cnt % static_cast<uint32_t>(bits);
        uint32_t ror_amt = is_rol ? ((static_cast<uint32_t>(bits) - cnt) % static_cast<uint32_t>(bits)) : cnt;
        if (bits == 64) {
            if (ror_amt) em.fmt("ror x16, x16, #%u", ror_amt);
        } else if (bits == 32) {
            if (ror_amt) em.fmt("ror w16, w16, #%u", ror_amt);
        } else {
            em.fmt("and w16, w16, #0x%x", (bits == 8) ? 0xffu : 0xffffu);
            if (ror_amt) {
                em.fmt("lsr w19, w16, #%u", ror_amt);
                em.fmt("lsl w20, w16, #%u", static_cast<uint32_t>(bits) - ror_amt);
                em.line("orr w16, w19, w20");
                em.fmt("and w16, w16, #0x%x", (bits == 8) ? 0xffu : 0xffffu);
            }
        }
        if (st.flags_live) {
            // ROL/ROR sets CF = lsb(res) [ROL] or msb(res) [ROR], preserves N,Z!
            em.line("mrs x20, nzcv");
            em.line("bic x20, x20, #(1 << 29)");
            if (is_rol) {
                em.line("and x21, x16, #1");
            } else {
                if (bits == 64) em.line("lsr x21, x16, #63");
                else em.fmt("ubfx w21, w16, #%d, #1", bits - 1);
            }
            em.line("orr x20, x20, x21, lsl #29");
            if (raw_cnt == 1) {
                em.line("bic x20, x20, #(1 << 28)");
                if (is_rol) {
                    if (bits == 64) em.line("lsr x22, x16, #63");
                    else em.fmt("ubfx w22, w16, #%d, #1", bits - 1);
                    em.line("eor x22, x22, x21");
                } else {
                    if (bits == 64) {
                        em.line("lsr x22, x16, #63");
                        em.line("ubfx x23, x16, #62, #1");
                    } else {
                        em.fmt("ubfx w22, w16, #%d, #1", bits - 1);
                        em.fmt("ubfx w23, w16, #%d, #1", bits - 2);
                    }
                    em.line("eor x22, x22, x23");
                }
                em.line("orr x20, x20, x22, lsl #28");
            }
            em.line("msr nzcv, x20");
            st.cf_mode = CfMode::Direct;
        }
        return;
    }

    // Variable rotate by w17
    em.fmt("and w17, w17, #%u", mask);
    if (st.flags_live) em.ensure_cf_mode(st.cf_mode, CfMode::Direct);
    std::string skip_lbl = st.next_local_label("rot_zero");
    em.fmt("cbz w17, %s", skip_lbl.c_str());
    if (bits == 64) {
        if (is_rol) {
            em.line("neg w19, w17");
            em.line("ror x16, x16, x19");
        } else {
            em.line("ror x16, x16, x17");
        }
    } else if (bits == 32) {
        if (is_rol) {
            em.line("neg w19, w17");
            em.line("ror w16, w16, w19");
        } else {
            em.line("ror w16, w16, w17");
        }
    } else {
        em.fmt("and w17, w17, #%d", bits - 1);
        em.fmt("and w16, w16, #0x%x", (bits == 8) ? 0xffu : 0xffffu);
        if (is_rol) {
            em.fmt("mov w19, #%d", bits);
            em.line("sub w19, w19, w17");
            em.line("lsl w20, w16, w17");
            em.line("lsr w21, w16, w19");
        } else {
            em.fmt("mov w19, #%d", bits);
            em.line("sub w19, w19, w17");
            em.line("lsr w20, w16, w17");
            em.line("lsl w21, w16, w19");
        }
        em.line("orr w16, w20, w21");
        em.fmt("and w16, w16, #0x%x", (bits == 8) ? 0xffu : 0xffffu);
    }
    if (st.flags_live) {
        em.line("mrs x20, nzcv");
        em.line("bic x20, x20, #(1 << 29)");
        if (is_rol) em.line("and x21, x16, #1");
        else if (bits == 64) em.line("lsr x21, x16, #63");
        else em.fmt("ubfx w21, w16, #%d, #1", bits - 1);
        em.line("orr x20, x20, x21, lsl #29");
        em.line("msr nzcv, x20");
    }
    em.label(skip_lbl);
}

// Lift a single non-control-flow instruction (returns true if handled).
bool lift_core_insn(FuncLiftState& st,
                    const ZydisDecodedInstruction& insn,
                    const ZydisDecodedOperand* ops,
                    uint64_t va) {
    auto& em = st.em;
    const auto mn = insn.mnemonic;
    const bool has_lock = (insn.attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0;

    // ------------------------------------------------------------------
    // 1. NOP / Prefetch / Fences / Pause / Traps
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_NOP || mn == ZYDIS_MNEMONIC_FNOP ||
        insn.meta.category == ZYDIS_CATEGORY_PREFETCH ||
        mn == ZYDIS_MNEMONIC_FWAIT) {
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_PAUSE) {
        em.line("yield");
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_MFENCE) { em.line("dmb ish"); return true; }
    if (mn == ZYDIS_MNEMONIC_SFENCE) { em.line("dmb ishst"); return true; }
    if (mn == ZYDIS_MNEMONIC_LFENCE) { em.line("dmb ishld"); return true; }
    if (mn == ZYDIS_MNEMONIC_UD2 || mn == ZYDIS_MNEMONIC_UD0 || mn == ZYDIS_MNEMONIC_INT3 || mn == ZYDIS_MNEMONIC_HLT) {
        em.line("brk #0xdead");
        return true;
    }

    // ------------------------------------------------------------------
    // 2. LOCK-prefixed atomics (cmpxchg, xadd, xchg, add/sub/and/or/xor/inc/dec/bts/btr, cmpxchg16b)
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_CMPXCHG16B) {
        // Compare RDX:RAX (x2:x0) with [mem]; if equal store RCX:RBX (x1:x3), set ZF=1; else load [mem] into RDX:RAX, set ZF=0.
        if (!em.compute_ea("x24", insn, ops[0], va)) return false;
        std::string loop = st.next_local_label("cx16_lp");
        std::string fail = st.next_local_label("cx16_fail");
        std::string done = st.next_local_label("cx16_done");
        em.label(loop);
        em.line("ldaxp x16, x17, [x24]");
        em.line("cmp x16, x0");
        em.fmt("b.ne %s", fail.c_str());
        em.line("cmp x17, x2");
        em.fmt("b.ne %s", fail.c_str());
        em.line("stlxp w19, x3, x1, [x24]");
        em.fmt("cbnz w19, %s", loop.c_str());
        // Success: ZF=1
        em.line("mrs x20, nzcv");
        em.line("orr x20, x20, #(1 << 30)");
        em.line("msr nzcv, x20");
        em.fmt("b %s", done.c_str());
        em.label(fail);
        em.line("clrex");
        em.line("mov x0, x16");
        em.line("mov x2, x17");
        em.line("mrs x20, nzcv");
        em.line("bic x20, x20, #(1 << 30)");
        em.line("msr nzcv, x20");
        em.label(done);
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_CMPXCHG) {
        int bits = ops[0].size;
        if (!em.load_operand("x17", "w17", insn, ops[1], va)) return false; // desired
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!em.compute_ea("x24", insn, ops[0], va)) return false;
#ifdef __APPLE__
            // Apple Silicon (ARMv8.4+ LSE): single-instruction CASAL avoids LL/SC livelocks
            // across 128-byte reservation granules under multi-thread spinlock contention.
            std::string done = st.next_local_label("cx_done");
            if (bits == 64) { em.line("mov x16, x0"); em.line("casal x16, x17, [x24]"); em.line("cmp x0, x16"); }
            else if (bits == 32) { em.line("mov w16, w0"); em.line("casal w16, w17, [x24]"); em.line("cmp w0, w16"); }
            else if (bits == 16) {
                em.line("mov w16, w0");
                em.line("casalh w16, w17, [x24]");
                em.line("lsl w20, w0, #16");
                em.line("lsl w21, w16, #16");
                em.line("cmp w20, w21");
            } else {
                em.line("mov w16, w0");
                em.line("casalb w16, w17, [x24]");
                em.line("lsl w20, w0, #24");
                em.line("lsl w21, w16, #24");
                em.line("cmp w20, w21");
            }
            em.fmt("b.eq %s", done.c_str());
            if (bits == 64) em.line("mov x0, x16");
            else if (bits == 32) em.line("mov w0, w16");
            else em.fmt("bfi x0, x16, #0, #%d", bits);
            em.label(done);
            st.cf_mode = CfMode::SubBorrow;
            return true;
#else
            std::string loop = st.next_local_label("cx_lp");
            std::string fail = st.next_local_label("cx_fail");
            std::string done = st.next_local_label("cx_done");
            em.label(loop);
            if (bits == 64) em.line("ldaxr x16, [x24]");
            else if (bits == 32) em.line("ldaxr w16, [x24]");
            else if (bits == 16) em.line("ldaxrh w16, [x24]");
            else em.line("ldaxrb w16, [x24]");

            // Compare expected (RAX/EAX/AX/AL) with loaded x16/w16
            if (bits == 64) em.line("cmp x0, x16");
            else if (bits == 32) em.line("cmp w0, w16");
            else {
                int sh = (bits == 8) ? 24 : 16;
                em.fmt("lsl w20, w0, #%d", sh);
                em.fmt("lsl w21, w16, #%d", sh);
                em.line("cmp w20, w21");
            }
            em.fmt("b.ne %s", fail.c_str());
            if (bits == 64) em.line("stlxr w19, x17, [x24]");
            else if (bits == 32) em.line("stlxr w19, w17, [x24]");
            else if (bits == 16) em.line("stlxrh w19, w17, [x24]");
            else em.line("stlxrb w19, w17, [x24]");
            em.fmt("cbnz w19, %s", loop.c_str());
            em.fmt("b %s", done.c_str());
            em.label(fail);
            em.line("clrex");
            if (bits == 64) em.line("mov x0, x16");
            else if (bits == 32) em.line("mov w0, w16");
            else em.fmt("bfi x0, x16, #0, #%d", bits);
            em.label(done);
            st.cf_mode = CfMode::SubBorrow;
            return true;
#endif
        }
        // Register-only cmpxchg (rare)
        em.read_gpr("x16", "w16", ops[0].reg.value);
        std::string fail = st.next_local_label("cxr_fail");
        std::string done = st.next_local_label("cxr_done");
        if (bits == 64) em.line("cmp x0, x16");
        else if (bits == 32) em.line("cmp w0, w16");
        else {
            int sh = (bits == 8) ? 24 : 16;
            em.fmt("lsl w20, w0, #%d", sh);
            em.fmt("lsl w21, w16, #%d", sh);
            em.line("cmp w20, w21");
        }
        em.fmt("b.ne %s", fail.c_str());
        em.write_gpr(ops[0].reg.value, "x17", "w17");
        em.fmt("b %s", done.c_str());
        em.label(fail);
        if (bits == 64) em.line("mov x0, x16");
        else if (bits == 32) em.line("mov w0, w16");
        else em.fmt("bfi x0, x16, #0, #%d", bits);
        em.label(done);
        st.cf_mode = CfMode::SubBorrow;
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_XADD) {
        int bits = ops[0].size;
        em.read_gpr("x17", "w17", ops[1].reg.value);
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!em.compute_ea("x24", insn, ops[0], va)) return false;
#ifdef __APPLE__
            if (bits == 64) em.line("ldaddal x17, x16, [x24]");
            else if (bits == 32) em.line("ldaddal w17, w16, [x24]");
            else if (bits == 16) em.line("ldaddalh w17, w16, [x24]");
            else em.line("ldaddalb w17, w16, [x24]");
            if (bits == 64) em.line("adds x20, x16, x17");
            else if (bits == 32) em.line("adds w20, w16, w17");
            else {
                int sh = (bits == 8) ? 24 : 16;
                em.fmt("lsl w21, w16, #%d", sh);
                em.fmt("lsl w22, w17, #%d", sh);
                em.line("adds w21, w21, w22");
                em.fmt("lsr w20, w21, #%d", sh);
            }
            em.write_gpr(ops[1].reg.value, "x16", "w16");
            st.cf_mode = CfMode::Direct;
            emit_update_pf(st, "w20");
            return true;
#else
            std::string loop = st.next_local_label("xadd_lp");
            em.label(loop);
            if (bits == 64) em.line("ldaxr x16, [x24]");
            else if (bits == 32) em.line("ldaxr w16, [x24]");
            else if (bits == 16) em.line("ldaxrh w16, [x24]");
            else em.line("ldaxrb w16, [x24]");
            if (bits == 64) em.line("adds x20, x16, x17");
            else if (bits == 32) em.line("adds w20, w16, w17");
            else {
                int sh = (bits == 8) ? 24 : 16;
                em.fmt("lsl w21, w16, #%d", sh);
                em.fmt("lsl w22, w17, #%d", sh);
                em.line("adds w21, w21, w22");
                em.fmt("lsr w20, w21, #%d", sh);
            }
            if (bits == 64) em.line("stlxr w19, x20, [x24]");
            else if (bits == 32) em.line("stlxr w19, w20, [x24]");
            else if (bits == 16) em.line("stlxrh w19, w20, [x24]");
            else em.line("stlxrb w19, w20, [x24]");
            em.fmt("cbnz w19, %s", loop.c_str());
            em.write_gpr(ops[1].reg.value, "x16", "w16");
            st.cf_mode = CfMode::Direct;
            emit_update_pf(st, "w20");
            return true;
#endif
        }
        em.read_gpr("x16", "w16", ops[0].reg.value);
        em.line("mov x21, x16");
        emit_add_sub_cmp(st, ZYDIS_MNEMONIC_ADD, bits, st.flags_live);
        em.write_gpr(ops[0].reg.value, "x16", "w16");
        em.write_gpr(ops[1].reg.value, "x21", "w21");
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_XCHG) {
        int bits = ops[0].size;
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY || ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            const auto& mem_op = (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) ? ops[0] : ops[1];
            const auto& reg_op = (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) ? ops[1] : ops[0];
            em.read_gpr("x17", "w17", reg_op.reg.value);
            if (!em.compute_ea("x24", insn, mem_op, va)) return false;
#ifdef __APPLE__
            // Single-instruction LSE SWPAL: eliminates 128-byte cache-line LL/SC livelocks
            // on DS2's spinlocks (e.g. MtTaskWorkerThread vs main).
            if (bits == 64) em.line("swpal x17, x16, [x24]");
            else if (bits == 32) em.line("swpal w17, w16, [x24]");
            else if (bits == 16) em.line("swpalh w17, w16, [x24]");
            else em.line("swpalb w17, w16, [x24]");
#else
            std::string loop = st.next_local_label("xchg_lp");
            em.label(loop);
            if (bits == 64) { em.line("ldaxr x16, [x24]"); em.line("stlxr w19, x17, [x24]"); }
            else if (bits == 32) { em.line("ldaxr w16, [x24]"); em.line("stlxr w19, w17, [x24]"); }
            else if (bits == 16) { em.line("ldaxrh w16, [x24]"); em.line("stlxrh w19, w17, [x24]"); }
            else { em.line("ldaxrb w16, [x24]"); em.line("stlxrb w19, w17, [x24]"); }
            em.fmt("cbnz w19, %s", loop.c_str());
#endif
            em.write_gpr(reg_op.reg.value, "x16", "w16");
            return true;
        }
        if (ops[0].reg.value == ops[1].reg.value) {
            if (bits == 32) {
                // xchg eax, eax zero-extends to 64-bit!
                int idx = em.gpr_index(ops[0].reg.value);
                em.fmt("mov %s, %s", em.wreg(idx), em.wreg(idx));
            }
            return true;
        }
        em.read_gpr("x16", "w16", ops[0].reg.value);
        em.read_gpr("x17", "w17", ops[1].reg.value);
        em.write_gpr(ops[0].reg.value, "x17", "w17");
        em.write_gpr(ops[1].reg.value, "x16", "w16");
        return true;
    }

    if (has_lock && ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY &&
        (mn == ZYDIS_MNEMONIC_ADD || mn == ZYDIS_MNEMONIC_SUB || mn == ZYDIS_MNEMONIC_AND ||
         mn == ZYDIS_MNEMONIC_OR || mn == ZYDIS_MNEMONIC_XOR || mn == ZYDIS_MNEMONIC_INC ||
         mn == ZYDIS_MNEMONIC_DEC || mn == ZYDIS_MNEMONIC_BTS || mn == ZYDIS_MNEMONIC_BTR ||
         mn == ZYDIS_MNEMONIC_BTC)) {
        int bits = ops[0].size;
        if (mn != ZYDIS_MNEMONIC_INC && mn != ZYDIS_MNEMONIC_DEC) {
            if (!em.load_operand("x17", "w17", insn, ops[1], va)) return false;
        }
        if (!em.compute_ea("x24", insn, ops[0], va)) return false;
        std::string loop = st.next_local_label("lock_lp");
        em.label(loop);
        if (bits == 64) em.line("ldaxr x16, [x24]");
        else if (bits == 32) em.line("ldaxr w16, [x24]");
        else if (bits == 16) em.line("ldaxrh w16, [x24]");
        else em.line("ldaxrb w16, [x24]");

        if (mn == ZYDIS_MNEMONIC_ADD || mn == ZYDIS_MNEMONIC_SUB) {
            emit_add_sub_cmp(st, mn, bits, st.flags_live);
        } else if (mn == ZYDIS_MNEMONIC_INC || mn == ZYDIS_MNEMONIC_DEC) {
            emit_inc_dec(st, mn == ZYDIS_MNEMONIC_INC, bits);
        } else if (mn == ZYDIS_MNEMONIC_AND || mn == ZYDIS_MNEMONIC_OR || mn == ZYDIS_MNEMONIC_XOR) {
            const char* aop = (mn == ZYDIS_MNEMONIC_AND) ? "and" : (mn == ZYDIS_MNEMONIC_OR ? "orr" : "eor");
            if (bits == 64) em.fmt("%s x16, x16, x17", aop);
            else em.fmt("%s w16, w16, w17", aop);
            if (st.flags_live) emit_logical_flags(st, "x16", "w16", bits);
        } else {
            // lock bts/btr/btc
            em.fmt("and x21, x17, #%d", bits - 1);
            em.line("mov x22, #1");
            em.line("lsl x22, x22, x21");
            if (st.flags_live) {
                em.line("lsr x23, x16, x21");
                em.line("and x23, x23, #1");
                em.line("mrs x20, nzcv");
                em.line("bic x20, x20, #(1 << 29)");
                em.line("orr x20, x20, x23, lsl #29");
                em.line("msr nzcv, x20");
                st.cf_mode = CfMode::Direct;
            }
            if (mn == ZYDIS_MNEMONIC_BTS) em.line("orr x16, x16, x22");
            else if (mn == ZYDIS_MNEMONIC_BTR) em.line("bic x16, x16, x22");
            else em.line("eor x16, x16, x22");
        }

        if (bits == 64) em.line("stlxr w19, x16, [x24]");
        else if (bits == 32) em.line("stlxr w19, w16, [x24]");
        else if (bits == 16) em.line("stlxrh w19, w16, [x24]");
        else em.line("stlxrb w19, w16, [x24]");
        em.fmt("cbnz w19, %s", loop.c_str());
        return true;
    }

    // ------------------------------------------------------------------
    // 3. Data Movement: MOV, MOVZX, MOVSX, MOVSXD, LEA, MOVBE, BSWAP, CDQE/CWDE/CDQ/CQO
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_MOV) {
        // Fast path: mov dst_reg, gs:[0] -> mov dst_x, x27
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER && ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
            (ops[1].mem.segment == ZYDIS_REGISTER_GS || ops[1].mem.segment == ZYDIS_REGISTER_FS) &&
            ops[1].mem.base == ZYDIS_REGISTER_NONE && ops[1].mem.index == ZYDIS_REGISTER_NONE &&
            (!ops[1].mem.disp.has_displacement || ops[1].mem.disp.value == 0) && ops[0].size == 64) {
            int dst = em.gpr_index(ops[0].reg.value);
            em.fmt("ldr %s, [x27]", em.xreg(dst)); // gs:[0] holds tcb_self pointer!
            return true;
        }
        // Fast path: 64-bit / 32-bit reg-to-reg mov
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER && ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int d = em.gpr_index(ops[0].reg.value), s = em.gpr_index(ops[1].reg.value);
            if (d >= 0 && s >= 0 && ops[0].size == 64) { em.fmt("mov %s, %s", em.xreg(d), em.xreg(s)); return true; }
            if (d >= 0 && s >= 0 && ops[0].size == 32) { em.fmt("mov %s, %s", em.wreg(d), em.wreg(s)); return true; }
        }
        if (!em.load_operand("x16", "w16", insn, ops[1], va)) return false;
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    if (mn == ZYDIS_MNEMONIC_MOVZX) {
        if (!em.load_operand("x16", "w16", insn, ops[1], va)) return false;
        if (ops[1].size == 8) em.line("uxtb w16, w16");
        else if (ops[1].size == 16) em.line("uxth w16, w16");
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    if (mn == ZYDIS_MNEMONIC_MOVSX || mn == ZYDIS_MNEMONIC_MOVSXD) {
        if (!em.load_operand("x16", "w16", insn, ops[1], va)) return false;
        if (ops[0].size == 64) {
            if (ops[1].size == 8) em.line("sxtb x16, w16");
            else if (ops[1].size == 16) em.line("sxth x16, w16");
            else if (ops[1].size == 32) em.line("sxtw x16, w16");
        } else if (ops[0].size == 32) {
            if (ops[1].size == 8) em.line("sxtb w16, w16");
            else if (ops[1].size == 16) em.line("sxth w16, w16");
        } else if (ops[0].size == 16) {
            if (ops[1].size == 8) em.line("sxtb w16, w16");
        }
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    if (mn == ZYDIS_MNEMONIC_LEA) {
        if (!em.compute_ea("x16", insn, ops[1], va)) return false;
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    if (mn == ZYDIS_MNEMONIC_MOVBE) {
        int bits = ops[0].size;
        if (!em.load_operand("x16", "w16", insn, ops[1], va)) return false;
        if (bits == 64) em.line("rev x16, x16");
        else if (bits == 32) em.line("rev w16, w16");
        else if (bits == 16) em.line("rev16 w16, w16");
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    if (mn == ZYDIS_MNEMONIC_BSWAP) {
        int idx = em.gpr_index(ops[0].reg.value);
        if (ops[0].size == 64) em.fmt("rev %s, %s", em.xreg(idx), em.xreg(idx));
        else em.fmt("rev %s, %s", em.wreg(idx), em.wreg(idx));
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_CDQE) { em.line("sxtw x0, w0"); return true; }
    if (mn == ZYDIS_MNEMONIC_CWDE) { em.line("sxth w0, w0"); return true; }
    if (mn == ZYDIS_MNEMONIC_CBW)  { em.line("sxtb w16, w0"); em.line("bfi x0, x16, #0, #16"); return true; }
    if (mn == ZYDIS_MNEMONIC_CDQ)  { em.line("asr w2, w0, #31"); return true; }
    if (mn == ZYDIS_MNEMONIC_CQO)  { em.line("asr x2, x0, #63"); return true; }
    if (mn == ZYDIS_MNEMONIC_CWD)  { em.line("sxth w16, w0"); em.line("asr w16, w16, #16"); em.line("bfi x2, x16, #0, #16"); return true; }

    // ------------------------------------------------------------------
    // 4. Stack Ops: PUSH, POP, LEAVE, PUSHFQ, POPFQ
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_PUSH) {
        int sz = ops[0].size;
        if (!em.load_operand("x16", "w16", insn, ops[0], va)) return false;
        if (ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && ops[0].imm.is_signed && sz < 64) {
            em.mov_imm64("x16", static_cast<uint64_t>(ops[0].imm.value.s));
            sz = 64;
        }
        if (sz == 16) em.line("strh w16, [x4, #-2]!");
        else em.line("str x16, [x4, #-8]!");
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_POP) {
        if (ops[0].size == 16) em.line("ldrh w16, [x4], #2");
        else em.line("ldr x16, [x4], #8");
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }
    if (mn == ZYDIS_MNEMONIC_LEAVE) {
        em.line("mov x4, x5");       // mov rsp, rbp
        em.line("ldr x5, [x4], #8"); // pop rbp
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_PUSHFQ) {
        // Pack x86 RFLAGS: bit0=CF, bit2=PF, bit6=ZF, bit7=SF, bit10=DF, bit11=OF, bit1=1 (reserved)
        em.ensure_cf_mode(st.cf_mode, CfMode::Direct);
        em.line("mrs x16, nzcv");
        em.line("mov x17, #2"); // bit 1 always 1
        em.line("ubfx x19, x16, #29, #1"); // CF -> bit 0
        em.line("orr x17, x17, x19");
        em.line("ubfx x19, x16, #30, #1"); // ZF -> bit 6
        em.line("orr x17, x17, x19, lsl #6");
        em.line("ubfx x19, x16, #31, #1"); // SF -> bit 7
        em.line("orr x17, x17, x19, lsl #7");
        em.line("ubfx x19, x16, #28, #1"); // OF -> bit 11
        em.line("orr x17, x17, x19, lsl #11");
        em.fmt("ldr w19, [x28, #0x%x]", kCtxPfOff);
        em.line("orr x17, x17, x19, lsl #2");
        em.fmt("ldr w19, [x28, #0x%x]", kCtxDfOff);
        em.line("orr x17, x17, x19, lsl #10");
        em.line("str x17, [x4, #-8]!");
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_POPFQ) {
        em.line("ldr x17, [x4], #8");
        em.line("mov x16, xzr");
        em.line("ubfx x19, x17, #0, #1");  em.line("orr x16, x16, x19, lsl #29"); // CF
        em.line("ubfx x19, x17, #6, #1");  em.line("orr x16, x16, x19, lsl #30"); // ZF
        em.line("ubfx x19, x17, #7, #1");  em.line("orr x16, x16, x19, lsl #31"); // SF
        em.line("ubfx x19, x17, #11, #1"); em.line("orr x16, x16, x19, lsl #28"); // OF
        em.line("msr nzcv, x16");
        em.line("ubfx w19, w17, #2, #1");  em.fmt("str w19, [x28, #0x%x]", kCtxPfOff);
        em.line("ubfx w19, w17, #10, #1"); em.fmt("str w19, [x28, #0x%x]", kCtxDfOff);
        st.cf_mode = CfMode::Direct;
        return true;
    }

    // ------------------------------------------------------------------
    // 5. Conditional Move (CMOVcc) & Conditional Set (SETcc)
    // ------------------------------------------------------------------
    if (insn.meta.category == ZYDIS_CATEGORY_CMOV && insn.meta.isa_set != ZYDIS_ISA_SET_X87 &&
        mn != ZYDIS_MNEMONIC_FCMOVNE && mn != ZYDIS_MNEMONIC_FCMOVNBE && mn != ZYDIS_MNEMONIC_FCMOVBE &&
        mn != ZYDIS_MNEMONIC_FCMOVNB && mn != ZYDIS_MNEMONIC_FCMOVNU  && mn != ZYDIS_MNEMONIC_FCMOVU &&
        mn != ZYDIS_MNEMONIC_FCMOVE  && mn != ZYDIS_MNEMONIC_FCMOVB) {
        int bits = ops[0].size;
        if (!em.load_operand("x17", "w17", insn, ops[1], va)) return false;
        int dst = em.gpr_index(ops[0].reg.value);
        if (bits == 64) {
            em.emit_csel_cc(mn, st.cf_mode, em.xreg(dst), "x17", em.xreg(dst));
        } else if (bits == 32) {
            // Note: x86 32-bit CMOVcc ALWAYS zeroes the upper 32 bits of the destination even when false!
            em.emit_csel_cc(mn, st.cf_mode, em.wreg(dst), "w17", em.wreg(dst));
        } else {
            em.read_gpr("x16", "w16", ops[0].reg.value);
            em.emit_csel_cc(mn, st.cf_mode, "w16", "w17", "w16");
            em.write_gpr(ops[0].reg.value, "x16", "w16");
        }
        return true;
    }
    if (insn.meta.category == ZYDIS_CATEGORY_SETCC) {
        em.emit_setcc(mn, st.cf_mode, "w16");
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    // ------------------------------------------------------------------
    // 6. Core ALU: ADD, SUB, CMP, ADC, SBB, INC, DEC, NEG, NOT, AND, OR, XOR, TEST
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_ADD || mn == ZYDIS_MNEMONIC_SUB || mn == ZYDIS_MNEMONIC_CMP) {
        int bits = ops[0].size;
        // Fast path: 64/32-bit reg-imm or reg-reg `cmp` / `add` / `sub`
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY && mn != ZYDIS_MNEMONIC_CMP) {
            if (!em.load_operand("x17", "w17", insn, ops[1], va)) return false;
            if (!em.compute_ea("x24", insn, ops[0], va)) return false;
            em.load_mem("x16", "w16", "x24", bits);
            emit_add_sub_cmp(st, mn, bits, st.flags_live);
            em.store_mem("x16", "w16", "x24", bits);
            return true;
        }
        if (!em.load_operand("x16", "w16", insn, ops[0], va, "x24", "x25")) return false;
        if (!em.load_operand("x17", "w17", insn, ops[1], va, "x24", "x25")) return false;
        emit_add_sub_cmp(st, mn, bits, st.flags_live || mn == ZYDIS_MNEMONIC_CMP);
        if (mn != ZYDIS_MNEMONIC_CMP) {
            return em.store_operand(insn, ops[0], va, "x16", "w16");
        }
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_ADC || mn == ZYDIS_MNEMONIC_SBB) {
        int bits = ops[0].size;
        bool is_adc = (mn == ZYDIS_MNEMONIC_ADC);
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!em.load_operand("x17", "w17", insn, ops[1], va)) return false;
            if (!em.compute_ea("x24", insn, ops[0], va)) return false;
            em.load_mem("x16", "w16", "x24", bits);
            emit_adc_sbb(st, is_adc, bits);
            em.store_mem("x16", "w16", "x24", bits);
            return true;
        }
        if (!em.load_operand("x16", "w16", insn, ops[0], va)) return false;
        if (!em.load_operand("x17", "w17", insn, ops[1], va)) return false;
        emit_adc_sbb(st, is_adc, bits);
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    if (mn == ZYDIS_MNEMONIC_INC || mn == ZYDIS_MNEMONIC_DEC || mn == ZYDIS_MNEMONIC_NEG) {
        int bits = ops[0].size;
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!em.compute_ea("x24", insn, ops[0], va)) return false;
            em.load_mem("x16", "w16", "x24", bits);
            if (mn == ZYDIS_MNEMONIC_NEG) emit_neg(st, bits);
            else emit_inc_dec(st, mn == ZYDIS_MNEMONIC_INC, bits);
            em.store_mem("x16", "w16", "x24", bits);
            return true;
        }
        em.read_gpr("x16", "w16", ops[0].reg.value);
        if (mn == ZYDIS_MNEMONIC_NEG) emit_neg(st, bits);
        else emit_inc_dec(st, mn == ZYDIS_MNEMONIC_INC, bits);
        em.write_gpr(ops[0].reg.value, "x16", "w16");
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_NOT) {
        int bits = ops[0].size;
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!em.compute_ea("x24", insn, ops[0], va)) return false;
            em.load_mem("x16", "w16", "x24", bits);
            if (bits == 64) em.line("mvn x16, x16"); else em.line("mvn w16, w16");
            em.store_mem("x16", "w16", "x24", bits);
            return true;
        }
        em.read_gpr("x16", "w16", ops[0].reg.value);
        if (bits == 64) em.line("mvn x16, x16"); else em.line("mvn w16, w16");
        em.write_gpr(ops[0].reg.value, "x16", "w16");
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_AND || mn == ZYDIS_MNEMONIC_OR || mn == ZYDIS_MNEMONIC_XOR || mn == ZYDIS_MNEMONIC_TEST) {
        int bits = ops[0].size;
        const bool is_test = (mn == ZYDIS_MNEMONIC_TEST);
        // Fast idiom: xor r32, r32 -> mov w_r, wzr (and set flags if live)
        if (mn == ZYDIS_MNEMONIC_XOR && ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER && ops[0].reg.value == ops[1].reg.value &&
            (bits == 32 || bits == 64)) {
            int idx = em.gpr_index(ops[0].reg.value);
            em.fmt("mov %s, xzr", em.xreg(idx));
            if (st.flags_live) emit_logical_flags(st, em.xreg(idx), em.wreg(idx), bits);
            return true;
        }
        const char* aop = (mn == ZYDIS_MNEMONIC_OR) ? "orr" : (mn == ZYDIS_MNEMONIC_XOR ? "eor" : "and");
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY && !is_test) {
            if (!em.load_operand("x17", "w17", insn, ops[1], va)) return false;
            if (!em.compute_ea("x24", insn, ops[0], va)) return false;
            em.load_mem("x16", "w16", "x24", bits);
            if (bits == 64) em.fmt("%s x16, x16, x17", aop); else em.fmt("%s w16, w16, w17", aop);
            em.store_mem("x16", "w16", "x24", bits);
            if (st.flags_live) emit_logical_flags(st, "x16", "w16", bits);
            return true;
        }
        if (!em.load_operand("x16", "w16", insn, ops[0], va)) return false;
        if (!em.load_operand("x17", "w17", insn, ops[1], va)) return false;
        if (bits == 64) em.fmt("%s x16, x16, x17", aop); else em.fmt("%s w16, w16, w17", aop);
        if (!is_test) {
            if (!em.store_operand(insn, ops[0], va, "x16", "w16")) return false;
        }
        if (st.flags_live || is_test) emit_logical_flags(st, "x16", "w16", bits);
        return true;
    }

    // ------------------------------------------------------------------
    // 7. Multiply & Divide: MUL, IMUL, DIV, IDIV
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_MUL) {
        int bits = ops[0].size;
        if (!em.load_operand("x17", "w17", insn, ops[0], va)) return false;
        if (bits == 64) {
            em.line("mul x16, x0, x17");
            em.line("umulh x2, x0, x17");
            em.line("mov x0, x16");
            if (st.flags_live) {
                em.line("cmp x2, #0");
                em.line("cset x19, ne");
                em.line("lsl x20, x19, #29");
                em.line("orr x20, x20, x19, lsl #28");
                em.line("msr nzcv, x20");
                st.cf_mode = CfMode::Direct;
            }
        } else if (bits == 32) {
            em.line("umull x16, w0, w17");
            em.line("mov w0, w16");
            em.line("lsr x2, x16, #32");
            if (st.flags_live) {
                em.line("cmp w2, #0");
                em.line("cset x19, ne");
                em.line("lsl x20, x19, #29");
                em.line("orr x20, x20, x19, lsl #28");
                em.line("msr nzcv, x20");
                st.cf_mode = CfMode::Direct;
            }
        } else if (bits == 16) {
            em.line("uxth w16, w0");
            em.line("uxth w17, w17");
            em.line("mul w16, w16, w17");
            em.line("bfi x0, x16, #0, #16");
            em.line("lsr w19, w16, #16");
            em.line("bfi x2, x19, #0, #16");
            if (st.flags_live) {
                em.line("cmp w19, #0");
                em.line("cset x19, ne");
                em.line("lsl x20, x19, #29");
                em.line("orr x20, x20, x19, lsl #28");
                em.line("msr nzcv, x20");
                st.cf_mode = CfMode::Direct;
            }
        } else {
            em.line("uxtb w16, w0");
            em.line("uxtb w17, w17");
            em.line("mul w16, w16, w17");
            em.line("bfi x0, x16, #0, #16");
            if (st.flags_live) {
                em.line("ubfx w19, w16, #8, #8");
                em.line("cmp w19, #0");
                em.line("cset x19, ne");
                em.line("lsl x20, x19, #29");
                em.line("orr x20, x20, x19, lsl #28");
                em.line("msr nzcv, x20");
                st.cf_mode = CfMode::Direct;
            }
        }
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_IMUL) {
        if (insn.operand_count_visible == 1) {
            int bits = ops[0].size;
            if (!em.load_operand("x17", "w17", insn, ops[0], va)) return false;
            if (bits == 64) {
                em.line("mul x16, x0, x17");
                em.line("smulh x2, x0, x17");
                em.line("mov x0, x16");
                if (st.flags_live) {
                    em.line("asr x19, x0, #63");
                    em.line("cmp x2, x19");
                    em.line("cset x19, ne");
                    em.line("lsl x20, x19, #29");
                    em.line("orr x20, x20, x19, lsl #28");
                    em.line("msr nzcv, x20");
                    st.cf_mode = CfMode::Direct;
                }
            } else if (bits == 32) {
                em.line("smull x16, w0, w17");
                em.line("mov w0, w16");
                em.line("lsr x2, x16, #32");
                if (st.flags_live) {
                    em.line("asr w19, w0, #31");
                    em.line("cmp w2, w19");
                    em.line("cset x19, ne");
                    em.line("lsl x20, x19, #29");
                    em.line("orr x20, x20, x19, lsl #28");
                    em.line("msr nzcv, x20");
                    st.cf_mode = CfMode::Direct;
                }
            } else if (bits == 16) {
                em.line("sxth w16, w0");
                em.line("sxth w17, w17");
                em.line("mul w16, w16, w17");
                em.line("bfi x0, x16, #0, #16");
                em.line("lsr w19, w16, #16");
                em.line("bfi x2, x19, #0, #16");
            } else {
                em.line("sxtb w16, w0");
                em.line("sxtb w17, w17");
                em.line("mul w16, w16, w17");
                em.line("bfi x0, x16, #0, #16");
            }
            return true;
        }
        // 2-operand or 3-operand IMUL
        int bits = ops[0].size;
        const auto& src_a = (insn.operand_count_visible == 2) ? ops[0] : ops[1];
        const auto& src_b = (insn.operand_count_visible == 2) ? ops[1] : ops[2];
        if (!em.load_operand("x16", "w16", insn, src_a, va)) return false;
        if (!em.load_operand("x17", "w17", insn, src_b, va)) return false;
        if (bits == 64) {
            if (st.flags_live) {
                em.line("smulh x19, x16, x17");
                em.line("mul x16, x16, x17");
                em.line("asr x20, x16, #63");
                em.line("cmp x19, x20");
                em.line("cset x19, ne");
                em.line("lsl x20, x19, #29");
                em.line("orr x20, x20, x19, lsl #28");
                em.line("msr nzcv, x20");
                st.cf_mode = CfMode::Direct;
            } else {
                em.line("mul x16, x16, x17");
            }
        } else if (bits == 32) {
            if (st.flags_live) {
                em.line("smull x19, w16, w17");
                em.line("mov w16, w19");
                em.line("sxtw x20, w16");
                em.line("cmp x19, x20");
                em.line("cset x19, ne");
                em.line("lsl x20, x19, #29");
                em.line("orr x20, x20, x19, lsl #28");
                em.line("msr nzcv, x20");
                st.cf_mode = CfMode::Direct;
            } else {
                em.line("mul w16, w16, w17");
            }
        } else {
            em.line("sxth w16, w16");
            em.line("sxth w17, w17");
            em.line("mul w16, w16, w17");
        }
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    if (mn == ZYDIS_MNEMONIC_DIV || mn == ZYDIS_MNEMONIC_IDIV) {
        const bool is_signed = (mn == ZYDIS_MNEMONIC_IDIV);
        int bits = ops[0].size;
        if (!em.load_operand("x17", "w17", insn, ops[0], va)) return false;
        if (bits == 64) {
            // Fast path: 64-bit dividend fits in RAX (unsigned: RDX==0; signed: RDX == RAX>>63).
            // Slow path: call ds2_helper_udiv128 / ds2_helper_sdiv128 via ds2_helper_call!
            std::string slow = st.next_local_label("div128_slow");
            std::string done = st.next_local_label("div128_done");
            if (is_signed) {
                em.line("asr x19, x0, #63");
                em.line("cmp x2, x19");
                em.fmt("b.ne %s", slow.c_str());
                em.line("sdiv x16, x0, x17");
                em.line("msub x2, x16, x17, x0");
                em.line("mov x0, x16");
            } else {
                em.fmt("cbnz x2, %s", slow.c_str());
                em.line("udiv x16, x0, x17");
                em.line("msub x2, x16, x17, x0");
                em.line("mov x0, x16");
            }
            em.fmt("b %s", done.c_str());
            em.label(slow);
            em.line("mov x24, x17");
            em.line("mov x25, xzr");
            st.emit_helper_call(is_signed ? "ds2_helper_sdiv128" : "ds2_helper_udiv128");
            em.label(done);
        } else if (bits == 32) {
            // Exact 64-bit dividend EDX:EAX divided by 32-bit divisor in native ARM64 64-bit udiv/sdiv!
            em.line("mov w16, w0");
            em.line("orr x16, x16, x2, lsl #32");
            if (is_signed) {
                em.line("sxtw x17, w17");
                em.line("sdiv x19, x16, x17");
            } else {
                em.line("mov w17, w17");
                em.line("udiv x19, x16, x17");
            }
            em.line("msub x20, x19, x17, x16");
            em.line("mov w0, w19");
            em.line("mov w2, w20");
        } else if (bits == 16) {
            em.line("uxth w16, w0");
            em.line("orr w16, w16, w2, lsl #16");
            if (is_signed) {
                em.line("sxth w17, w17");
                em.line("sdiv w19, w16, w17");
            } else {
                em.line("uxth w17, w17");
                em.line("udiv w19, w16, w17");
            }
            em.line("msub w20, w19, w17, w16");
            em.line("bfi x0, x19, #0, #16");
            em.line("bfi x2, x20, #0, #16");
        } else {
            if (is_signed) {
                em.line("sxth w16, w0");
                em.line("sxtb w17, w17");
                em.line("sdiv w19, w16, w17");
            } else {
                em.line("uxth w16, w0");
                em.line("uxtb w17, w17");
                em.line("udiv w19, w16, w17");
            }
            em.line("msub w20, w19, w17, w16");
            em.line("bfi x0, x19, #0, #8");
            em.line("bfi x0, x20, #8, #8");
        }
        return true;
    }

    // ------------------------------------------------------------------
    // 8. Shifts, Rotates, SHLD/SHRD, Bitops, BMI1 (BEXTR, ANDN, TZCNT, LZCNT, BLSI, BLSR, POPCNT)
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_SHL || mn == ZYDIS_MNEMONIC_SHR || mn == ZYDIS_MNEMONIC_SAR) {
        int bits = ops[0].size;
        bool is_imm = (ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE);
        uint32_t imm_val = is_imm ? static_cast<uint32_t>(ops[1].imm.value.u) : 0;
        if (!is_imm) em.read_gpr("x17", "w17", ops[1].reg.value);
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!em.compute_ea("x24", insn, ops[0], va)) return false;
            em.load_mem("x16", "w16", "x24", bits);
            emit_shift(st, mn, bits, is_imm, imm_val);
            em.store_mem("x16", "w16", "x24", bits);
            return true;
        }
        em.read_gpr("x16", "w16", ops[0].reg.value);
        emit_shift(st, mn, bits, is_imm, imm_val);
        em.write_gpr(ops[0].reg.value, "x16", "w16");
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_ROL || mn == ZYDIS_MNEMONIC_ROR) {
        int bits = ops[0].size;
        bool is_imm = (ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE);
        uint32_t imm_val = is_imm ? static_cast<uint32_t>(ops[1].imm.value.u) : 0;
        if (!is_imm) em.read_gpr("x17", "w17", ops[1].reg.value);
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!em.compute_ea("x24", insn, ops[0], va)) return false;
            em.load_mem("x16", "w16", "x24", bits);
            emit_rotate(st, mn == ZYDIS_MNEMONIC_ROL, bits, is_imm, imm_val);
            em.store_mem("x16", "w16", "x24", bits);
            return true;
        }
        em.read_gpr("x16", "w16", ops[0].reg.value);
        emit_rotate(st, mn == ZYDIS_MNEMONIC_ROL, bits, is_imm, imm_val);
        em.write_gpr(ops[0].reg.value, "x16", "w16");
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_RCR || mn == ZYDIS_MNEMONIC_RCL) {
        int bits = ops[0].size;
        if (!em.load_operand("x16", "w16", insn, ops[0], va)) return false;
        uint32_t cnt = (ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) ? (static_cast<uint32_t>(ops[1].imm.value.u) & 31u) : 1u;
        if (cnt == 1) {
            em.fmt("cset x19, %s", (st.cf_mode == CfMode::SubBorrow) ? "lo" : "hs");
            if (mn == ZYDIS_MNEMONIC_RCR) {
                em.line("and x20, x16, #1"); // new CF = old lsb
                if (bits == 64) { em.line("lsr x16, x16, #1"); em.line("orr x16, x16, x19, lsl #63"); }
                else { em.line("lsr w16, w16, #1"); em.fmt("orr w16, w16, w19, lsl #%d", bits - 1); }
            } else {
                if (bits == 64) { em.line("lsr x20, x16, #63"); em.line("lsl x16, x16, #1"); em.line("orr x16, x16, x19"); }
                else { em.fmt("ubfx w20, w16, #%d, #1", bits - 1); em.line("lsl w16, w16, #1"); em.line("orr w16, w16, w19"); }
            }
            em.line("mrs x21, nzcv");
            em.line("bic x21, x21, #(1 << 29)");
            em.line("orr x21, x21, x20, lsl #29");
            em.line("msr nzcv, x21");
            st.cf_mode = CfMode::Direct;
        }
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    if (mn == ZYDIS_MNEMONIC_SHLD || mn == ZYDIS_MNEMONIC_SHRD) {
        int bits = ops[0].size;
        bool is_shld = (mn == ZYDIS_MNEMONIC_SHLD);
        if (!em.load_operand("x16", "w16", insn, ops[0], va)) return false;
        em.read_gpr("x17", "w17", ops[1].reg.value);
        bool is_imm = (ops[2].type == ZYDIS_OPERAND_TYPE_IMMEDIATE);
        if (is_imm) {
            uint32_t cnt = static_cast<uint32_t>(ops[2].imm.value.u) & ((bits == 64) ? 63u : 31u);
            if (cnt > 0 && cnt < static_cast<uint32_t>(bits)) {
                if (bits == 64) {
                    if (is_shld) em.fmt("extr x16, x16, x17, #%u", 64u - cnt);
                    else em.fmt("extr x16, x17, x16, #%u", cnt);
                } else {
                    if (is_shld) em.fmt("extr w16, w16, w17, #%u", 32u - cnt);
                    else em.fmt("extr w16, w17, w16, #%u", cnt);
                }
                if (st.flags_live) emit_logical_flags(st, "x16", "w16", bits);
            }
        } else {
            em.read_gpr("x19", "w19", ops[2].reg.value);
            em.fmt("and w19, w19, #%u", (bits == 64) ? 63u : 31u);
            std::string skip = st.next_local_label("shd_zero");
            em.fmt("cbz w19, %s", skip.c_str());
            em.fmt("mov w20, #%d", bits);
            em.line("sub w20, w20, w19");
            if (bits == 64) {
                if (is_shld) { em.line("lsl x21, x16, x19"); em.line("lsr x22, x17, x20"); }
                else { em.line("lsr x21, x16, x19"); em.line("lsl x22, x17, x20"); }
                em.line("orr x16, x21, x22");
            } else {
                if (is_shld) { em.line("lsl w21, w16, w19"); em.line("lsr w22, w17, w20"); }
                else { em.line("lsr w21, w16, w19"); em.line("lsl w22, w17, w20"); }
                em.line("orr w16, w21, w22");
            }
            if (st.flags_live) emit_logical_flags(st, "x16", "w16", bits);
            em.label(skip);
        }
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    if (mn == ZYDIS_MNEMONIC_BT || mn == ZYDIS_MNEMONIC_BTS || mn == ZYDIS_MNEMONIC_BTR || mn == ZYDIS_MNEMONIC_BTC) {
        int bits = ops[0].size;
        if (!em.load_operand("x17", "w17", insn, ops[1], va)) return false;
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!em.compute_ea("x24", insn, ops[0], va)) return false;
            // For memory BT/BTS/BTR/BTC with register bit index, bit offset is signed and adjusts address!
            if (ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                if (bits == 64) {
                    em.line("asr x19, x17, #6");
                    em.line("add x24, x24, x19, lsl #3");
                } else if (bits == 32) {
                    em.line("sxtw x19, w17");
                    em.line("asr x19, x19, #5");
                    em.line("add x24, x24, x19, lsl #2");
                } else {
                    em.line("sxth x19, w17");
                    em.line("asr x19, x19, #4");
                    em.line("add x24, x24, x19, lsl #1");
                }
            }
            em.load_mem("x16", "w16", "x24", bits);
        } else {
            em.read_gpr("x16", "w16", ops[0].reg.value);
        }
        em.fmt("and x19, x17, #%d", bits - 1);
        if (st.flags_live) {
            em.line("lsr x20, x16, x19");
            em.line("and x20, x20, #1");
            em.line("mrs x21, nzcv");
            em.line("bic x21, x21, #(1 << 29)");
            em.line("orr x21, x21, x20, lsl #29");
            em.line("msr nzcv, x21");
            st.cf_mode = CfMode::Direct;
        }
        if (mn != ZYDIS_MNEMONIC_BT) {
            em.line("mov x22, #1");
            em.line("lsl x22, x22, x19");
            if (mn == ZYDIS_MNEMONIC_BTS) em.line("orr x16, x16, x22");
            else if (mn == ZYDIS_MNEMONIC_BTR) em.line("bic x16, x16, x22");
            else em.line("eor x16, x16, x22");
            if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) em.store_mem("x16", "w16", "x24", bits);
            else em.write_gpr(ops[0].reg.value, "x16", "w16");
        }
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_TZCNT || mn == ZYDIS_MNEMONIC_BSF) {
        int bits = ops[0].size;
        if (!em.load_operand("x16", "w16", insn, ops[1], va)) return false;
        if (bits == 64) {
            em.line("rbit x17, x16");
            em.line("clz x17, x17");
        } else if (bits == 32) {
            em.line("rbit w17, w16");
            em.line("clz w17, w17");
        } else {
            em.line("orr w17, w16, #0x10000");
            em.line("rbit w17, w17");
            em.line("clz w17, w17");
        }
        if (st.flags_live) {
            if (mn == ZYDIS_MNEMONIC_TZCNT) {
                // TZCNT: CF = (src == 0), ZF = (dst == 0)
                if (bits == 64) em.line("cmp x16, #0"); else em.line("cmp w16, #0");
                em.line("cset x19, eq"); // CF
                if (bits == 64) em.line("cmp x17, #0"); else em.line("cmp w17, #0");
                em.line("cset x20, eq"); // ZF
                em.line("lsl x21, x20, #30");
                em.line("orr x21, x21, x19, lsl #29");
                em.line("msr nzcv, x21");
                st.cf_mode = CfMode::Direct;
            } else {
                // BSF: ZF = (src == 0)
                if (bits == 64) em.line("cmp x16, #0"); else em.line("cmp w16, #0");
                st.cf_mode = CfMode::SubBorrow;
            }
        }
        if (mn == ZYDIS_MNEMONIC_BSF) {
            // AMD Jaguar / x86-64 leaves dst unmodified when src == 0!
            std::string sk = st.next_local_label("bsf_z");
            if (bits == 64) em.fmt("cbz x16, %s", sk.c_str());
            else em.fmt("cbz w16, %s", sk.c_str());
            if (!em.store_operand(insn, ops[0], va, "x17", "w17")) return false;
            em.label(sk);
            return true;
        }
        return em.store_operand(insn, ops[0], va, "x17", "w17");
    }

    if (mn == ZYDIS_MNEMONIC_LZCNT || mn == ZYDIS_MNEMONIC_BSR) {
        int bits = ops[0].size;
        if (!em.load_operand("x16", "w16", insn, ops[1], va)) return false;
        if (bits == 64) em.line("clz x17, x16");
        else if (bits == 32) em.line("clz w17, w16");
        else { em.line("lsl w17, w16, #16"); em.line("clz w17, w17"); }
        if (mn == ZYDIS_MNEMONIC_BSR) {
            em.fmt("mov w19, #%d", bits - 1);
            em.line("sub w17, w19, w17");
        }
        if (st.flags_live) {
            if (mn == ZYDIS_MNEMONIC_LZCNT) {
                if (bits == 64) em.line("cmp x16, #0"); else em.line("cmp w16, #0");
                em.line("cset x19, eq"); // CF = (src == 0)
                if (bits == 64) em.line("cmp x17, #0"); else em.line("cmp w17, #0");
                em.line("cset x20, eq"); // ZF = (dst == 0)
                em.line("lsl x21, x20, #30");
                em.line("orr x21, x21, x19, lsl #29");
                em.line("msr nzcv, x21");
                st.cf_mode = CfMode::Direct;
            } else {
                if (bits == 64) em.line("cmp x16, #0"); else em.line("cmp w16, #0");
                st.cf_mode = CfMode::SubBorrow;
            }
        }
        if (mn == ZYDIS_MNEMONIC_BSR) {
            // AMD Jaguar / x86-64 leaves dst unmodified when src == 0!
            std::string sk = st.next_local_label("bsr_z");
            if (bits == 64) em.fmt("cbz x16, %s", sk.c_str());
            else em.fmt("cbz w16, %s", sk.c_str());
            if (!em.store_operand(insn, ops[0], va, "x17", "w17")) return false;
            em.label(sk);
            return true;
        }
        return em.store_operand(insn, ops[0], va, "x17", "w17");
    }

    if (mn == ZYDIS_MNEMONIC_POPCNT) {
        int bits = ops[0].size;
        if (!em.load_operand("x16", "w16", insn, ops[1], va)) return false;
        if (bits == 32) em.line("mov w16, w16");
        else if (bits == 16) em.line("uxth w16, w16");
        em.line("fmov d16, x16");
        em.line("cnt v16.8b, v16.8b");
        em.line("addv b16, v16.8b");
        em.line("umov w17, v16.b[0]");
        if (st.flags_live) {
            em.line("cmp w17, #0");
            em.line("cset x20, eq");
            em.line("lsl x20, x20, #30"); // ZF = (src == 0), CF=OF=SF=0
            em.line("msr nzcv, x20");
            st.cf_mode = CfMode::Direct;
        }
        return em.store_operand(insn, ops[0], va, "x17", "w17");
    }

    if (mn == ZYDIS_MNEMONIC_BEXTR) {
        // BEXTR dst, src, ctrl: start = ctrl[7:0], len = ctrl[15:8]
        int bits = ops[0].size;
        if (!em.load_operand("x16", "w16", insn, ops[1], va)) return false;
        if (!em.load_operand("x17", "w17", insn, ops[2], va)) return false;
        em.line("and w19, w17, #0xff");       // start
        em.line("ubfx w20, w17, #8, #8");     // len
        // If start >= bits -> 0; else tmp = src >> start; if len < bits -> tmp &= ((1ULL << len) - 1)
        em.fmt("cmp w19, #%d", bits);
        if (bits == 64) {
            em.line("lsr x21, x16, x19");
            em.line("csel x21, xzr, x21, hs");
            em.line("cmp w20, #64");
            em.line("mov x22, #1");
            em.line("lsl x22, x22, x20");
            em.line("sub x22, x22, #1");
            em.line("and x23, x21, x22");
            em.line("csel x16, x21, x23, hs");
        } else {
            em.line("lsr w21, w16, w19");
            em.line("csel w21, wzr, w21, hs");
            em.line("cmp w20, #32");
            em.line("mov w22, #1");
            em.line("lsl w22, w22, w20");
            em.line("sub w22, w22, #1");
            em.line("and w23, w21, w22");
            em.line("csel w16, w21, w23, hs");
        }
        if (st.flags_live) emit_logical_flags(st, "x16", "w16", bits);
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    if (mn == ZYDIS_MNEMONIC_ANDN) {
        // ANDN dst, src1, src2 -> (~src1) & src2
        int bits = ops[0].size;
        if (!em.load_operand("x16", "w16", insn, ops[1], va)) return false;
        if (!em.load_operand("x17", "w17", insn, ops[2], va)) return false;
        if (bits == 64) em.line("bic x16, x17, x16");
        else em.line("bic w16, w17, w16");
        if (st.flags_live) emit_logical_flags(st, "x16", "w16", bits);
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    if (mn == ZYDIS_MNEMONIC_BLSI) {
        // BLSI dst, src -> (-src) & src; ZF=(dst==0), SF=msb(dst), CF=(src!=0), OF=0
        int bits = ops[0].size;
        if (!em.load_operand("x17", "w17", insn, ops[1], va)) return false;
        if (bits == 64) { em.line("neg x16, x17"); em.line("and x16, x16, x17"); }
        else { em.line("neg w16, w17"); em.line("and w16, w16, w17"); }
        if (st.flags_live) {
            if (bits == 64) em.line("tst x16, x16"); else em.line("tst w16, w16");
            em.line("mrs x20, nzcv");
            if (bits == 64) em.line("cmp x17, #0"); else em.line("cmp w17, #0");
            em.line("cset x21, ne");
            em.line("orr x20, x20, x21, lsl #29");
            em.line("msr nzcv, x20");
            st.cf_mode = CfMode::Direct;
        }
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    if (mn == ZYDIS_MNEMONIC_BLSR) {
        // BLSR dst, src -> (src - 1) & src; ZF=(dst==0), SF=msb(dst), CF=(src==0), OF=0
        int bits = ops[0].size;
        if (!em.load_operand("x17", "w17", insn, ops[1], va)) return false;
        if (bits == 64) { em.line("sub x16, x17, #1"); em.line("and x16, x16, x17"); }
        else { em.line("sub w16, w17, #1"); em.line("and w16, w16, w17"); }
        if (st.flags_live) {
            if (bits == 64) em.line("tst x16, x16"); else em.line("tst w16, w16");
            em.line("mrs x20, nzcv");
            if (bits == 64) em.line("cmp x17, #0"); else em.line("cmp w17, #0");
            em.line("cset x21, eq");
            em.line("orr x20, x20, x21, lsl #29");
            em.line("msr nzcv, x20");
            st.cf_mode = CfMode::Direct;
        }
        return em.store_operand(insn, ops[0], va, "x16", "w16");
    }

    // ------------------------------------------------------------------
    // 9. Flag Manipulation & Timing / CPUID
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_CLD) { em.fmt("str wzr, [x28, #0x%x]", kCtxDfOff); return true; }
    if (mn == ZYDIS_MNEMONIC_STD) { em.line("mov w16, #1"); em.fmt("str w16, [x28, #0x%x]", kCtxDfOff); return true; }
    if (mn == ZYDIS_MNEMONIC_CLC) {
        em.line("mrs x20, nzcv");
        if (st.cf_mode == CfMode::SubBorrow) em.line("orr x20, x20, #(1 << 29)");
        else em.line("bic x20, x20, #(1 << 29)");
        em.line("msr nzcv, x20");
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_STC) {
        em.line("mrs x20, nzcv");
        if (st.cf_mode == CfMode::SubBorrow) em.line("bic x20, x20, #(1 << 29)");
        else em.line("orr x20, x20, #(1 << 29)");
        em.line("msr nzcv, x20");
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_CMC) { em.flip_carry_flag(); return true; }

    if (mn == ZYDIS_MNEMONIC_RDTSC || mn == ZYDIS_MNEMONIC_RDTSCP) {
        em.line("mrs x16, cntvct_el0");
        em.line("mov w0, w16");       // EAX = low 32 bits
        em.line("lsr x2, x16, #32");  // EDX = high 32 bits
        if (mn == ZYDIS_MNEMONIC_RDTSCP) em.line("mov x1, xzr"); // ECX = 0
        return true;
    }
    if (mn == ZYDIS_MNEMONIC_CPUID) {
        em.line("mov x24, xzr");
        em.line("mov x25, xzr");
        st.emit_helper_call("ds2_helper_cpuid");
        return true;
    }

    // ------------------------------------------------------------------
    // 10. String Ops (REP MOVSB/W/D/Q, REP STOSB/W/D/Q, REPE CMPS*, REPNE SCAS*, LODS*)
    // ------------------------------------------------------------------
    if (mn == ZYDIS_MNEMONIC_MOVSB || mn == ZYDIS_MNEMONIC_MOVSW ||
        mn == ZYDIS_MNEMONIC_MOVSD || mn == ZYDIS_MNEMONIC_MOVSQ) {
        // Distinguish scalar SSE `movsd xmm, ...` from string `movsd`!
        if (mn == ZYDIS_MNEMONIC_MOVSD && insn.operand_count_visible >= 2 &&
            (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER || ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER)) {
            return lift_simd_or_x87_insn(st, insn, ops, va);
        }
        int sz = (mn == ZYDIS_MNEMONIC_MOVSB) ? 1 : (mn == ZYDIS_MNEMONIC_MOVSW ? 2 : (mn == ZYDIS_MNEMONIC_MOVSD ? 4 : 8));
        bool is_rep = (insn.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE)) != 0;
        std::string lp = st.next_local_label("movs_lp");
        std::string done = st.next_local_label("movs_dn");
        std::string df_pos = st.next_local_label("movs_df");
        // x19 = step (+sz if df==0, -sz if df==1) without touching NZCV!
        em.fmt("ldr w20, [x28, #0x%x]", kCtxDfOff);
        em.fmt("mov x19, #%d", sz);
        em.fmt("cbz w20, %s", df_pos.c_str());
        em.fmt("mov x19, #-%d", sz);
        em.label(df_pos);
        if (is_rep) {
            em.fmt("cbz x1, %s", done.c_str());
            em.label(lp);
        }
        em.load_mem("x16", "w16", "x6", sz * 8);  // [RSI]
        em.store_mem("x16", "w16", "x7", sz * 8); // [RDI]
        em.line("add x6, x6, x19");
        em.line("add x7, x7, x19");
        if (is_rep) {
            em.line("sub x1, x1, #1");
            em.fmt("cbnz x1, %s", lp.c_str());
            em.label(done);
        }
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_STOSB || mn == ZYDIS_MNEMONIC_STOSW ||
        mn == ZYDIS_MNEMONIC_STOSD || mn == ZYDIS_MNEMONIC_STOSQ) {
        int sz = (mn == ZYDIS_MNEMONIC_STOSB) ? 1 : (mn == ZYDIS_MNEMONIC_STOSW ? 2 : (mn == ZYDIS_MNEMONIC_STOSD ? 4 : 8));
        bool is_rep = (insn.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE)) != 0;
        std::string lp = st.next_local_label("stos_lp");
        std::string done = st.next_local_label("stos_dn");
        std::string df_pos = st.next_local_label("stos_df");
        em.fmt("ldr w20, [x28, #0x%x]", kCtxDfOff);
        em.fmt("mov x19, #%d", sz);
        em.fmt("cbz w20, %s", df_pos.c_str());
        em.fmt("mov x19, #-%d", sz);
        em.label(df_pos);
        if (is_rep) {
            em.fmt("cbz x1, %s", done.c_str());
            em.label(lp);
        }
        em.store_mem("x0", "w0", "x7", sz * 8);
        em.line("add x7, x7, x19");
        if (is_rep) {
            em.line("sub x1, x1, #1");
            em.fmt("cbnz x1, %s", lp.c_str());
            em.label(done);
        }
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_CMPSB || mn == ZYDIS_MNEMONIC_CMPSW ||
        mn == ZYDIS_MNEMONIC_CMPSD || mn == ZYDIS_MNEMONIC_CMPSQ) {
        int sz = (mn == ZYDIS_MNEMONIC_CMPSB) ? 1 : (mn == ZYDIS_MNEMONIC_CMPSW ? 2 : (mn == ZYDIS_MNEMONIC_CMPSD ? 4 : 8));
        bool repe = (insn.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE)) != 0;
        bool repne = (insn.attributes & ZYDIS_ATTRIB_HAS_REPNE) != 0;
        std::string lp = st.next_local_label("cmps_lp");
        std::string done = st.next_local_label("cmps_dn");
        std::string df_pos = st.next_local_label("cmps_df");
        // Use x25 for DF step because 8/16-bit emit_add_sub_cmp clobbers w19/w20!
        em.fmt("ldr w20, [x28, #0x%x]", kCtxDfOff);
        em.fmt("mov x25, #%d", sz);
        em.fmt("cbz w20, %s", df_pos.c_str());
        em.fmt("mov x25, #-%d", sz);
        em.label(df_pos);
        if (repe || repne) {
            em.fmt("cbz x1, %s", done.c_str());
            em.label(lp);
        }
        em.load_mem("x16", "w16", "x6", sz * 8); // [RSI]
        em.load_mem("x17", "w17", "x7", sz * 8); // [RDI]
        em.line("add x6, x6, x25");
        em.line("add x7, x7, x25");
        emit_add_sub_cmp(st, ZYDIS_MNEMONIC_CMP, sz * 8, true);
        if (repe || repne) {
            em.line("sub x1, x1, #1");
            em.fmt("cbz x1, %s", done.c_str());
            em.fmt("b.%s %s", repe ? "eq" : "ne", lp.c_str());
            em.label(done);
        }
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_SCASB || mn == ZYDIS_MNEMONIC_SCASW ||
        mn == ZYDIS_MNEMONIC_SCASD || mn == ZYDIS_MNEMONIC_SCASQ) {
        int sz = (mn == ZYDIS_MNEMONIC_SCASB) ? 1 : (mn == ZYDIS_MNEMONIC_SCASW ? 2 : (mn == ZYDIS_MNEMONIC_SCASD ? 4 : 8));
        bool repe = (insn.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE)) != 0;
        bool repne = (insn.attributes & ZYDIS_ATTRIB_HAS_REPNE) != 0;
        std::string lp = st.next_local_label("scas_lp");
        std::string done = st.next_local_label("scas_dn");
        std::string df_pos = st.next_local_label("scas_df");
        // Use x25 for DF step because 8/16-bit emit_add_sub_cmp clobbers w19/w20!
        em.fmt("ldr w20, [x28, #0x%x]", kCtxDfOff);
        em.fmt("mov x25, #%d", sz);
        em.fmt("cbz w20, %s", df_pos.c_str());
        em.fmt("mov x25, #-%d", sz);
        em.label(df_pos);
        if (repe || repne) {
            em.fmt("cbz x1, %s", done.c_str());
            em.label(lp);
        }
        em.line("mov x16, x0");
        em.load_mem("x17", "w17", "x7", sz * 8);
        em.line("add x7, x7, x25");
        emit_add_sub_cmp(st, ZYDIS_MNEMONIC_CMP, sz * 8, true);
        if (repe || repne) {
            em.line("sub x1, x1, #1");
            em.fmt("cbz x1, %s", done.c_str());
            em.fmt("b.%s %s", repe ? "eq" : "ne", lp.c_str());
            em.label(done);
        }
        return true;
    }

    if (mn == ZYDIS_MNEMONIC_LODSB || mn == ZYDIS_MNEMONIC_LODSW ||
        mn == ZYDIS_MNEMONIC_LODSD || mn == ZYDIS_MNEMONIC_LODSQ) {
        int sz = (mn == ZYDIS_MNEMONIC_LODSB) ? 1 : (mn == ZYDIS_MNEMONIC_LODSW ? 2 : (mn == ZYDIS_MNEMONIC_LODSD ? 4 : 8));
        em.load_mem("x16", "w16", "x6", sz * 8);
        if (sz == 8) em.line("mov x0, x16");
        else if (sz == 4) em.line("mov w0, w16");
        else em.fmt("bfi x0, x16, #0, #%d", sz * 8);
        std::string df_pos = st.next_local_label("lods_df");
        em.fmt("ldr w20, [x28, #0x%x]", kCtxDfOff);
        em.fmt("mov x19, #%d", sz);
        em.fmt("cbz w20, %s", df_pos.c_str());
        em.fmt("mov x19, #-%d", sz);
        em.label(df_pos);
        em.line("add x6, x6, x19");
        return true;
    }

    // ------------------------------------------------------------------
    // 11. Delegate SSE / AVX1 / x87 instructions to lifter_simd.cpp
    // ------------------------------------------------------------------
    return lift_simd_or_x87_insn(st, insn, ops, va);
}

// Recover basic blocks + PIC switch tables + backward flag liveness for a single function,
// then emit complete ARM64 assembly for it!
bool lift_function_impl(const uint8_t* mem,
                        size_t mem_size,
                        uint64_t fn_start,
                        uint64_t fn_end,
                        const std::vector<uint64_t>& landing_pads,
                        const std::string& symbol_name,
                        const BootImage* img,
                        const std::unordered_map<uint64_t, PltStub>* plt_map,
                        const std::unordered_set<uint64_t>* known_funcs,
                        const std::unordered_map<uint64_t, uint64_t>* native_import_target,
                        const std::unordered_set<uint64_t>* noreturn_targets,
                        Arm64Emitter& em,
                        LiftStats& stats,
                        bool emit_comments, bool sentinel_sites = false) {
    ZydisDecoder decoder;
    ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    ZydisFormatter formatter;
    if (emit_comments) ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);

    // Phase A: CFG-guided BFS disassembly of reachable instructions in [fn_start, fn_end)
    std::map<uint64_t, LiftedInsn> decoded;
    std::unordered_set<uint64_t> block_starts;
    std::deque<uint64_t> bb_q, call_ft_q;
    std::unordered_set<uint64_t> bb_queued;
    std::vector<std::pair<uint64_t, uint64_t>> data_ranges;
    std::unordered_map<ZydisRegister, std::vector<std::pair<uint64_t, uint64_t>>> fn_rip_leas;
    std::unordered_map<uint64_t, uint32_t> pred_cmp_bounds;
    std::unordered_map<uint64_t, SwitchTableInfo> switch_by_jmp;
    std::unordered_map<uint64_t, ZydisRegister> switch_save_idx_at_load;

    auto in_data = [&](uint64_t va) -> bool {
        for (const auto& [ds, de] : data_ranges) if (va >= ds && va < de) return true;
        return false;
    };
    auto enqueue = [&](uint64_t va, bool call_ft = false) {
        if (va < fn_start || va >= fn_end) return;
        block_starts.insert(va);
        if (bb_queued.count(va) || decoded.count(va)) return;
        bb_queued.insert(va);
        if (call_ft) call_ft_q.push_back(va);
        else bb_q.push_back(va);
    };

    enqueue(fn_start);
    for (uint64_t lp : landing_pads) enqueue(lp);

    bool has_calls = false;
    bool uses_ymm256 = false;
    std::vector<LiftedInsn*> cur_block;

    while (!bb_q.empty() || !call_ft_q.empty()) {
        uint64_t bb = 0;
        bool from_call_ft = false;
        if (!bb_q.empty()) { bb = bb_q.front(); bb_q.pop_front(); }
        else { bb = call_ft_q.front(); call_ft_q.pop_front(); from_call_ft = true; }
        if (decoded.count(bb) || in_data(bb)) continue;
        if (from_call_ft) {
            uint64_t probe = bb;
            while (probe < fn_end && probe < mem_size && (mem[probe] == 0x90 || mem[probe] == 0xCC || mem[probe] == 0x00)) ++probe;
            if (probe >= fn_end || in_data(probe)) continue;
        }

        cur_block.clear();
        uint64_t at = bb;
        while (at < fn_end && at < mem_size && !decoded.count(at) && !in_data(at)) {
            LiftedInsn li;
            li.va = at;
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, mem + at, std::min(fn_end, uint64_t(mem_size)) - at, &li.insn, li.ops))) {
                break;
            }
            li.len = li.insn.length;
            if (li.insn.avx.vector_length == 256) uses_ymm256 = true;
            for (uint8_t o = 0; o < li.insn.operand_count_visible; ++o) {
                if (is_ymm_operand(li.ops[o])) uses_ymm256 = true;
            }

            if (li.insn.mnemonic == ZYDIS_MNEMONIC_LEA &&
                li.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                li.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                li.ops[1].mem.base == ZYDIS_REGISTER_RIP) {
                ZyanU64 abs = 0;
                if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&li.insn, &li.ops[1], at, &abs))) {
                    ZydisRegister r64 = canonical_gpr64(li.ops[0].reg.value);
                    if (r64 != ZYDIS_REGISTER_NONE) fn_rip_leas[r64].emplace_back(at, abs);
                }
            }

            auto [it, _] = decoded.emplace(at, li);
            cur_block.push_back(&it->second);
            uint64_t next_va = at + li.len;
            const auto cat = li.insn.meta.category;

            if (cat == ZYDIS_CATEGORY_RET || li.insn.mnemonic == ZYDIS_MNEMONIC_UD2 ||
                li.insn.mnemonic == ZYDIS_MNEMONIC_UD0 || li.insn.mnemonic == ZYDIS_MNEMONIC_HLT ||
                li.insn.mnemonic == ZYDIS_MNEMONIC_INT3) {
                break;
            }
            if (cat == ZYDIS_CATEGORY_CALL) {
                has_calls = true;
                bool is_nr = false;
                if (li.ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && noreturn_targets) {
                    ZyanU64 tgt = 0;
                    if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&li.insn, &li.ops[0], at, &tgt)) && noreturn_targets->count(tgt)) {
                        is_nr = true;
                    }
                }
                if (!is_nr) enqueue(next_va, true);
                break;
            }
            if (cat == ZYDIS_CATEGORY_COND_BR) {
                ZyanU64 tgt = 0;
                if (li.ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                    ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&li.insn, &li.ops[0], at, &tgt))) {
                    if (cur_block.size() >= 2) {
                        const auto& cmp = *cur_block[cur_block.size() - 2];
                        if (cmp.insn.mnemonic == ZYDIS_MNEMONIC_CMP && cmp.ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                            uint64_t imm = cmp.ops[1].imm.value.u;
                            if (imm < 4096) {
                                if (li.insn.mnemonic == ZYDIS_MNEMONIC_JNBE) pred_cmp_bounds[next_va] = static_cast<uint32_t>(imm + 1);
                                else if (li.insn.mnemonic == ZYDIS_MNEMONIC_JNB) pred_cmp_bounds[next_va] = static_cast<uint32_t>(imm);
                                else if (li.insn.mnemonic == ZYDIS_MNEMONIC_JBE) pred_cmp_bounds[tgt] = static_cast<uint32_t>(imm + 1);
                                else if (li.insn.mnemonic == ZYDIS_MNEMONIC_JB) pred_cmp_bounds[tgt] = static_cast<uint32_t>(imm);
                            }
                        }
                    }
                    if (tgt >= fn_start && tgt < fn_end && (!plt_map || !plt_map->count(tgt))) {
                        enqueue(tgt);
                    }
                }
                enqueue(next_va);
                break;
            }
            if (cat == ZYDIS_CATEGORY_UNCOND_BR) {
                if (li.ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    ZyanU64 tgt = 0;
                    if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&li.insn, &li.ops[0], at, &tgt))) {
                        if (tgt >= fn_start && tgt < fn_end && (!plt_map || !plt_map->count(tgt)) &&
                            !(tgt != fn_start && known_funcs && known_funcs->count(tgt))) {
                            enqueue(tgt);
                        }
                    }
                    break;
                }
                // Try matching PIC jump table in `cur_block`
                if (img && li.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                    ZydisRegister target_reg = canonical_gpr64(li.ops[0].reg.value);
                    size_t n = cur_block.size();
                    size_t add_pos = n;
                    for (size_t k = n - 1; k-- > 0;) {
                        const auto& d = *cur_block[k];
                        if (d.insn.mnemonic == ZYDIS_MNEMONIC_ADD && d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                            d.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER && canonical_gpr64(d.ops[0].reg.value) == target_reg) {
                            add_pos = k; break;
                        }
                        if (d.insn.mnemonic == ZYDIS_MNEMONIC_LEA && d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                            canonical_gpr64(d.ops[0].reg.value) == target_reg && d.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                            d.ops[1].mem.base != ZYDIS_REGISTER_NONE && d.ops[1].mem.index != ZYDIS_REGISTER_NONE && d.ops[1].mem.scale <= 1) {
                            add_pos = k; break;
                        }
                    }
                    if (add_pos < n) {
                        ZydisRegister ca = (cur_block[add_pos]->insn.mnemonic == ZYDIS_MNEMONIC_ADD)
                                               ? canonical_gpr64(cur_block[add_pos]->ops[0].reg.value)
                                               : canonical_gpr64(cur_block[add_pos]->ops[1].mem.base);
                        ZydisRegister cb = (cur_block[add_pos]->insn.mnemonic == ZYDIS_MNEMONIC_ADD)
                                               ? canonical_gpr64(cur_block[add_pos]->ops[1].reg.value)
                                               : canonical_gpr64(cur_block[add_pos]->ops[1].mem.index);
                        ZydisRegister base_reg = ZYDIS_REGISTER_NONE, idx_reg = ZYDIS_REGISTER_NONE;
                        int64_t load_disp = 0;
                        size_t load_pos = n;
                        for (size_t k = add_pos; k-- > 0;) {
                            const auto& d = *cur_block[k];
                            if ((d.insn.mnemonic == ZYDIS_MNEMONIC_MOVSXD || d.insn.mnemonic == ZYDIS_MNEMONIC_MOV) &&
                                d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER && d.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                                d.ops[1].size == 32 && (d.ops[1].mem.scale == 4 || d.ops[1].mem.scale == 1)) {
                                ZydisRegister dst = canonical_gpr64(d.ops[0].reg.value);
                                ZydisRegister mb = canonical_gpr64(d.ops[1].mem.base);
                                if ((dst == ca && mb == cb) || (dst == cb && mb == ca)) {
                                    base_reg = mb;
                                    idx_reg = canonical_gpr64(d.ops[1].mem.index);
                                    load_disp = d.ops[1].mem.disp.has_displacement ? d.ops[1].mem.disp.value : 0;
                                    load_pos = k;
                                    break;
                                }
                            }
                        }
                        if (load_pos < n && base_reg != ZYDIS_REGISTER_NONE && idx_reg != ZYDIS_REGISTER_NONE) {
                            uint64_t base_va = 0;
                            ZydisRegister tracked_base = base_reg;
                            for (size_t k = load_pos; k-- > 0;) {
                                const auto& d = *cur_block[k];
                                if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV &&
                                    d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                                    d.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                                    canonical_gpr64(d.ops[0].reg.value) == tracked_base) {
                                    tracked_base = canonical_gpr64(d.ops[1].reg.value);
                                    continue;
                                }
                                if (d.insn.mnemonic == ZYDIS_MNEMONIC_LEA && d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                                    canonical_gpr64(d.ops[0].reg.value) == tracked_base && d.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                                    d.ops[1].mem.base == ZYDIS_REGISTER_RIP) {
                                    ZyanU64 abs = 0;
                                    if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &d.ops[1], d.va, &abs))) {
                                        base_va = abs; break;
                                    }
                                }
                            }
                            std::vector<uint64_t> cand_bases;
                            if (base_va) {
                                cand_bases.push_back(base_va);
                            } else {
                                auto lit = fn_rip_leas.find(tracked_base);
                                if (lit != fn_rip_leas.end()) {
                                    uint64_t load_va = cur_block[load_pos]->va;
                                    auto sorted = lit->second;
                                    std::sort(sorted.begin(), sorted.end(), [load_va](const auto& a, const auto& b) {
                                        bool a_pre = a.first < load_va;
                                        bool b_pre = b.first < load_va;
                                        if (a_pre != b_pre) return a_pre;
                                        return a_pre ? (a.first > b.first) : (a.first < b.first);
                                    });
                                    for (const auto& [_, abs] : sorted) {
                                        if (std::find(cand_bases.begin(), cand_bases.end(), abs) == cand_bases.end())
                                            cand_bases.push_back(abs);
                                    }
                                }
                            }
                            uint32_t max_n = 4096;
                            auto bi = pred_cmp_bounds.find(bb);
                            if (bi != pred_cmp_bounds.end() && bi->second >= 2) max_n = bi->second;
                            for (uint64_t cand_base : cand_bases) {
                                uint64_t tbl_va = static_cast<uint64_t>(static_cast<int64_t>(cand_base) + load_disp);
                                SwitchTableInfo sw;
                                sw.jmp_va = at;
                                sw.load_va = cur_block[load_pos]->va;
                                sw.index_reg = idx_reg;
                                sw.table_va = tbl_va;
                                for (uint32_t i = 0; i < max_n; ++i) {
                                    uint64_t eva = tbl_va + uint64_t(i) * 4;
                                    if (tbl_va >= fn_start && tbl_va < fn_end && eva + 4 > fn_end) break;
                                    int32_t rel = 0;
                                    if (!img->read_i32(eva, rel)) break;
                                    uint64_t t = static_cast<uint64_t>(static_cast<int64_t>(cand_base) + rel);
                                    if (t < fn_start || t >= fn_end) break;
                                    if (tbl_va >= fn_start && tbl_va < fn_end && t >= tbl_va) break;
                                    sw.targets.push_back(t);
                                }
                                if (sw.targets.size() >= 2) {
                                    data_ranges.emplace_back(tbl_va, tbl_va + uint64_t(sw.targets.size()) * 4);
                                    for (uint64_t t : sw.targets) enqueue(t);
                                    switch_save_idx_at_load[sw.load_va] = idx_reg;
                                    switch_by_jmp[at] = std::move(sw);
                                    ++stats.pic_tables_lifted;
                                    break;
                                }
                            }
                        }
                    }
                }
                break;
            }
            at = next_va;
        }
    }

    if (decoded.empty()) return false;

    // Ensure every non-adjacent fallthrough target is also marked as a block start (handles overlapping decode edges)
    for (auto it = decoded.begin(); it != decoded.end(); ++it) {
        const auto& li = it->second;
        uint64_t ft = li.va + li.len;
        auto nxt = std::next(it);
        if (decoded.count(ft) && (nxt == decoded.end() || nxt->first != ft)) {
            block_starts.insert(ft);
        }
    }

    // Phase B: Partition decoded instructions into contiguous basic blocks sorted by VA,
    // and run backward intra-block flag liveness analysis!
    std::vector<std::vector<LiftedInsn*>> blocks;
    std::unordered_set<uint64_t> emitted_bb_starts;
    {
        std::vector<LiftedInsn*> cur;
        uint64_t prev_end = 0;
        for (auto& [va, li] : decoded) {
            bool split = cur.empty() || va != prev_end || block_starts.count(va);
            if (split && !cur.empty()) {
                emitted_bb_starts.insert(cur.front()->va);
                blocks.push_back(std::move(cur));
                cur.clear();
            }
            cur.push_back(&li);
            prev_end = va + li.len;
            const auto cat = li.insn.meta.category;
            if (cat == ZYDIS_CATEGORY_RET || cat == ZYDIS_CATEGORY_COND_BR ||
                cat == ZYDIS_CATEGORY_UNCOND_BR || cat == ZYDIS_CATEGORY_CALL ||
                li.insn.mnemonic == ZYDIS_MNEMONIC_UD2 || li.insn.mnemonic == ZYDIS_MNEMONIC_HLT) {
                emitted_bb_starts.insert(cur.front()->va);
                blocks.push_back(std::move(cur));
                cur.clear();
            }
        }
        if (!cur.empty()) {
            emitted_bb_starts.insert(cur.front()->va);
            blocks.push_back(std::move(cur));
        }
    }

    // Intra-block backward flag liveness
    for (auto& blk : blocks) {
        // Conservative at block exit: if block ends in RET/CALL/UD2, flags are dead (except CALL doesn't expect flags).
        // If block ends in Jcc/JMP/fallthrough, assume flags live out (except PF rarely live across blocks!).
        bool live_any = true, live_cf = true, live_pf = false;
        const auto& last = blk.back()->insn;
        if (last.meta.category == ZYDIS_CATEGORY_RET || last.meta.category == ZYDIS_CATEGORY_CALL ||
            last.mnemonic == ZYDIS_MNEMONIC_UD2 || last.mnemonic == ZYDIS_MNEMONIC_INT3) {
            live_any = live_cf = live_pf = false;
        }
        for (size_t k = blk.size(); k-- > 0;) {
            auto* li = blk[k];
            li->flags_live_after = live_any;
            li->cf_live_after = live_cf;
            li->pf_live_after = live_pf;

            const auto* cf_info = li->insn.cpu_flags;
            const auto lmn = li->insn.mnemonic;
            // Variable-count shifts/rotates preserve all flags when CL==0, so never kill upstream flag liveness!
            bool may_preserve_flags =
                (lmn == ZYDIS_MNEMONIC_SHL || lmn == ZYDIS_MNEMONIC_SHR || lmn == ZYDIS_MNEMONIC_SAR ||
                 lmn == ZYDIS_MNEMONIC_ROL || lmn == ZYDIS_MNEMONIC_ROR ||
                 lmn == ZYDIS_MNEMONIC_SHLD || lmn == ZYDIS_MNEMONIC_SHRD) &&
                li->insn.operand_count_visible >= 2 &&
                li->ops[li->insn.operand_count_visible - 1].type == ZYDIS_OPERAND_TYPE_REGISTER;
            if (cf_info) {
                ZydisAccessedFlagsMask written = cf_info->modified | cf_info->set_0 | cf_info->set_1 | cf_info->undefined;
                ZydisAccessedFlagsMask read = cf_info->tested;
                // If instruction overwrites all core flags (CF|ZF|SF|OF), kill upstream liveness before adding reads
                constexpr ZydisAccessedFlagsMask kCore = ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_ZF | ZYDIS_CPUFLAG_SF | ZYDIS_CPUFLAG_OF;
                if (!may_preserve_flags) {
                    if ((written & kCore) == kCore) {
                        live_any = false;
                        live_cf = false;
                    }
                    if (written & ZYDIS_CPUFLAG_PF) live_pf = false;
                }

                if (read & (kCore | ZYDIS_CPUFLAG_PF)) live_any = true;
                if (read & ZYDIS_CPUFLAG_CF) live_cf = true;
                if (read & ZYDIS_CPUFLAG_PF) live_pf = true;
            }
            // PUSHFQ reads all flags!
            if (li->insn.mnemonic == ZYDIS_MNEMONIC_PUSHFQ) {
                live_any = live_cf = live_pf = true;
            }
        }
    }

    // Phase C: Emit ARM64 assembly for this function!
    FuncLiftState st{em};
    st.img = img;
    st.fn_start = fn_start;
    st.fn_end = fn_end;
    st.is_leaf = !has_calls;
    st.uses_ymm256 = uses_ymm256;
    st.stats = &stats;
    st.plt_map = plt_map;
    st.known_funcs = known_funcs;
    st.native_import_target = native_import_target;

    em.line(".align 4");
    std::string va_sym = st.func_symbol(fn_start);
    if (va_sym != symbol_name) {
        em.fmt(".globl SYM(%s)", va_sym.c_str());
        em.label(std::string("SYM(") + va_sym + ")");
    }
    em.fmt(".globl SYM(%s)", symbol_name.c_str());
    em.label(std::string("SYM(") + symbol_name + ")");

    // Prologue: save {x30, x16} (native LR + expected guest return VA) in 1 instruction!
    em.line("stp x30, x16, [sp, #-16]!");

    // Branch to fn_start label if first block isn't fn_start
    if (blocks.front().front()->va != fn_start) {
        em.fmt("b %s", st.bb_label(fn_start).c_str());
    }

    for (size_t bi = 0; bi < blocks.size(); ++bi) {
        const auto& blk = blocks[bi];
        uint64_t bva = blk.front()->va;
        em.label(st.bb_label(bva));
        st.cf_mode = CfMode::SubBorrow; // Canonical inter-block CF polarity!
        ++stats.blocks_lifted;

        for (size_t ii = 0; ii < blk.size(); ++ii) {
            const auto& li = *blk[ii];
            const auto& insn = li.insn;
            const auto* ops = li.ops;
            st.flags_live = li.flags_live_after;
            st.cf_live = li.cf_live_after;
            st.pf_live = li.pf_live_after;
            ++stats.insns_lifted;

            if (emit_comments) {
                char txt[128];
                ZydisFormatterFormatInstruction(&formatter, &insn, ops, insn.operand_count_visible, txt, sizeof(txt), li.va, ZYAN_NULL);
                char hdr[160];
                std::snprintf(hdr, sizeof(hdr), "0x%" PRIx64 ": %s", li.va, txt);
                em.comment(hdr);
            }

            // If this instruction is the `movsxd` load of a recovered PIC switch table, snapshot `index_reg` into x23!
            auto sw_idx_it = switch_save_idx_at_load.find(li.va);
            if (sw_idx_it != switch_save_idx_at_load.end()) {
                int idx = em.gpr_index(sw_idx_it->second);
                if (idx >= 0) em.fmt("mov x23, %s", em.xreg(idx));
            }

            const auto cat = insn.meta.category;
            uint64_t next_va = li.va + li.len;

            // Bundle-only guest callbacks. Both entry sites can return early.
            if (sentinel_sites && (li.va == 0x296420 || li.va == 0x4ac040 || li.va == 0x4ac0b0)) {
                em.mov_imm32("w24", static_cast<uint32_t>(li.va));
                st.emit_helper_call("ds2_helper_sentinel");
                if (li.va != 0x296420) {
                    const auto resume = st.next_local_label("sentinel_resume");
                    em.fmt("cbz x17, %s", resume.c_str());
                    em.line("ldr x17, [x4], #8");
                    em.line("ldp x30, x16, [sp], #16");
                    em.line("cmp x17, x16");
                    em.line("b.ne 1f");
                    em.line("ret");
                    em.line("1:");
                    em.line("b SYM(ds2_ret_mismatch)");
                    em.label(resume);
                }
            }

            // --- RET ---
            if (cat == ZYDIS_CATEGORY_RET) {
                uint64_t pop_extra = (insn.operand_count_visible >= 1 && ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                                         ? ops[0].imm.value.u
                                         : 0;
                em.line("ldr x17, [x4], #8");
                if (pop_extra) em.add_imm64("x4", "x4", static_cast<int64_t>(pop_extra));
                em.line("ldp x30, x16, [sp], #16");
                em.line("cmp x17, x16");
                em.line("b.ne 1f");
                em.line("ret");
                em.line("1:");
                em.line("b SYM(ds2_ret_mismatch)");
                continue;
            }

            // --- CALL ---
            if (cat == ZYDIS_CATEGORY_CALL) {
                // Push guest return VA (image_base + next_va) onto guest stack [x4] AND pass in x16!
                st.emit_guest_va("x16", next_va);
                em.line("str x16, [x4, #-8]!");

                if (ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    ZyanU64 tgt = 0;
                    if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&insn, &ops[0], li.va, &tgt))) {
                        // Direct PLT stub? Resolve statically to native PRX function or host import thunk!
                        if (plt_map && plt_map->count(tgt)) {
                            uint64_t imp_idx = plt_map->at(tgt).import_index;
                            if (native_import_target && native_import_target->count(imp_idx)) {
                                uint64_t nva = native_import_target->at(imp_idx);
                                if (!known_funcs || known_funcs->count(nva)) {
                                    em.fmt("bl SYM(%s)", st.func_symbol(nva).c_str());
                                } else {
                                    st.emit_guest_va("x17", nva);
                                    em.line("bl SYM(ds2_call_dispatch)");
                                }
                            } else {
                                em.fmt("bl SYM(ds2_imp_%" PRIu64 ")", imp_idx);
                            }
                        } else if (!known_funcs || known_funcs->count(tgt)) {
                            em.fmt("bl SYM(%s)", st.func_symbol(tgt).c_str());
                        } else {
                            st.emit_guest_va("x17", tgt);
                            em.line("bl SYM(ds2_call_dispatch)");
                        }
                        continue;
                    }
                }
                // Indirect call: load target guest VA into x17, call ds2_call_dispatch (preserves x16 & x30!)
                em.load_operand("x17", "w17", insn, ops[0], li.va);
                em.line("bl SYM(ds2_call_dispatch)");
                continue;
            }

            // --- CONDITIONAL BRANCH ---
            if (cat == ZYDIS_CATEGORY_COND_BR) {
                if (insn.mnemonic == ZYDIS_MNEMONIC_JRCXZ || insn.mnemonic == ZYDIS_MNEMONIC_JECXZ ||
                    insn.mnemonic == ZYDIS_MNEMONIC_LOOP || insn.mnemonic == ZYDIS_MNEMONIC_LOOPE ||
                    insn.mnemonic == ZYDIS_MNEMONIC_LOOPNE) {
                    ZyanU64 tgt = 0;
                    ZydisCalcAbsoluteAddress(&insn, &ops[0], li.va, &tgt);
                    if (!emitted_bb_starts.count(tgt)) continue;
                    if (insn.mnemonic == ZYDIS_MNEMONIC_JRCXZ) {
                        em.fmt("cbz x1, %s", st.bb_label(tgt).c_str());
                    } else if (insn.mnemonic == ZYDIS_MNEMONIC_JECXZ) {
                        em.fmt("cbz w1, %s", st.bb_label(tgt).c_str());
                    } else if (insn.mnemonic == ZYDIS_MNEMONIC_LOOP) {
                        em.line("sub x1, x1, #1");
                        em.fmt("cbnz x1, %s", st.bb_label(tgt).c_str());
                    } else {
                        std::string skip = st.next_local_label("lp_sk");
                        em.line("sub x1, x1, #1");
                        em.fmt("cbz x1, %s", skip.c_str());
                        em.fmt("b.%s %s", (insn.mnemonic == ZYDIS_MNEMONIC_LOOPE) ? "eq" : "ne", st.bb_label(tgt).c_str());
                        em.label(skip);
                    }
                    continue;
                }

                ZyanU64 tgt = 0;
                if (ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                    ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&insn, &ops[0], li.va, &tgt))) {
                    // Normalize CF to canonical SubBorrow if flags are live out into successors!
                    if (li.cf_live_after) em.ensure_cf_mode(st.cf_mode, CfMode::SubBorrow);
                    if (tgt >= fn_start && tgt < fn_end && (!plt_map || !plt_map->count(tgt)) && emitted_bb_starts.count(tgt)) {
                        em.emit_branch_cc(insn.mnemonic, st.cf_mode, st.bb_label(tgt));
                    } else {
                        // Rare conditional tail call to another function/PLT!
                        std::string skip = st.next_local_label("ctail_sk");
                        std::string take = st.next_local_label("ctail_tk");
                        em.emit_branch_cc(insn.mnemonic, st.cf_mode, take);
                        em.fmt("b %s", skip.c_str());
                        em.label(take);
                        em.line("ldp x30, x16, [sp], #16");
                        if (plt_map && plt_map->count(tgt)) {
                            uint64_t imp_idx = plt_map->at(tgt).import_index;
                            if (native_import_target && native_import_target->count(imp_idx)) {
                                em.fmt("b SYM(%s)", st.func_symbol(native_import_target->at(imp_idx)).c_str());
                            } else {
                                em.fmt("b SYM(ds2_imp_%" PRIu64 ")", imp_idx);
                            }
                        } else if (!known_funcs || known_funcs->count(tgt)) {
                            em.fmt("b SYM(%s)", st.func_symbol(tgt).c_str());
                        } else {
                            st.emit_guest_va("x17", tgt);
                            em.line("b SYM(ds2_tail_dispatch)");
                        }
                        em.label(skip);
                    }
                    // If next block in emission order isn't `next_va`, emit explicit fallthrough branch!
                    if (bi + 1 >= blocks.size() || blocks[bi + 1].front()->va != next_va) {
                        if (emitted_bb_starts.count(next_va)) em.fmt("b %s", st.bb_label(next_va).c_str());
                    }
                    continue;
                }
            }

            // --- UNCONDITIONAL JUMP (Intra-func, Direct Tail Call, PIC Switch Table, Indirect Tail Call) ---
            if (cat == ZYDIS_CATEGORY_UNCOND_BR) {
                if (ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    ZyanU64 tgt = 0;
                    if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&insn, &ops[0], li.va, &tgt))) {
                        if (tgt >= fn_start && tgt < fn_end && (!plt_map || !plt_map->count(tgt)) &&
                            !(tgt != fn_start && known_funcs && known_funcs->count(tgt)) && emitted_bb_starts.count(tgt)) {
                            if (li.cf_live_after) em.ensure_cf_mode(st.cf_mode, CfMode::SubBorrow);
                            em.fmt("b %s", st.bb_label(tgt).c_str());
                        } else {
                            // Direct tail call! Restore {x30, x16} so callee inherits our return frame.
                            em.line("ldp x30, x16, [sp], #16");
                            if (plt_map && plt_map->count(tgt)) {
                                uint64_t imp_idx = plt_map->at(tgt).import_index;
                                if (native_import_target && native_import_target->count(imp_idx)) {
                                    uint64_t nva = native_import_target->at(imp_idx);
                                    if (!known_funcs || known_funcs->count(nva)) {
                                        em.fmt("b SYM(%s)", st.func_symbol(nva).c_str());
                                    } else {
                                        st.emit_guest_va("x17", nva);
                                        em.line("b SYM(ds2_tail_dispatch)");
                                    }
                                } else {
                                    em.fmt("b SYM(ds2_imp_%" PRIu64 ")", imp_idx);
                                }
                            } else if (!known_funcs || known_funcs->count(tgt)) {
                                em.fmt("b SYM(%s)", st.func_symbol(tgt).c_str());
                            } else {
                                st.emit_guest_va("x17", tgt);
                                em.line("b SYM(ds2_tail_dispatch)");
                            }
                        }
                        continue;
                    }
                }

                // Check recovered PIC switch jump table -> native O(1) ARM64 PC-relative jump table!
                auto sw_it = switch_by_jmp.find(li.va);
                if (sw_it != switch_by_jmp.end()) {
                    const auto& sw = sw_it->second;
                    // Truncate at first target that was not emitted as a valid basic-block start
                    size_t valid_cnt = 0;
                    while (valid_cnt < sw.targets.size() && emitted_bb_starts.count(sw.targets[valid_cnt])) {
                        ++valid_cnt;
                    }
                    if (valid_cnt >= 2) {
                        std::string tbl_lbl = st.next_local_label("swtbl");
                        std::string fb_lbl = st.next_local_label("swfb");
                        em.mov_imm32("w24", static_cast<uint32_t>(valid_cnt));
                        em.line("cmp x23, x24");
                        em.fmt("b.hs %s", fb_lbl.c_str());
                        em.fmt("adr x24, %s", tbl_lbl.c_str());
                        em.line("ldrsw x25, [x24, x23, lsl #2]");
                        em.line("add x24, x24, x25");
                        em.line("br x24");
                        em.line(".align 2");
                        em.label(tbl_lbl);
                        for (size_t ti = 0; ti < valid_cnt; ++ti) {
                            em.fmt(".word %s - %s", st.bb_label(sw.targets[ti]).c_str(), tbl_lbl.c_str());
                        }
                        em.label(fb_lbl);
                        // Fallback if out-of-range: indirect dispatch
                        em.load_operand("x17", "w17", insn, ops[0], li.va);
                        em.line("ldp x30, x16, [sp], #16");
                        em.line("b SYM(ds2_tail_dispatch)");
                        continue;
                    }
                }

                // Indirect tail call (`jmp rax`, `jmp [rax+0x28]`, etc.)
                em.load_operand("x17", "w17", insn, ops[0], li.va);
                em.line("ldp x30, x16, [sp], #16");
                em.line("b SYM(ds2_tail_dispatch)");
                continue;
            }

            // --- Normal instruction ---
            if (!lift_core_insn(st, insn, ops, li.va)) {
                ++stats.insns_unhandled;
                const char* mname = ZydisMnemonicGetString(insn.mnemonic);
                stats.unhandled_mnemonics[mname ? mname : "?"]++;
                em.fmt("// UNHANDLED: %s at 0x%" PRIx64, mname ? mname : "?", li.va);
            }
        }

        // Handle fallthrough from a non-terminator block (e.g., split by an incoming branch target label)
        const auto& last_li = *blk.back();
        const auto lcat = last_li.insn.meta.category;
        if (lcat != ZYDIS_CATEGORY_RET && lcat != ZYDIS_CATEGORY_UNCOND_BR && lcat != ZYDIS_CATEGORY_COND_BR &&
            last_li.insn.mnemonic != ZYDIS_MNEMONIC_UD2 && last_li.insn.mnemonic != ZYDIS_MNEMONIC_HLT) {
            if (last_li.cf_live_after) em.ensure_cf_mode(st.cf_mode, CfMode::SubBorrow);
            uint64_t ft = last_li.va + last_li.len;
            if (bi + 1 >= blocks.size() || blocks[bi + 1].front()->va != ft) {
                if (emitted_bb_starts.count(ft)) em.fmt("b %s", st.bb_label(ft).c_str());
            }
        }
    }

    ++stats.functions_lifted;
    return true;
}

} // namespace

std::string FuncLiftState::next_local_label(const char* tag) {
    char b[64];
    std::snprintf(b, sizeof(b), ".L_%s_%" PRIx64 "_%u", tag, fn_start, local_label_seq++);
    return b;
}

std::string FuncLiftState::bb_label(uint64_t va) const {
    char b[64];
    std::snprintf(b, sizeof(b), ".Lbb_%" PRIx64 "_%" PRIx64, fn_start, va);
    return b;
}

std::string FuncLiftState::func_symbol(uint64_t va) const {
    char b[48];
    std::snprintf(b, sizeof(b), "ds2_fn_%" PRIx64, va);
    return b;
}

void FuncLiftState::emit_helper_call(const char* helper_sym) {
    em.fmt("adrp x17, SYM(%s)", helper_sym);
    em.fmt("add x17, x17, :lo12:SYM(%s)", helper_sym);
    em.line("bl SYM(ds2_helper_call)");
}

void FuncLiftState::emit_guest_va(const char* dst_x, uint64_t guest_offset) {
    em.add_imm64(dst_x, "x26", static_cast<int64_t>(guest_offset), "x25");
}

bool lift_raw_function(const uint8_t* image,
                       size_t image_size,
                       uint64_t fn_start,
                       uint64_t fn_end,
                       const std::string& symbol_name,
                       Arm64Emitter& em,
                       LiftStats& stats,
                       bool emit_comments) {
    if (fn_start >= image_size || fn_end > image_size || fn_end <= fn_start) return false;
    BootImage tmp_img;
    tmp_img.image_size = image_size;
    tmp_img.data.assign(image, image + image_size);
    return lift_function_impl(tmp_img.data.data(), tmp_img.data.size(), fn_start, fn_end, {}, symbol_name,
                              &tmp_img, nullptr, nullptr, nullptr, nullptr, em, stats, emit_comments);
}

bool lift_boot_image(const BootImage& img,
                     const EhFrameDiscovery& eh,
                     const AnalysisReport& analysis,
                     const std::string& out_dir,
                     const LiftOptions& opts,
                     LiftStats& stats,
                     std::string& err) {
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    if (ec) {
        err = "cannot create output directory: " + out_dir;
        return false;
    }

    // Build lookup maps: bundled native import targets, noreturn targets, known functions
    std::unordered_map<uint64_t, uint64_t> native_import_target;
    for (const auto& b : img.bindings) {
        if (b.kind == 1) native_import_target[b.import_index] = b.address;
    }

    static const char* const kNoreturnNids[] = {
        "Ou3iL1abvng#libkernel", "L1SBTkC+Cvw#libc", "6Z83sYWFlA8#libkernel",
        "uMei1W9uyNo#libc", "vkuuLfhnSZI#libc", "ZL9FV4mJXxo#libc",
        "f1zwJ3jAI2k#libc", "zr094EQ39Ww#libc", "qYhnoevd9bI#libc",
    };
    std::unordered_set<uint64_t> noreturn_targets;
    for (const auto& [plt_va, stub] : analysis.plt_map) {
        if (stub.import_index < img.import_names.size()) {
            for (const char* nr : kNoreturnNids) {
                if (img.import_names[static_cast<size_t>(stub.import_index)] == nr) {
                    noreturn_targets.insert(plt_va);
                    break;
                }
            }
        }
    }

    const auto& fn_list = analysis.all_functions.empty() ? eh.functions : analysis.all_functions;
    std::unordered_set<uint64_t> known_funcs;
    known_funcs.reserve(fn_list.size() * 2);
    for (const auto& fn : fn_list) known_funcs.insert(fn.start);

    // Filter functions by module_filter / single_func_va
    std::vector<const FunctionInfo*> selected;
    for (const auto& fn : fn_list) {
        if (opts.single_func_va && fn.start != opts.single_func_va) continue;
        if (!opts.single_func_va && opts.module_filter != "all") {
            if (opts.module_filter == "eboot" && fn.module_index != -1) continue;
            if (opts.module_filter == "libc" && fn.module_index != 0) continue;
            if (opts.module_filter == "fios" && fn.module_index != 1) continue;
        }
        selected.push_back(&fn);
    }

    if (selected.empty()) {
        err = "no functions matched filter";
        return false;
    }

    uint32_t shards = std::max<uint32_t>(1, std::min<uint32_t>(opts.shard_count, static_cast<uint32_t>(selected.size())));
    std::vector<Arm64Emitter> shard_ems(shards);
    for (uint32_t s = 0; s < shards; ++s) {
        shard_ems[s].reserve(selected.size() * 256 / shards);
        shard_ems[s].buf +=
            "#if defined(__APPLE__)\n#define SYM(name) _##name\n#else\n#define SYM(name) name\n#endif\n"
            ".text\n";
    }

    std::vector<uint64_t> lifted_vas;
    lifted_vas.reserve(selected.size());

    for (size_t i = 0; i < selected.size(); ++i) {
        const auto& fn = *selected[i];
        uint32_t sh = static_cast<uint32_t>(i % shards);
        char sym[48];
        std::snprintf(sym, sizeof(sym), "ds2_fn_%" PRIx64, fn.start);
        if (lift_function_impl(img.data.data(), img.data.size(), fn.start, fn.end, fn.landing_pads,
                               sym, &img, &analysis.plt_map, &known_funcs, &native_import_target,
                               &noreturn_targets, shard_ems[sh], stats, opts.emit_comments)) {
            lifted_vas.push_back(fn.start);
        }
    }

    // Write shards
    for (uint32_t s = 0; s < shards; ++s) {
        char fname[64];
        std::snprintf(fname, sizeof(fname), "shard_%03u.S", s);
        std::string path = (std::filesystem::path(out_dir) / fname).string();
        std::ofstream ofs(path, std::ios::binary);
        if (!ofs) { err = "cannot write " + path; return false; }
        ofs.write(shard_ems[s].buf.data(), static_cast<std::streamsize>(shard_ems[s].buf.size()));
    }

    // Write import thunks + dispatch registration table
    {
        Arm64Emitter imp_em;
        imp_em.buf +=
            "#if defined(__APPLE__)\n#define SYM(name) _##name\n#else\n#define SYM(name) name\n#endif\n"
            ".text\n.align 4\n";
        std::vector<size_t> thunk_indices;
        thunk_indices.reserve(img.import_names.size());
        for (size_t i = 0; i < img.import_names.size(); ++i) {
            if (native_import_target.count(i)) continue; // bundled PRX export
            thunk_indices.push_back(i);
            char sname[48];
            std::snprintf(sname, sizeof(sname), "ds2_imp_%zu", i);
            imp_em.fmt(".globl SYM(%s)", sname);
            imp_em.label(std::string("SYM(") + sname + ")");
            imp_em.mov_imm32("w17", static_cast<uint32_t>(i));
            imp_em.line("b SYM(ds2_call_host_import)");
        }
        imp_em.buf +=
            "#if defined(__APPLE__)\n.section __DATA,__const\n#else\n.section .data.rel.ro,\"aw\",@progbits\n#endif\n"
            ".align 3\n"
            ".globl SYM(ds2_import_thunk_count)\n"
            "SYM(ds2_import_thunk_count):\n";
        imp_em.fmt(".quad %zu", thunk_indices.size());
        imp_em.buf += ".globl SYM(ds2_import_thunk_indices)\nSYM(ds2_import_thunk_indices):\n";
        for (size_t i : thunk_indices) imp_em.fmt(".quad %zu", i);
        imp_em.buf += ".globl SYM(ds2_import_thunk_ptrs)\nSYM(ds2_import_thunk_ptrs):\n";
        for (size_t i : thunk_indices) imp_em.fmt(".quad SYM(ds2_imp_%zu)", i);

        std::string path = (std::filesystem::path(out_dir) / "ds2_import_thunks.S").string();
        std::ofstream ofs(path, std::ios::binary);
        ofs.write(imp_em.buf.data(), static_cast<std::streamsize>(imp_em.buf.size()));
    }

    {
        std::vector<std::pair<uint64_t, std::string>> disp_entries;
        disp_entries.reserve(lifted_vas.size() + analysis.plt_map.size());
        for (uint64_t v : lifted_vas) {
            char s[64];
            std::snprintf(s, sizeof(s), "ds2_fn_%" PRIx64, v);
            disp_entries.emplace_back(v, s);
        }
        for (const auto& [plt_va, stub] : analysis.plt_map) {
            if (known_funcs.count(plt_va)) continue;
            char s[64];
            auto nit = native_import_target.find(stub.import_index);
            if (nit != native_import_target.end() && known_funcs.count(nit->second)) {
                std::snprintf(s, sizeof(s), "ds2_fn_%" PRIx64, nit->second);
            } else if (nit == native_import_target.end()) {
                std::snprintf(s, sizeof(s), "ds2_imp_%" PRIu64, stub.import_index);
            } else {
                continue;
            }
            disp_entries.emplace_back(plt_va, s);
        }

        Arm64Emitter tbl_em;
        tbl_em.buf +=
            "#if defined(__APPLE__)\n#define SYM(name) _##name\n.section __DATA,__const\n#else\n#define SYM(name) name\n.section .data.rel.ro,\"aw\",@progbits\n#endif\n"
            ".align 3\n"
            ".globl SYM(ds2_lifted_func_count)\n"
            "SYM(ds2_lifted_func_count):\n";
        tbl_em.fmt(".quad %zu", disp_entries.size());
        tbl_em.buf += ".globl SYM(ds2_lifted_func_offsets)\nSYM(ds2_lifted_func_offsets):\n";
        for (const auto& [v, _] : disp_entries) tbl_em.fmt(".quad 0x%" PRIx64, v);
        tbl_em.buf += ".globl SYM(ds2_lifted_func_ptrs)\nSYM(ds2_lifted_func_ptrs):\n";
        for (const auto& [_, sym] : disp_entries) tbl_em.fmt(".quad SYM(%s)", sym.c_str());

        std::string path = (std::filesystem::path(out_dir) / "ds2_dispatch_data.S").string();
        std::ofstream ofs(path, std::ios::binary);
        ofs.write(tbl_em.buf.data(), static_cast<std::streamsize>(tbl_em.buf.size()));
    }

    return true;
}

bool lift_boot_image_to_bundle(const BootImage& img,
                               const EhFrameDiscovery& eh,
                               const AnalysisReport& analysis,
                               const std::string& out_bundle_path,
                               uint32_t threads,
                               LiftStats& stats,
                               std::string& err,
                               const LiftProgressFn& progress_cb) {
    // 1. Build shared read-only metadata maps
    std::unordered_map<uint64_t, uint64_t> native_import_target;
    for (const auto& b : img.bindings) {
        if (b.kind == 1) native_import_target[b.import_index] = b.address;
    }

    static const char* const kNoreturnNids[] = {
        "Ou3iL1abvng#libkernel", "L1SBTkC+Cvw#libc", "6Z83sYWFlA8#libkernel",
        "uMei1W9uyNo#libc", "vkuuLfhnSZI#libc", "ZL9FV4mJXxo#libc",
        "f1zwJ3jAI2k#libc", "zr094EQ39Ww#libc", "qYhnoevd9bI#libc",
    };
    std::unordered_set<uint64_t> noreturn_targets;
    for (const auto& [plt_va, stub] : analysis.plt_map) {
        if (stub.import_index < img.import_names.size()) {
            for (const char* nr : kNoreturnNids) {
                if (img.import_names[static_cast<size_t>(stub.import_index)] == nr) {
                    noreturn_targets.insert(plt_va);
                    break;
                }
            }
        }
    }

    const auto& fn_list = analysis.all_functions.empty() ? eh.functions : analysis.all_functions;
    if (fn_list.empty()) {
        err = "no functions to lift";
        return false;
    }
    std::unordered_set<uint64_t> known_funcs;
    known_funcs.reserve(fn_list.size() * 2);
    for (const auto& fn : fn_list) known_funcs.insert(fn.start);

    if (threads == 0) {
        unsigned hw = std::thread::hardware_concurrency();
        threads = hw ? std::min<uint32_t>(hw, 16u) : 4u;
    }
    threads = std::max<uint32_t>(1u, std::min<uint32_t>(threads, static_cast<uint32_t>(fn_list.size())));

    // 2. Lift & assemble functions in parallel (each worker owns its own AsmChunk and LiftStats!)
    struct WorkerResult {
        AsmChunk chunk;
        std::vector<uint64_t> lifted_vas;
        LiftStats stats;
        std::string err;
        bool ok = true;
    };
    std::vector<WorkerResult> workers(threads);
    std::atomic<uint32_t> done_count{0};
    std::mutex progress_mu;
    const uint32_t total_fns = static_cast<uint32_t>(fn_list.size());

    auto run_worker = [&](uint32_t tid) {
        auto& wr = workers[tid];
        const size_t begin = (fn_list.size() * tid) / threads;
        const size_t end   = (fn_list.size() * (tid + 1)) / threads;
        wr.chunk.words.reserve((end - begin) * 180);
        wr.chunk.defs.reserve(end - begin);
        wr.chunk.fixups.reserve((end - begin) * 5);
        wr.lifted_vas.reserve(end - begin);

        Arm64Emitter fn_em;
        fn_em.reserve(65536);
        uint32_t local_done = 0;

        for (size_t i = begin; i < end; ++i) {
            const auto& fn = fn_list[i];
            fn_em.clear();
            char sym[48];
            std::snprintf(sym, sizeof(sym), "ds2_fn_%" PRIx64, fn.start);
            if (lift_function_impl(img.data.data(), img.data.size(), fn.start, fn.end, fn.landing_pads,
                                   sym, &img, &analysis.plt_map, &known_funcs, &native_import_target,
                                   &noreturn_targets, fn_em, wr.stats, /*emit_comments=*/false,
                                   img.image_size == 40650812 && img.entry == 0x5dc2a0)) {
                if (!assemble_arm64_text(fn_em.buf, wr.chunk, wr.err, /*elf_compat_mode=*/false)) {
                    wr.err = std::string(sym) + ": " + wr.err;
                    wr.ok = false;
                    return;
                }
                wr.lifted_vas.push_back(fn.start);
            }
            if (++local_done >= 512) {
                uint32_t cur = done_count.fetch_add(local_done, std::memory_order_relaxed) + local_done;
                local_done = 0;
                if (progress_cb) {
                    std::lock_guard<std::mutex> lk(progress_mu);
                    progress_cb(std::min(cur, total_fns), total_fns);
                }
            }
        }
        if (local_done > 0) {
            uint32_t cur = done_count.fetch_add(local_done, std::memory_order_relaxed) + local_done;
            if (progress_cb) {
                std::lock_guard<std::mutex> lk(progress_mu);
                progress_cb(std::min(cur, total_fns), total_fns);
            }
        }
    };

    if (threads == 1) {
        run_worker(0);
    } else {
        std::vector<std::thread> pool;
        pool.reserve(threads);
        for (uint32_t t = 0; t < threads; ++t) pool.emplace_back(run_worker, t);
        for (auto& th : pool) th.join();
    }

    for (uint32_t t = 0; t < threads; ++t) {
        if (!workers[t].ok) {
            err = workers[t].err;
            return false;
        }
        stats.functions_lifted += workers[t].stats.functions_lifted;
        stats.blocks_lifted    += workers[t].stats.blocks_lifted;
        stats.insns_lifted     += workers[t].stats.insns_lifted;
        stats.insns_unhandled  += workers[t].stats.insns_unhandled;
        stats.pic_tables_lifted += workers[t].stats.pic_tables_lifted;
        for (const auto& [m, c] : workers[t].stats.unhandled_mnemonics) {
            stats.unhandled_mnemonics[m] += c;
        }
    }

    // 3. Assemble host import thunks
    AsmChunk imp_chunk;
    std::vector<uint32_t> thunk_indices;
    {
        Arm64Emitter imp_em;
        imp_em.reserve(img.import_names.size() * 64);
        for (size_t i = 0; i < img.import_names.size(); ++i) {
            if (native_import_target.count(i)) continue;
            thunk_indices.push_back(static_cast<uint32_t>(i));
            char sname[48];
            std::snprintf(sname, sizeof(sname), "ds2_imp_%zu", i);
            imp_em.line(".align 4");
            imp_em.label(std::string("SYM(") + sname + ")");
            imp_em.mov_imm32("w17", static_cast<uint32_t>(i));
            imp_em.line("b SYM(ds2_call_host_import)");
        }
        if (!assemble_arm64_text(imp_em.buf, imp_chunk, err, /*elf_compat_mode=*/false)) {
            err = "import thunks: " + err;
            return false;
        }
    }

    // 4. Concatenate runtime bridge + import thunks + all worker code chunks into one flat code buffer
    size_t total_words = DS2_AOT_BRIDGE_SIZE / 4u + imp_chunk.words.size();
    for (const auto& wr : workers) total_words += ((wr.chunk.words.size() + 3u) & ~size_t(3u));

    std::vector<uint32_t> flat_code;
    flat_code.reserve(total_words + 64);
    emit_aot_runtime_bridge(flat_code);

    std::unordered_map<std::string, uint32_t> sym_to_word;
    sym_to_word.reserve(fn_list.size() * 2 + thunk_indices.size() + 16);

    // Register the 5 direct runtime veneer symbols
    sym_to_word["ds2_call_dispatch"]    = (DS2_AOT_VENEER_BASE + DS2_AOT_RT_CALL_DISPATCH    * DS2_AOT_VENEER_STRIDE) / 4u;
    sym_to_word["ds2_tail_dispatch"]    = (DS2_AOT_VENEER_BASE + DS2_AOT_RT_TAIL_DISPATCH    * DS2_AOT_VENEER_STRIDE) / 4u;
    sym_to_word["ds2_ret_mismatch"]     = (DS2_AOT_VENEER_BASE + DS2_AOT_RT_RET_MISMATCH     * DS2_AOT_VENEER_STRIDE) / 4u;
    sym_to_word["ds2_call_host_import"] = (DS2_AOT_VENEER_BASE + DS2_AOT_RT_CALL_HOST_IMPORT * DS2_AOT_VENEER_STRIDE) / 4u;
    sym_to_word["ds2_helper_call"]      = (DS2_AOT_VENEER_BASE + DS2_AOT_RT_HELPER_CALL      * DS2_AOT_VENEER_STRIDE) / 4u;

    auto append_chunk = [&](const AsmChunk& ch, uint32_t& base_word_out) {
        while ((flat_code.size() & 3u) != 0) flat_code.push_back(0xd503201fu); // 16-byte align
        base_word_out = static_cast<uint32_t>(flat_code.size());
        flat_code.insert(flat_code.end(), ch.words.begin(), ch.words.end());
        for (const auto& d : ch.defs) {
            sym_to_word[d.name] = base_word_out + d.word_index;
        }
    };

    uint32_t imp_base_word = 0;
    append_chunk(imp_chunk, imp_base_word);
    std::vector<uint32_t> worker_base_words(threads, 0);
    for (uint32_t t = 0; t < threads; ++t) {
        append_chunk(workers[t].chunk, worker_base_words[t]);
    }

    // 5. Patch all cross-function / veneer / bridge fixups
    auto patch_fixups = [&](const std::vector<ExtFixup>& fixups, uint32_t base_word) -> bool {
        for (const auto& fx : fixups) {
            uint32_t wi = base_word + fx.word_index;
            if (fx.kind == ExtFixupKind::AdrpBridgePage) {
                // Target page is page 0 (code_base + 0); current PC page is (wi * 4) & ~4095
                int64_t pc_page = static_cast<int64_t>((static_cast<uint64_t>(wi) * 4ULL) >> 12);
                int64_t delta_pages = 0 - pc_page;
                if (delta_pages < -(1LL << 20) || delta_pages >= (1LL << 20)) {
                    err = "ADRP bridge page out of 4 GiB range";
                    return false;
                }
                uint32_t imm = static_cast<uint32_t>(delta_pages);
                flat_code[wi] |= ((imm & 3u) << 29) | (((imm >> 2) & 0x7ffffu) << 5);
                continue;
            }
            auto it = sym_to_word.find(fx.symbol);
            if (it == sym_to_word.end()) {
                err = "unresolved global symbol during AOT link: " + fx.symbol;
                return false;
            }
            int64_t delta_words = static_cast<int64_t>(it->second) - static_cast<int64_t>(wi);
            if (delta_words < -(1LL << 25) || delta_words >= (1LL << 25)) {
                err = "B/BL branch out of +-128 MiB range for symbol: " + fx.symbol;
                return false;
            }
            flat_code[wi] |= static_cast<uint32_t>(delta_words) & 0x03ffffffu;
        }
        return true;
    };

    if (!patch_fixups(imp_chunk.fixups, imp_base_word)) return false;
    for (uint32_t t = 0; t < threads; ++t) {
        if (!patch_fixups(workers[t].chunk.fixups, worker_base_words[t])) return false;
    }

    // 6. Build Ds2AotFuncEntry[] (lifted functions + PLT aliases) and Ds2AotImportEntry[]
    std::vector<Ds2AotFuncEntry> func_entries;
    func_entries.reserve(fn_list.size() + analysis.plt_map.size());
    for (const auto& wr : workers) {
        for (uint64_t va : wr.lifted_vas) {
            char s[64];
            std::snprintf(s, sizeof(s), "ds2_fn_%" PRIx64, va);
            auto it = sym_to_word.find(s);
            if (it != sym_to_word.end()) {
                func_entries.push_back({va, it->second * 4u, 0u});
            }
        }
    }
    for (const auto& [plt_va, stub] : analysis.plt_map) {
        if (known_funcs.count(plt_va)) continue;
        char s[64];
        auto nit = native_import_target.find(stub.import_index);
        if (nit != native_import_target.end() && known_funcs.count(nit->second)) {
            std::snprintf(s, sizeof(s), "ds2_fn_%" PRIx64, nit->second);
        } else if (nit == native_import_target.end()) {
            std::snprintf(s, sizeof(s), "ds2_imp_%" PRIu64, stub.import_index);
        } else {
            continue;
        }
        auto it = sym_to_word.find(s);
        if (it != sym_to_word.end()) {
            func_entries.push_back({plt_va, it->second * 4u, 0u});
        }
    }

    std::vector<Ds2AotImportEntry> import_entries;
    import_entries.reserve(thunk_indices.size());
    for (uint32_t idx : thunk_indices) {
        char s[48];
        std::snprintf(s, sizeof(s), "ds2_imp_%u", idx);
        auto it = sym_to_word.find(s);
        if (it != sym_to_word.end()) {
            import_entries.push_back({idx, it->second * 4u});
        }
    }

    // 7. Write DS2AOT01 bundle atomically (write to .tmp then rename)
    const uint64_t code_file_off = 4096ULL;
    const uint64_t code_size = static_cast<uint64_t>(flat_code.size()) * 4ULL;
    const uint64_t funcs_file_off = code_file_off + code_size;
    const uint64_t imports_file_off = funcs_file_off + static_cast<uint64_t>(func_entries.size()) * sizeof(Ds2AotFuncEntry);

    Ds2AotBundleHeader hdr{};
    std::memcpy(hdr.magic, DS2_AOT_BUNDLE_MAGIC, 8);
    hdr.version          = DS2_AOT_BUNDLE_VERSION;
    hdr.lifter_version   = DS2_AOT_LIFTER_VERSION;
    hdr.boot_image_size  = img.image_size;
    hdr.boot_entry       = img.entry;
    hdr.code_file_off    = code_file_off;
    hdr.code_size        = code_size;
    hdr.funcs_file_off   = funcs_file_off;
    hdr.func_count       = func_entries.size();
    hdr.imports_file_off = imports_file_off;
    hdr.import_count     = import_entries.size();

    std::string tmp_path = out_bundle_path + ".tmp";
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        err = "cannot create " + tmp_path;
        return false;
    }
    ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    std::vector<char> pad(static_cast<size_t>(code_file_off - sizeof(hdr)), 0);
    ofs.write(pad.data(), static_cast<std::streamsize>(pad.size()));
    ofs.write(reinterpret_cast<const char*>(flat_code.data()), static_cast<std::streamsize>(code_size));
    ofs.write(reinterpret_cast<const char*>(func_entries.data()),
              static_cast<std::streamsize>(func_entries.size() * sizeof(Ds2AotFuncEntry)));
    ofs.write(reinterpret_cast<const char*>(import_entries.data()),
              static_cast<std::streamsize>(import_entries.size() * sizeof(Ds2AotImportEntry)));
    ofs.flush();
    if (!ofs.good()) {
        err = "write failed for " + tmp_path;
        return false;
    }
    ofs.close();

    std::error_code ec;
    std::filesystem::rename(tmp_path, out_bundle_path, ec);
    if (ec) {
        std::filesystem::remove(out_bundle_path, ec);
        ec.clear();
        std::filesystem::rename(tmp_path, out_bundle_path, ec);
        if (ec) {
            err = "cannot rename " + tmp_path + " -> " + out_bundle_path + ": " + ec.message();
            return false;
        }
    }
    return true;
}

} // namespace ds2recomp
