#include "arm64_emit.h"

#include <cinttypes>
#include <cstdarg>
#include <cstdio>

namespace ds2recomp {

namespace {

constexpr int kCtxPfOff = 0x2B0;

const char* kXRegs[16] = {
    "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7",
    "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15"
};

const char* kWRegs[16] = {
    "w0", "w1", "w2", "w3", "w4", "w5", "w6", "w7",
    "w8", "w9", "w10", "w11", "w12", "w13", "w14", "w15"
};

} // namespace

void Arm64Emitter::line(const char* s) {
    buf += "    ";
    buf += s;
    buf += '\n';
}

void Arm64Emitter::line(const std::string& s) {
    buf += "    ";
    buf += s;
    buf += '\n';
}

void Arm64Emitter::fmt(const char* pattern, ...) {
    char tmp[256];
    va_list ap;
    va_start(ap, pattern);
    std::vsnprintf(tmp, sizeof(tmp), pattern, ap);
    va_end(ap);
    buf += "    ";
    buf += tmp;
    buf += '\n';
}

void Arm64Emitter::label(const std::string& name) {
    buf += name;
    buf += ":\n";
}

void Arm64Emitter::comment(const std::string& text) {
    buf += "    // ";
    buf += text;
    buf += '\n';
}

const char* Arm64Emitter::xreg(int idx) { return kXRegs[idx & 15]; }
const char* Arm64Emitter::wreg(int idx) { return kWRegs[idx & 15]; }

int Arm64Emitter::gpr_index(ZydisRegister r) {
    switch (r) {
    case ZYDIS_REGISTER_RAX: case ZYDIS_REGISTER_EAX: case ZYDIS_REGISTER_AX: case ZYDIS_REGISTER_AL: case ZYDIS_REGISTER_AH: return 0;
    case ZYDIS_REGISTER_RCX: case ZYDIS_REGISTER_ECX: case ZYDIS_REGISTER_CX: case ZYDIS_REGISTER_CL: case ZYDIS_REGISTER_CH: return 1;
    case ZYDIS_REGISTER_RDX: case ZYDIS_REGISTER_EDX: case ZYDIS_REGISTER_DX: case ZYDIS_REGISTER_DL: case ZYDIS_REGISTER_DH: return 2;
    case ZYDIS_REGISTER_RBX: case ZYDIS_REGISTER_EBX: case ZYDIS_REGISTER_BX: case ZYDIS_REGISTER_BL: case ZYDIS_REGISTER_BH: return 3;
    case ZYDIS_REGISTER_RSP: case ZYDIS_REGISTER_ESP: case ZYDIS_REGISTER_SP: case ZYDIS_REGISTER_SPL: return 4;
    case ZYDIS_REGISTER_RBP: case ZYDIS_REGISTER_EBP: case ZYDIS_REGISTER_BP: case ZYDIS_REGISTER_BPL: return 5;
    case ZYDIS_REGISTER_RSI: case ZYDIS_REGISTER_ESI: case ZYDIS_REGISTER_SI: case ZYDIS_REGISTER_SIL: return 6;
    case ZYDIS_REGISTER_RDI: case ZYDIS_REGISTER_EDI: case ZYDIS_REGISTER_DI: case ZYDIS_REGISTER_DIL: return 7;
    case ZYDIS_REGISTER_R8:  case ZYDIS_REGISTER_R8D:  case ZYDIS_REGISTER_R8W:  case ZYDIS_REGISTER_R8B:  return 8;
    case ZYDIS_REGISTER_R9:  case ZYDIS_REGISTER_R9D:  case ZYDIS_REGISTER_R9W:  case ZYDIS_REGISTER_R9B:  return 9;
    case ZYDIS_REGISTER_R10: case ZYDIS_REGISTER_R10D: case ZYDIS_REGISTER_R10W: case ZYDIS_REGISTER_R10B: return 10;
    case ZYDIS_REGISTER_R11: case ZYDIS_REGISTER_R11D: case ZYDIS_REGISTER_R11W: case ZYDIS_REGISTER_R11B: return 11;
    case ZYDIS_REGISTER_R12: case ZYDIS_REGISTER_R12D: case ZYDIS_REGISTER_R12W: case ZYDIS_REGISTER_R12B: return 12;
    case ZYDIS_REGISTER_R13: case ZYDIS_REGISTER_R13D: case ZYDIS_REGISTER_R13W: case ZYDIS_REGISTER_R13B: return 13;
    case ZYDIS_REGISTER_R14: case ZYDIS_REGISTER_R14D: case ZYDIS_REGISTER_R14W: case ZYDIS_REGISTER_R14B: return 14;
    case ZYDIS_REGISTER_R15: case ZYDIS_REGISTER_R15D: case ZYDIS_REGISTER_R15W: case ZYDIS_REGISTER_R15B: return 15;
    default: return -1;
    }
}

bool Arm64Emitter::is_high8_reg(ZydisRegister r) {
    return r == ZYDIS_REGISTER_AH || r == ZYDIS_REGISTER_CH ||
           r == ZYDIS_REGISTER_DH || r == ZYDIS_REGISTER_BH;
}

int Arm64Emitter::xmm_index(ZydisRegister r) {
    if (r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM15) return r - ZYDIS_REGISTER_XMM0;
    if (r >= ZYDIS_REGISTER_YMM0 && r <= ZYDIS_REGISTER_YMM15) return r - ZYDIS_REGISTER_YMM0;
    return -1;
}

int Arm64Emitter::reg_bits(ZydisRegister r) {
    if (r >= ZYDIS_REGISTER_RAX && r <= ZYDIS_REGISTER_R15) return 64;
    if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_R15D) return 32;
    if (r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_R15W) return 16;
    if (r >= ZYDIS_REGISTER_AL && r <= ZYDIS_REGISTER_R15B) return 8;
    if (r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM15) return 128;
    if (r >= ZYDIS_REGISTER_YMM0 && r <= ZYDIS_REGISTER_YMM15) return 256;
    return 0;
}

