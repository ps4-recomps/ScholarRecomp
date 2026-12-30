#pragma once

#include <Zydis/Zydis.h>
#include <cstdint>
#include <string>

namespace ds2recomp {

// Carry-flag polarity in ARM64 NZCV.C within a basic block:
//   SubBorrow: ARM64 C == !x86_CF (native result of ARM64 subs/cmp/sbcs; b.lo == jb, b.hs == jae, b.ls == jbe, b.hi == ja)
//   Direct:    ARM64 C ==  x86_CF (native result of ARM64 adds/adcs/tst/ands; b.cs == jb, b.cc == jae)
enum class CfMode {
    SubBorrow, // Canonical inter-block polarity!
    Direct,
};

// Pinned ARM64 guest register mapping (docs/decisions.md D6):
//   X0..X15  = RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8..R15
//   X16, X17 = TMP0, TMP1 (scratch)
//   X18      = NEVER TOUCHED (macOS / iOS / Android platform register)
//   X19..X23 = TMP4..TMP8 (extra scratch, preserved across linker veneers)
//   X24, X25 = TMP2, TMP3 (scratch)
//   X26      = GUEST_IMG_BASE
//   X27      = GUEST_TLS_BASE
//   X28      = GuestContext*
//   V0..V15  = XMM0..XMM15
//   V16..V23 = VTMP0..VTMP7
struct Arm64Emitter {
    std::string buf;

    void reserve(size_t bytes) { buf.reserve(bytes); }
    void clear() { buf.clear(); }

    void line(const char* s);
    void line(const std::string& s);
    void fmt(const char* pattern, ...) __attribute__((format(printf, 2, 3)));
    void label(const std::string& name);
    void comment(const std::string& text);

    // Map x86 GPR to index 0..15 in our pinned order (RAX=0, RCX=1, RDX=2, RBX=3, RSP=4, RBP=5, RSI=6, RDI=7, R8..15=8..15)
    static int gpr_index(ZydisRegister r);
    static bool is_high8_reg(ZydisRegister r); // ah, ch, dh, bh
    static int xmm_index(ZydisRegister r);     // XMM0..15 or YMM0..15 -> 0..15, else -1
    static int reg_bits(ZydisRegister r);      // 8, 16, 32, 64, 128, 256, or 0

    static const char* xreg(int idx); // "x0".."x15"
    static const char* wreg(int idx); // "w0".."w15"

    // Immediate materialization
    void mov_imm64(const char* dst_x, uint64_t val);
    void mov_imm32(const char* dst_w, uint32_t val);
    void add_imm64(const char* dst_x, const char* src_x, int64_t imm, const char* tmp_x = "x25");

    // Register reads/writes (handles 64, 32, 16, low-8, high-8 exact x86 semantics!)
    void read_gpr(const char* dst_x, const char* dst_w, ZydisRegister r);
    void write_gpr(ZydisRegister r, const char* src_x, const char* src_w);

    // Effective address computation into `dst_x` (default "x24"). Uses `tmp_x` (default "x25") as scratch.
    // Returns true if address was computed cleanly.
    bool compute_ea(const char* dst_x,
                    const ZydisDecodedInstruction& insn,
                    const ZydisDecodedOperand& mem,
                    uint64_t insn_va,
                    const char* tmp_x = "x25");

    // Load/store scalar operand (reg / imm / mem) into/from scratch register
    bool load_operand(const char* dst_x,
                      const char* dst_w,
                      const ZydisDecodedInstruction& insn,
                      const ZydisDecodedOperand& op,
                      uint64_t insn_va,
                      const char* ea_reg = "x24",
                      const char* tmp_x = "x25");

    bool store_operand(const ZydisDecodedInstruction& insn,
                       const ZydisDecodedOperand& op,
                       uint64_t insn_va,
                       const char* src_x,
                       const char* src_w,
                       const char* ea_reg = "x24",
                       const char* tmp_x = "x25");

    // Load/store by explicit bit width from already-computed `ea_reg`
    void load_mem(const char* dst_x, const char* dst_w, const char* ea_reg, int bits);
    void store_mem(const char* src_x, const char* src_w, const char* ea_reg, int bits);

    // Normalize NZCV.C from `from` to `to` (preserves N, Z, V!). Uses w24 as temp.
    void flip_carry_flag();
    void ensure_cf_mode(CfMode& cur, CfMode want);

    // Emit conditional branch `b.<cond> target` for x86 condition (handles JP/JNP via ctx->pf too!)
    // `cc_mnemonic` is the Zydis mnemonic (JZ, JNZ, JB, JNB, JBE, JNBE, JL, JNL, JLE, JNLE, JS, JNS, JO, JNO, JP, JNP)
    void emit_branch_cc(ZydisMnemonic cc, CfMode cf, const std::string& target_label);
    // Emit `cset dst_w, <cond>` (handles SETP/SETNP via ctx->pf too!)
    void emit_setcc(ZydisMnemonic cc, CfMode cf, const char* dst_w);
    // Emit `csel dst, src_true, src_false, <cond>` (handles CMOVP/CMOVNP via ctx->pf too!)
    void emit_csel_cc(ZydisMnemonic cc, CfMode cf, const char* dst, const char* src_true, const char* src_false);
};

} // namespace ds2recomp