void Arm64Emitter::mov_imm64(const char* dst_x, uint64_t val) {
    if (val == 0) {
        fmt("mov %s, xzr", dst_x);
        return;
    }
    uint16_t h[4] = {
        static_cast<uint16_t>(val & 0xffffu),
        static_cast<uint16_t>((val >> 16) & 0xffffu),
        static_cast<uint16_t>((val >> 32) & 0xffffu),
        static_cast<uint16_t>((val >> 48) & 0xffffu),
    };
    int zeros = 0, ones = 0;
    for (int i = 0; i < 4; ++i) {
        if (h[i] == 0) ++zeros;
        if (h[i] == 0xffffu) ++ones;
    }
    if (ones > zeros) {
        bool first = true;
        for (int i = 0; i < 4; ++i) {
            if (h[i] == 0xffffu) continue;
            if (first) {
                fmt("movn %s, #0x%x, lsl #%d", dst_x, static_cast<unsigned>(~h[i] & 0xffffu), i * 16);
                first = false;
            } else {
                fmt("movk %s, #0x%x, lsl #%d", dst_x, static_cast<unsigned>(h[i]), i * 16);
            }
        }
        if (first) {
            fmt("movn %s, #0", dst_x);
        }
        return;
    }
    bool first = true;
    for (int i = 0; i < 4; ++i) {
        if (h[i] == 0) continue;
        if (first) {
            fmt("movz %s, #0x%x, lsl #%d", dst_x, static_cast<unsigned>(h[i]), i * 16);
            first = false;
        } else {
            fmt("movk %s, #0x%x, lsl #%d", dst_x, static_cast<unsigned>(h[i]), i * 16);
        }
    }
}

void Arm64Emitter::mov_imm32(const char* dst_w, uint32_t val) {
    if (val == 0) {
        fmt("mov %s, wzr", dst_w);
        return;
    }
    uint16_t lo = static_cast<uint16_t>(val & 0xffffu);
    uint16_t hi = static_cast<uint16_t>(val >> 16);
    if (hi == 0) {
        fmt("movz %s, #0x%x", dst_w, static_cast<unsigned>(lo));
    } else if (lo == 0) {
        fmt("movz %s, #0x%x, lsl #16", dst_w, static_cast<unsigned>(hi));
    } else if (hi == 0xffffu) {
        fmt("movn %s, #0x%x", dst_w, static_cast<unsigned>(~lo & 0xffffu));
    } else {
        fmt("movz %s, #0x%x", dst_w, static_cast<unsigned>(lo));
        fmt("movk %s, #0x%x, lsl #16", dst_w, static_cast<unsigned>(hi));
    }
}

void Arm64Emitter::add_imm64(const char* dst_x, const char* src_x, int64_t imm, const char* tmp_x) {
    if (imm == 0) {
        if (std::string(dst_x) != src_x) fmt("mov %s, %s", dst_x, src_x);
        return;
    }
    if (imm > 0 && imm <= 4095) {
        fmt("add %s, %s, #%" PRId64, dst_x, src_x, imm);
    } else if (imm < 0 && -imm <= 4095) {
        fmt("sub %s, %s, #%" PRId64, dst_x, src_x, -imm);
    } else if (imm > 0 && (imm & 0xfff) == 0 && (imm >> 12) <= 4095) {
        fmt("add %s, %s, #%" PRId64 ", lsl #12", dst_x, src_x, imm >> 12);
    } else if (imm < 0 && ((-imm) & 0xfff) == 0 && ((-imm) >> 12) <= 4095) {
        fmt("sub %s, %s, #%" PRId64 ", lsl #12", dst_x, src_x, (-imm) >> 12);
    } else {
        mov_imm64(tmp_x, static_cast<uint64_t>(imm));
        fmt("add %s, %s, %s", dst_x, src_x, tmp_x);
    }
}

void Arm64Emitter::read_gpr(const char* dst_x, const char* dst_w, ZydisRegister r) {
    int idx = gpr_index(r);
    int bits = reg_bits(r);
    if (idx < 0) return;
    if (bits == 64) {
        fmt("mov %s, %s", dst_x, xreg(idx));
    } else if (bits == 32) {
        fmt("mov %s, %s", dst_w, wreg(idx));
    } else if (bits == 16) {
        fmt("uxth %s, %s", dst_w, wreg(idx));
    } else if (bits == 8) {
        if (is_high8_reg(r)) {
            fmt("ubfx %s, %s, #8, #8", dst_w, wreg(idx));
        } else {
            fmt("uxtb %s, %s", dst_w, wreg(idx));
        }
    }
}

void Arm64Emitter::write_gpr(ZydisRegister r, const char* src_x, const char* src_w) {
    int idx = gpr_index(r);
    int bits = reg_bits(r);
    if (idx < 0) return;
    if (bits == 64) {
        fmt("mov %s, %s", xreg(idx), src_x);
    } else if (bits == 32) {
        // Writing a 32-bit GPR zero-extends into the 64-bit register on x86-64 (exact ARM64 W-reg behavior!)
        fmt("mov %s, %s", wreg(idx), src_w);
    } else if (bits == 16) {
        // Writing 16-bit preserves upper 48 bits of the 64-bit GPR!
        fmt("bfi %s, %s, #0, #16", xreg(idx), src_x);
    } else if (bits == 8) {
        if (is_high8_reg(r)) {
            fmt("bfi %s, %s, #8, #8", xreg(idx), src_x);
        } else {
            fmt("bfi %s, %s, #0, #8", xreg(idx), src_x);
        }
    }
}

bool Arm64Emitter::compute_ea(const char* dst_x,
                              const ZydisDecodedInstruction& insn,
                              const ZydisDecodedOperand& mem,
                              uint64_t insn_va,
                              const char* tmp_x) {
    // Segment-relative TLS: gs:[disp] or fs:[disp] -> x27 + disp
    if (mem.mem.segment == ZYDIS_REGISTER_GS || mem.mem.segment == ZYDIS_REGISTER_FS) {
        int64_t disp = mem.mem.disp.has_displacement ? mem.mem.disp.value : 0;
        if (mem.mem.base == ZYDIS_REGISTER_NONE && mem.mem.index == ZYDIS_REGISTER_NONE) {
            add_imm64(dst_x, "x27", disp, tmp_x);
            return true;
        }
        // gs:[base + index*scale + disp]
        ZydisDecodedOperand no_seg = mem;
        no_seg.mem.segment = ZYDIS_REGISTER_DS;
        if (!compute_ea(dst_x, insn, no_seg, insn_va, tmp_x)) return false;
        fmt("add %s, %s, x27", dst_x, dst_x);
        return true;
    }

    // RIP-relative: x26 (guest image_base) + (insn_va + insn.length + disp)
    if (mem.mem.base == ZYDIS_REGISTER_RIP) {
        int64_t disp = mem.mem.disp.has_displacement ? mem.mem.disp.value : 0;
        uint64_t guest_off = static_cast<uint64_t>(static_cast<int64_t>(insn_va + insn.length) + disp);
        add_imm64(dst_x, "x26", static_cast<int64_t>(guest_off), tmp_x);
        return true;
    }

    bool addr32 = (insn.address_width == 32);
    int base_idx = (mem.mem.base != ZYDIS_REGISTER_NONE) ? gpr_index(mem.mem.base) : -1;
    int idx_idx = (mem.mem.index != ZYDIS_REGISTER_NONE) ? gpr_index(mem.mem.index) : -1;
    int64_t disp = mem.mem.disp.has_displacement ? mem.mem.disp.value : 0;
    uint8_t scale = mem.mem.scale;
    int shift = (scale == 8) ? 3 : (scale == 4) ? 2 : (scale == 2) ? 1 : 0;

    bool have_val = false;
    if (base_idx >= 0) {
        if (addr32) {
            // zero-extend 32-bit base into dst_x
            std::string dst_w = std::string("w") + (dst_x + 1);
            fmt("mov %s, %s", dst_w.c_str(), wreg(base_idx));
        } else {
            fmt("mov %s, %s", dst_x, xreg(base_idx));
        }
        have_val = true;
    }

    if (idx_idx >= 0) {
        if (!have_val) {
            if (addr32) {
                std::string dst_w = std::string("w") + (dst_x + 1);
                if (shift) fmt("lsl %s, %s, #%d", dst_w.c_str(), wreg(idx_idx), shift);
                else fmt("mov %s, %s", dst_w.c_str(), wreg(idx_idx));
            } else {
                if (shift) fmt("lsl %s, %s, #%d", dst_x, xreg(idx_idx), shift);
                else fmt("mov %s, %s", dst_x, xreg(idx_idx));
            }
            have_val = true;
        } else {
            if (addr32) {
                fmt("add %s, %s, %s, uxtw #%d", dst_x, dst_x, wreg(idx_idx), shift);
            } else {
                if (shift) fmt("add %s, %s, %s, lsl #%d", dst_x, dst_x, xreg(idx_idx), shift);
                else fmt("add %s, %s, %s", dst_x, dst_x, xreg(idx_idx));
            }
        }
    }

    if (!have_val) {
        mov_imm64(dst_x, static_cast<uint64_t>(disp));
    } else if (disp != 0) {
        add_imm64(dst_x, dst_x, disp, tmp_x);
    }

    if (addr32) {
        std::string dst_w = std::string("w") + (dst_x + 1);
        fmt("mov %s, %s", dst_w.c_str(), dst_w.c_str()); // truncate to 32-bit EA
    }
    return true;
}

void Arm64Emitter::load_mem(const char* dst_x, const char* dst_w, const char* ea_reg, int bits) {
    if (bits == 64) fmt("ldr %s, [%s]", dst_x, ea_reg);
    else if (bits == 32) fmt("ldr %s, [%s]", dst_w, ea_reg);
    else if (bits == 16) fmt("ldrh %s, [%s]", dst_w, ea_reg);
    else if (bits == 8) fmt("ldrb %s, [%s]", dst_w, ea_reg);
}

void Arm64Emitter::store_mem(const char* src_x, const char* src_w, const char* ea_reg, int bits) {
    if (bits == 64) fmt("str %s, [%s]", src_x, ea_reg);
    else if (bits == 32) fmt("str %s, [%s]", src_w, ea_reg);
    else if (bits == 16) fmt("strh %s, [%s]", src_w, ea_reg);
    else if (bits == 8) fmt("strb %s, [%s]", src_w, ea_reg);
}

bool Arm64Emitter::load_operand(const char* dst_x,
                                const char* dst_w,
                                const ZydisDecodedInstruction& insn,
                                const ZydisDecodedOperand& op,
                                uint64_t insn_va,
                                const char* ea_reg,
                                const char* tmp_x) {
    if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
        read_gpr(dst_x, dst_w, op.reg.value);
        return true;
    }
    if (op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        if (op.imm.is_signed) {
            uint64_t v = static_cast<uint64_t>(op.imm.value.s);
            uint8_t width = (insn.operand_width > op.size) ? insn.operand_width : op.size;
            if (width == 64) {
                mov_imm64(dst_x, v);
            } else if (width == 32) {
                mov_imm32(dst_w, static_cast<uint32_t>(v));
            } else if (width == 16) {
                mov_imm32(dst_w, static_cast<uint32_t>(v & 0xffffu));
            } else {
                mov_imm32(dst_w, static_cast<uint32_t>(v & 0xffu));
            }
        } else {
            uint64_t v = op.imm.value.u;
            if (op.size == 64) {
                mov_imm64(dst_x, v);
            } else if (op.size == 32) {
                mov_imm32(dst_w, static_cast<uint32_t>(v));
            } else if (op.size == 16) {
                mov_imm32(dst_w, static_cast<uint32_t>(v & 0xffffu));
            } else {
                mov_imm32(dst_w, static_cast<uint32_t>(v & 0xffu));
            }
        }
        return true;
    }
    if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
        if (!compute_ea(ea_reg, insn, op, insn_va, tmp_x)) return false;
        load_mem(dst_x, dst_w, ea_reg, op.size);
        return true;
    }
    return false;
}

bool Arm64Emitter::store_operand(const ZydisDecodedInstruction& insn,
                                 const ZydisDecodedOperand& op,
                                 uint64_t insn_va,
                                 const char* src_x,
                                 const char* src_w,
                                 const char* ea_reg,
                                 const char* tmp_x) {
    if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
        write_gpr(op.reg.value, src_x, src_w);
        return true;
    }
    if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
        if (!compute_ea(ea_reg, insn, op, insn_va, tmp_x)) return false;
        store_mem(src_x, src_w, ea_reg, op.size);
        return true;
    }
    return false;
}

void Arm64Emitter::flip_carry_flag() {
    // Flip NZCV bit 29 (C) while preserving N, Z, V.
    line("mrs x24, nzcv");
    line("eor x24, x24, #(1 << 29)");
    line("msr nzcv, x24");
}

void Arm64Emitter::ensure_cf_mode(CfMode& cur, CfMode want) {
    if (cur != want) {
        flip_carry_flag();
        cur = want;
    }
}

namespace {

// Returns ARM64 condition string for x86 CC given CfMode (or nullptr for JP/JNP which read ctx->pf)
const char* arm64_cond(ZydisMnemonic cc, CfMode cf) {
    switch (cc) {
    case ZYDIS_MNEMONIC_JZ:   case ZYDIS_MNEMONIC_SETZ:   case ZYDIS_MNEMONIC_CMOVZ:   return "eq";
    case ZYDIS_MNEMONIC_JNZ:  case ZYDIS_MNEMONIC_SETNZ:  case ZYDIS_MNEMONIC_CMOVNZ:  return "ne";
    case ZYDIS_MNEMONIC_JS:   case ZYDIS_MNEMONIC_SETS:   case ZYDIS_MNEMONIC_CMOVS:   return "mi";
    case ZYDIS_MNEMONIC_JNS:  case ZYDIS_MNEMONIC_SETNS:  case ZYDIS_MNEMONIC_CMOVNS:  return "pl";
    case ZYDIS_MNEMONIC_JO:   case ZYDIS_MNEMONIC_SETO:   case ZYDIS_MNEMONIC_CMOVO:   return "vs";
    case ZYDIS_MNEMONIC_JNO:  case ZYDIS_MNEMONIC_SETNO:  case ZYDIS_MNEMONIC_CMOVNO:  return "vc";
    case ZYDIS_MNEMONIC_JL:   case ZYDIS_MNEMONIC_SETL:   case ZYDIS_MNEMONIC_CMOVL:   return "lt";
    case ZYDIS_MNEMONIC_JNL:  case ZYDIS_MNEMONIC_SETNL:  case ZYDIS_MNEMONIC_CMOVNL:  return "ge";
    case ZYDIS_MNEMONIC_JLE:  case ZYDIS_MNEMONIC_SETLE:  case ZYDIS_MNEMONIC_CMOVLE:  return "le";
    case ZYDIS_MNEMONIC_JNLE: case ZYDIS_MNEMONIC_SETNLE: case ZYDIS_MNEMONIC_CMOVNLE: return "gt";
    case ZYDIS_MNEMONIC_JB:   case ZYDIS_MNEMONIC_SETB:   case ZYDIS_MNEMONIC_CMOVB:
        return (cf == CfMode::SubBorrow) ? "lo" : "hs";
    case ZYDIS_MNEMONIC_JNB:  case ZYDIS_MNEMONIC_SETNB:  case ZYDIS_MNEMONIC_CMOVNB:
        return (cf == CfMode::SubBorrow) ? "hs" : "lo";
    case ZYDIS_MNEMONIC_JBE:  case ZYDIS_MNEMONIC_SETBE:  case ZYDIS_MNEMONIC_CMOVBE:
        return (cf == CfMode::SubBorrow) ? "ls" : nullptr; // Direct needs (C==1 || Z==1)
    case ZYDIS_MNEMONIC_JNBE: case ZYDIS_MNEMONIC_SETNBE: case ZYDIS_MNEMONIC_CMOVNBE:
        return (cf == CfMode::SubBorrow) ? "hi" : nullptr; // Direct needs (C==0 && Z==0)
    default:
        return nullptr;
    }
}

} // namespace

void Arm64Emitter::emit_branch_cc(ZydisMnemonic cc, CfMode cf, const std::string& target_label) {
    if (cc == ZYDIS_MNEMONIC_JP) {
        fmt("ldr w24, [x28, #0x%x]", kCtxPfOff);
        fmt("cbnz w24, %s", target_label.c_str());
        return;
    }
    if (cc == ZYDIS_MNEMONIC_JNP) {
        fmt("ldr w24, [x28, #0x%x]", kCtxPfOff);
        fmt("cbz w24, %s", target_label.c_str());
        return;
    }
    const char* cond = arm64_cond(cc, cf);
    if (cond) {
        fmt("b.%s %s", cond, target_label.c_str());
        return;
    }
    // JBE / JNBE when in CfMode::Direct (rare): normalize temporarily or combine C & Z
    if (cc == ZYDIS_MNEMONIC_JBE) {
        // CF==1 || ZF==1
        fmt("b.hs %s", target_label.c_str());
        fmt("b.eq %s", target_label.c_str());
    } else if (cc == ZYDIS_MNEMONIC_JNBE) {
        // CF==0 && ZF==0: flip C in tmp? Better: cset both!
        line("cset w24, hs");
        line("cset w25, eq");
        line("orr w24, w24, w25");
        fmt("cbz w24, %s", target_label.c_str());
    }
}

void Arm64Emitter::emit_setcc(ZydisMnemonic cc, CfMode cf, const char* dst_w) {
    if (cc == ZYDIS_MNEMONIC_SETP) {
        fmt("ldr %s, [x28, #0x%x]", dst_w, kCtxPfOff);
        return;
    }
    if (cc == ZYDIS_MNEMONIC_SETNP) {
        fmt("ldr %s, [x28, #0x%x]", dst_w, kCtxPfOff);
        fmt("eor %s, %s, #1", dst_w, dst_w);
        return;
    }
    const char* cond = arm64_cond(cc, cf);
    if (cond) {
        fmt("cset %s, %s", dst_w, cond);
        return;
    }
    if (cc == ZYDIS_MNEMONIC_SETBE) {
        line("cset w24, hs");
        line("cset w25, eq");
        fmt("orr %s, w24, w25", dst_w);
    } else if (cc == ZYDIS_MNEMONIC_SETNBE) {
        line("cset w24, lo");
        line("cset w25, ne");
        fmt("and %s, w24, w25", dst_w);
    }
}

void Arm64Emitter::emit_csel_cc(ZydisMnemonic cc, CfMode cf, const char* dst, const char* src_true, const char* src_false) {
    if (cc == ZYDIS_MNEMONIC_CMOVP || cc == ZYDIS_MNEMONIC_CMOVNP) {
        // Preserve NZCV! Use cmp on a copy? Wait: save NZCV in x25, cmp pf, csel, restore NZCV!
        line("mrs x25, nzcv");
        fmt("ldr w24, [x28, #0x%x]", kCtxPfOff);
        line("cmp w24, #0");
        fmt("csel %s, %s, %s, %s", dst, src_true, src_false, (cc == ZYDIS_MNEMONIC_CMOVP) ? "ne" : "eq");
        line("msr nzcv, x25");
        return;
    }
    const char* cond = arm64_cond(cc, cf);
    if (cond) {
        fmt("csel %s, %s, %s, %s", dst, src_true, src_false, cond);
        return;
    }
    if (cc == ZYDIS_MNEMONIC_CMOVBE || cc == ZYDIS_MNEMONIC_CMOVNBE) {
        line("mrs x25, nzcv");
        line("eor x24, x25, #(1 << 29)");
        line("msr nzcv, x24");
        fmt("csel %s, %s, %s, %s", dst, src_true, src_false, (cc == ZYDIS_MNEMONIC_CMOVBE) ? "ls" : "hi");
        line("msr nzcv, x25");
    }
}

} // namespace ds2recomp
