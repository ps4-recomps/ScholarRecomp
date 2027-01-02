#include "arm64_asm.h"
#include "runtime/aot_bundle.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ds2recomp {
namespace {

constexpr uint32_t kArm64Nop = 0xd503201fu;

inline std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

inline std::string_view unwrap_sym(std::string_view s) {
    s = trim(s);
    if (s.size() >= 5 && s.substr(0, 4) == "SYM(" && s.back() == ')') {
        return trim(s.substr(4, s.size() - 5));
    }
    return s;
}

int runtime_slot_for_symbol(std::string_view sym) {
    if (sym == "ds2_call_dispatch")    return DS2_AOT_RT_CALL_DISPATCH;
    if (sym == "ds2_tail_dispatch")    return DS2_AOT_RT_TAIL_DISPATCH;
    if (sym == "ds2_ret_mismatch")     return DS2_AOT_RT_RET_MISMATCH;
    if (sym == "ds2_call_host_import") return DS2_AOT_RT_CALL_HOST_IMPORT;
    if (sym == "ds2_helper_call")      return DS2_AOT_RT_HELPER_CALL;
    if (sym == "ds2_helper_x87")       return DS2_AOT_RT_HELPER_X87;
    if (sym == "ds2_helper_udiv128")   return DS2_AOT_RT_HELPER_UDIV128;
    if (sym == "ds2_helper_sdiv128")   return DS2_AOT_RT_HELPER_SDIV128;
    if (sym == "ds2_helper_sentinel")  return DS2_AOT_RT_SENTINEL;
    if (sym == "ds2_helper_cpuid")     return DS2_AOT_RT_HELPER_CPUID;
    return -1;
}

enum class RegKind : uint8_t {
    None,
    X,      // x0..x30, xzr (31)
    W,      // w0..w30, wzr (31)
    SP,     // sp (31)
    WSP,    // wsp (31)
    B, H, S, D, Q,
    Vec,    // vN.<arr>
    VecElem // vN.<elem>[idx]
};

// Arrangement encoding: q_bit (0=64b, 1=128b), esize (0=b, 1=h, 2=s, 3=d)
struct Reg {
    RegKind kind = RegKind::None;
    uint8_t num = 0;
    uint8_t q = 0;     // for Vec
    uint8_t esize = 0; // 0=b, 1=h, 2=s, 3=d
    uint8_t lane = 0;  // for VecElem
    bool is_zr = false;
};

bool parse_uint(std::string_view s, uint64_t& out) {
    s = trim(s);
    if (s.empty()) return false;
    int base = 10;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s.remove_prefix(2);
    }
    if (s.empty()) return false;
    uint64_t val = 0;
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val, base);
    if (ec != std::errc{} || ptr != s.data() + s.size()) return false;
    out = val;
    return true;
}

bool parse_imm(std::string_view s, int64_t& out) {
    s = trim(s);
    if (!s.empty() && s.front() == '#') s.remove_prefix(1);
    s = trim(s);
    if (s.empty()) return false;
    if (s.front() == '(' && s.back() == ')') {
        s = trim(s.substr(1, s.size() - 2));
        auto shl = s.find("<<");
        if (shl != std::string_view::npos) {
            int64_t lhs = 0, rhs = 0;
            if (!parse_imm(s.substr(0, shl), lhs) || !parse_imm(s.substr(shl + 2), rhs)) return false;
            out = static_cast<int64_t>(static_cast<uint64_t>(lhs) << static_cast<unsigned>(rhs));
            return true;
        }
        return parse_imm(s, out);
    }
    bool neg = false;
    if (s.front() == '-') {
        neg = true;
        s.remove_prefix(1);
    } else if (s.front() == '+') {
        s.remove_prefix(1);
    }
    uint64_t u = 0;
    if (!parse_uint(s, u)) return false;
    out = neg ? -static_cast<int64_t>(u) : static_cast<int64_t>(u);
    return true;
}

bool parse_reg(std::string_view s, Reg& r) {
    s = trim(s);
    if (s.empty()) return false;
    if (s == "xzr") { r = {RegKind::X, 31, 0, 0, 0, true}; return true; }
    if (s == "wzr") { r = {RegKind::W, 31, 0, 0, 0, true}; return true; }
    if (s == "sp")  { r = {RegKind::SP, 31, 0, 0, 0, false}; return true; }
    if (s == "wsp") { r = {RegKind::WSP, 31, 0, 0, 0, false}; return true; }

    char c = s[0];
    if (c == 'x' || c == 'w') {
        uint64_t n = 0;
        if (!parse_uint(s.substr(1), n) || n > 30) return false;
        r = {c == 'x' ? RegKind::X : RegKind::W, static_cast<uint8_t>(n), 0, 0, 0, false};
        return true;
    }
    if (c == 'b' || c == 'h' || c == 's' || c == 'd' || c == 'q') {
        uint64_t n = 0;
        if (!parse_uint(s.substr(1), n) || n > 31) return false;
        RegKind k = (c == 'b') ? RegKind::B : (c == 'h') ? RegKind::H : (c == 's') ? RegKind::S :
                    (c == 'd') ? RegKind::D : RegKind::Q;
        r = {k, static_cast<uint8_t>(n), 0, 0, 0, false};
        return true;
    }
    if (c == 'v') {
        auto dot = s.find('.');
        if (dot == std::string_view::npos) return false;
        uint64_t n = 0;
        if (!parse_uint(s.substr(1, dot - 1), n) || n > 31) return false;
        std::string_view suf = s.substr(dot + 1);
        auto lbr = suf.find('[');
        if (lbr != std::string_view::npos) {
            if (suf.back() != ']' || lbr != 1) return false;
            char tc = suf[0];
            uint8_t es = 0;
            if (tc == 'b') es = 0;
            else if (tc == 'h') es = 1;
            else if (tc == 's') es = 2;
            else if (tc == 'd') es = 3;
            else return false;
            uint64_t lane = 0;
            if (!parse_uint(suf.substr(lbr + 1, suf.size() - lbr - 2), lane)) return false;
            r = {RegKind::VecElem, static_cast<uint8_t>(n), 1, es, static_cast<uint8_t>(lane), false};
            return true;
        }
        uint8_t q = 0, es = 0;
        if      (suf == "8b")  { q = 0; es = 0; }
        else if (suf == "16b") { q = 1; es = 0; }
        else if (suf == "4h")  { q = 0; es = 1; }
        else if (suf == "8h")  { q = 1; es = 1; }
        else if (suf == "2s")  { q = 0; es = 2; }
        else if (suf == "4s")  { q = 1; es = 2; }
        else if (suf == "1d")  { q = 0; es = 3; }
        else if (suf == "2d")  { q = 1; es = 3; }
        else return false;
        r = {RegKind::Vec, static_cast<uint8_t>(n), q, es, 0, false};
        return true;
    }
    return false;
}

inline bool is_gpr(const Reg& r) { return r.kind == RegKind::X || r.kind == RegKind::W; }
inline bool is_64(const Reg& r) { return r.kind == RegKind::X || r.kind == RegKind::SP; }
inline bool is_fp_scalar(const Reg& r) { return r.kind == RegKind::S || r.kind == RegKind::D; }
inline uint32_t fp_type(const Reg& r) { return r.kind == RegKind::D ? 1u : 0u; }

int parse_cond(std::string_view s) {
    s = trim(s);
    if (s == "eq") return 0;
    if (s == "ne") return 1;
    if (s == "cs" || s == "hs") return 2;
    if (s == "cc" || s == "lo") return 3;
    if (s == "mi") return 4;
    if (s == "pl") return 5;
    if (s == "vs") return 6;
    if (s == "vc") return 7;
    if (s == "hi") return 8;
    if (s == "ls") return 9;
    if (s == "ge") return 10;
    if (s == "lt") return 11;
    if (s == "gt") return 12;
    if (s == "le") return 13;
    if (s == "al") return 14;
    if (s == "nv") return 15;
    return -1;
}

// Encode ARM64 logical bitmask immediate -> (N, immr, imms)
bool encode_logical_imm(uint64_t val, bool is64, uint32_t& out_N, uint32_t& out_immr, uint32_t& out_imms) {
    if (!is64) {
        uint32_t v32 = static_cast<uint32_t>(val);
        if (v32 == 0 || v32 == 0xffffffffu) return false;
        val = (static_cast<uint64_t>(v32) << 32) | v32;
    } else {
        if (val == 0 || val == ~uint64_t(0)) return false;
    }
    unsigned esize = 64;
    while (esize > 2) {
        unsigned half = esize / 2;
        uint64_t mask = (half == 64) ? ~uint64_t(0) : ((uint64_t(1) << half) - 1);
        uint64_t lo = val & mask;
        uint64_t hi = (val >> half) & mask;
        if (lo == hi) {
            esize = half;
            val = lo;
        } else {
            break;
        }
    }
    uint64_t emask = (esize == 64) ? ~uint64_t(0) : ((uint64_t(1) << esize) - 1);
    val &= emask;
    // Count 1-bits and verify they form a single contiguous circular run of length `ones` in `esize` bits.
    unsigned ones = 0;
    for (unsigned i = 0; i < esize; ++i) {
        if ((val >> i) & 1u) ++ones;
    }
    if (ones == 0 || ones == esize) return false;
    // Find start of 1-run (transition 0 -> 1 in circular bit order)
    int start = -1;
    int transitions = 0;
    for (unsigned i = 0; i < esize; ++i) {
        unsigned cur = static_cast<unsigned>((val >> i) & 1u);
        unsigned prev = static_cast<unsigned>((val >> ((i + esize - 1) % esize)) & 1u);
        if (cur != prev) {
            ++transitions;
            if (cur == 1) start = static_cast<int>(i);
        }
    }
    if (transitions != 2 || start < 0) return false;
    out_N = (esize == 64) ? 1u : 0u;
    out_immr = (esize - static_cast<unsigned>(start)) % esize;
    out_imms = ((~(esize * 2u - 1u)) & 0x3fu) | (ones - 1u);
    return true;
}

uint32_t encode_imm5_elem(uint8_t esize, uint8_t lane) {
    return (static_cast<uint32_t>(lane) << (esize + 1)) | (1u << esize);
}

// Split operands respecting [...] and {...}
int split_operands(std::string_view s, std::string_view out[6]) {
    s = trim(s);
    if (s.empty()) return 0;
    int count = 0;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '[' || c == '{' || c == '(') ++depth;
        else if (c == ']' || c == '}' || c == ')') --depth;
        else if (c == ',' && depth == 0) {
            if (count < 6) out[count++] = trim(s.substr(start, i - start));
            start = i + 1;
        }
    }
    if (count < 6) out[count++] = trim(s.substr(start));
    return count;
}

enum class LocalFixupKind : uint8_t {
    B26,
    BCond19,
    Cbz19,
    Tbz14,
    Adr21,
    WordDiff, // .word target - base
};

struct LocalFixup {
    uint32_t word_index = 0;
    LocalFixupKind kind = LocalFixupKind::B26;
    std::string target;
    std::string base; // only for WordDiff
    int num_label = -1; // >=0 for numeric labels like 1f/1b
    bool num_forward = false;
};

struct AssemblerState {
    AsmChunk& out;
    bool elf_compat = false;
    std::unordered_map<std::string, uint32_t> local_labels;
    std::unordered_map<int, std::vector<uint32_t>> num_labels;
    std::vector<LocalFixup> local_fixups;

    void emit(uint32_t w) { out.words.push_back(w); }
    uint32_t cur_word() const { return static_cast<uint32_t>(out.words.size()); }

    bool resolve_locals(std::string& err) {
        for (const auto& fx : local_fixups) {
            uint32_t target_w = 0;
            if (fx.num_label >= 0) {
                auto it = num_labels.find(fx.num_label);
                if (it == num_labels.end() || it->second.empty()) {
                    err = "undefined numeric label " + std::to_string(fx.num_label);
                    return false;
                }
                const auto& pos = it->second;
                bool found = false;
                if (fx.num_forward) {
                    for (uint32_t p : pos) {
                        if (p > fx.word_index) { target_w = p; found = true; break; }
                    }
                } else {
                    for (auto rit = pos.rbegin(); rit != pos.rend(); ++rit) {
                        if (*rit <= fx.word_index) { target_w = *rit; found = true; break; }
                    }
                }
                if (!found) {
                    err = "cannot resolve numeric label " + std::to_string(fx.num_label);
                    return false;
                }
            } else {
                auto it = local_labels.find(fx.target);
                if (it == local_labels.end()) {
                    err = "undefined local label: " + fx.target;
                    return false;
                }
                target_w = it->second;
            }

            int64_t delta_words = static_cast<int64_t>(target_w) - static_cast<int64_t>(fx.word_index);
            uint32_t& insn = out.words[fx.word_index];
            switch (fx.kind) {
            case LocalFixupKind::B26:
                if (delta_words < -(1LL << 25) || delta_words >= (1LL << 25)) {
                    err = "B26 local branch out of range";
                    return false;
                }
                insn |= static_cast<uint32_t>(delta_words) & 0x03ffffffu;
                break;
            case LocalFixupKind::BCond19:
            case LocalFixupKind::Cbz19:
                if (delta_words < -(1LL << 18) || delta_words >= (1LL << 18)) {
                    err = "19-bit local branch out of range";
                    return false;
                }
                insn |= (static_cast<uint32_t>(delta_words) & 0x7ffffu) << 5;
                break;
            case LocalFixupKind::Tbz14:
                if (delta_words < -(1LL << 13) || delta_words >= (1LL << 13)) {
                    err = "14-bit TBZ local branch out of range";
                    return false;
                }
                insn |= (static_cast<uint32_t>(delta_words) & 0x3fffu) << 5;
                break;
            case LocalFixupKind::Adr21: {
                int64_t delta_bytes = delta_words * 4;
                if (delta_bytes < -(1LL << 20) || delta_bytes >= (1LL << 20)) {
                    err = "ADR local offset out of range";
                    return false;
                }
                uint32_t imm = static_cast<uint32_t>(delta_bytes);
                insn |= ((imm & 3u) << 29) | (((imm >> 2) & 0x7ffffu) << 5);
                break;
            }
            case LocalFixupKind::WordDiff: {
                auto bit = local_labels.find(fx.base);
                if (bit == local_labels.end()) {
                    err = "undefined base label in .word diff: " + fx.base;
                    return false;
                }
                int32_t diff_bytes = static_cast<int32_t>((static_cast<int64_t>(target_w) - static_cast<int64_t>(bit->second)) * 4);
                insn = static_cast<uint32_t>(diff_bytes);
                break;
            }
            }
        }
        local_labels.clear();
        num_labels.clear();
        local_fixups.clear();
        return true;
    }

    bool add_local_target(uint32_t wi, LocalFixupKind kind, std::string_view lbl) {
        lbl = trim(lbl);
        LocalFixup fx;
        fx.word_index = wi;
        fx.kind = kind;
        if (lbl.size() >= 2 && (lbl.back() == 'f' || lbl.back() == 'b') && std::isdigit(static_cast<unsigned char>(lbl[0]))) {
            uint64_t n = 0;
            if (!parse_uint(lbl.substr(0, lbl.size() - 1), n)) return false;
            fx.num_label = static_cast<int>(n);
            fx.num_forward = (lbl.back() == 'f');
        } else {
            fx.target = std::string(lbl);
        }
        local_fixups.push_back(std::move(fx));
        return true;
    }
};

// Parse shift/extend modifier: "lsl #N", "lsr #N", "asr #N", "ror #N", "uxtw #N", etc.
struct ShiftMod {
    enum Kind : uint8_t { None, LSL, LSR, ASR, ROR, UXTB, UXTH, UXTW, UXTX, SXTB, SXTH, SXTW, SXTX };
    Kind kind = None;
    uint32_t amount = 0;
};

bool parse_shift(std::string_view s, ShiftMod& out) {
    s = trim(s);
    auto sp = s.find(' ');
    std::string_view k = (sp == std::string_view::npos) ? s : trim(s.substr(0, sp));
    if      (k == "lsl")  out.kind = ShiftMod::LSL;
    else if (k == "lsr")  out.kind = ShiftMod::LSR;
    else if (k == "asr")  out.kind = ShiftMod::ASR;
    else if (k == "ror")  out.kind = ShiftMod::ROR;
    else if (k == "uxtb") out.kind = ShiftMod::UXTB;
    else if (k == "uxth") out.kind = ShiftMod::UXTH;
    else if (k == "uxtw") out.kind = ShiftMod::UXTW;
    else if (k == "uxtx") out.kind = ShiftMod::UXTX;
    else if (k == "sxtb") out.kind = ShiftMod::SXTB;
    else if (k == "sxth") out.kind = ShiftMod::SXTH;
    else if (k == "sxtw") out.kind = ShiftMod::SXTW;
    else if (k == "sxtx") out.kind = ShiftMod::SXTX;
    else return false;
    if (sp != std::string_view::npos) {
        int64_t amt = 0;
        if (!parse_imm(s.substr(sp + 1), amt) || amt < 0) return false;
        out.amount = static_cast<uint32_t>(amt);
    } else {
        out.amount = 0;
    }
    return true;
}

bool encode_add_sub(AssemblerState& st, bool is_sub, bool set_flags,
                    std::string_view ops[6], int nops, std::string& err) {
    Reg rd, rn;
    if (nops < 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) {
        err = "bad add/sub operands";
        return false;
    }
    // Vector ADD/SUB: add Vd.T, Vn.T, Vm.T
    if (rd.kind == RegKind::Vec && !set_flags) {
        Reg rm;
        if (nops != 3 || !parse_reg(ops[2], rm) || rn.kind != RegKind::Vec || rm.kind != RegKind::Vec) {
            err = "bad vector add/sub";
            return false;
        }
        uint32_t base = is_sub ? 0x2e208400u : 0x0e208400u;
        st.emit(base | (uint32_t(rd.q) << 30) | (uint32_t(rd.esize) << 22) |
                (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    uint32_t sf = is_64(rd) ? 1u : 0u;
    uint32_t op = is_sub ? 1u : 0u;
    uint32_t S = set_flags ? 1u : 0u;

    // Special: add x17, x17, :lo12:SYM(ds2_helper_*)
    if (!is_sub && !set_flags && nops == 3 && ops[2].size() > 6 && ops[2].substr(0, 6) == ":lo12:") {
        std::string_view sym = unwrap_sym(ops[2].substr(6));
        if (st.elf_compat) {
            uint32_t wi = st.cur_word();
            st.emit(0x91000000u | (uint32_t(rn.num) << 5) | rd.num);
            st.out.fixups.push_back({wi, ExtFixupKind::AddLo12, std::string(sym)});
            return true;
        }
        int slot = runtime_slot_for_symbol(sym);
        if (slot < 0) {
            err = "unknown :lo12: external symbol: " + std::string(sym);
            return false;
        }
        // Load patched 64-bit host pointer directly from code_base + 8 * slot:
        //   ldr Xt, [Xn, #(8 * slot)]  -> 0xf9400000 | (slot << 10) | (rn << 5) | rd
        st.emit(0xf9400000u | (static_cast<uint32_t>(slot) << 10) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    // Immediate form: add/sub Rd, Rn, #imm[, lsl #12]
    if (!ops[2].empty() && ops[2][0] == '#') {
        int64_t imm = 0;
        if (!parse_imm(ops[2], imm)) { err = "bad add/sub imm"; return false; }
        uint32_t sh = 0;
        if (nops == 4) {
            ShiftMod sm;
            if (!parse_shift(ops[3], sm) || sm.kind != ShiftMod::LSL || (sm.amount != 0 && sm.amount != 12)) {
                err = "bad add/sub imm shift";
                return false;
            }
            sh = (sm.amount == 12) ? 1u : 0u;
        }
        if (imm < 0 || imm > 4095) { err = "add/sub imm out of 12-bit range"; return false; }
        uint32_t w = (sf << 31) | (op << 30) | (S << 29) | (0x22u << 23) | (sh << 22) |
                     (static_cast<uint32_t>(imm) << 10) | (uint32_t(rn.num) << 5) | rd.num;
        st.emit(w);
        return true;
    }

    // Register / shifted / extended register form
    Reg rm;
    if (!parse_reg(ops[2], rm) || !is_gpr(rm)) { err = "bad add/sub rm"; return false; }
    if (nops == 4) {
        ShiftMod sm;
        if (!parse_shift(ops[3], sm)) { err = "bad add/sub shift"; return false; }
        if (sm.kind >= ShiftMod::UXTB) {
            uint32_t option = static_cast<uint32_t>(sm.kind - ShiftMod::UXTB);
            uint32_t w = (sf << 31) | (op << 30) | (S << 29) | (0x0bu << 24) | (1u << 21) |
                         (uint32_t(rm.num) << 16) | (option << 13) | ((sm.amount & 7u) << 10) |
                         (uint32_t(rn.num) << 5) | rd.num;
            st.emit(w);
            return true;
        }
        uint32_t sh = (sm.kind == ShiftMod::LSL) ? 0u : (sm.kind == ShiftMod::LSR) ? 1u : 2u;
        uint32_t w = (sf << 31) | (op << 30) | (S << 29) | (0x0bu << 24) | (sh << 22) |
                     (uint32_t(rm.num) << 16) | ((sm.amount & 0x3fu) << 10) |
                     (uint32_t(rn.num) << 5) | rd.num;
        st.emit(w);
        return true;
    }
    // Plain register form (note: if rd or rn is SP, must use extended register UXTX #0!)
    if (rd.kind == RegKind::SP || rn.kind == RegKind::SP) {
        uint32_t w = (sf << 31) | (op << 30) | (S << 29) | (0x0bu << 24) | (1u << 21) |
                     (uint32_t(rm.num) << 16) | (3u << 13) | (uint32_t(rn.num) << 5) | rd.num;
        st.emit(w);
        return true;
    }
    uint32_t w = (sf << 31) | (op << 30) | (S << 29) | (0x0bu << 24) |
                 (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num;
    st.emit(w);
    return true;
}

bool encode_logical(AssemblerState& st, uint32_t opc, bool invert_rm,
                    std::string_view ops[6], int nops, std::string& err) {
    Reg rd, rn;
    if (nops < 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) {
        err = "bad logical operands";
        return false;
    }
    if (rd.kind == RegKind::Vec) {
        Reg rm;
        if (nops != 3 || !parse_reg(ops[2], rm) || rn.kind != RegKind::Vec || rm.kind != RegKind::Vec) {
            err = "bad vector logical operands";
            return false;
        }
        uint32_t base = 0;
        if (opc == 0 && !invert_rm) base = 0x0e201c00u;      // AND
        else if (opc == 0 && invert_rm) base = 0x0e601c00u;  // BIC
        else if (opc == 1 && !invert_rm) base = 0x0ea01c00u; // ORR
        else if (opc == 1 && invert_rm) base = 0x0ee01c00u;  // ORN
        else if (opc == 2 && !invert_rm) base = 0x2e201c00u; // EOR
        else { err = "unsupported vector logical op"; return false; }
        st.emit(base | (uint32_t(rd.q) << 30) | (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    uint32_t sf = is_64(rd) ? 1u : 0u;
    if (!ops[2].empty() && ops[2][0] == '#') {
        int64_t imm = 0;
        if (!parse_imm(ops[2], imm)) { err = "bad logical imm"; return false; }
        uint64_t uval = static_cast<uint64_t>(imm);
        if (invert_rm) uval = ~uval; // bic Rd, Rn, #imm -> and Rd, Rn, #~imm
        uint32_t N = 0, immr = 0, imms = 0;
        if (!encode_logical_imm(uval, sf != 0, N, immr, imms)) {
            err = "unencodable logical bitmask immediate";
            return false;
        }
        uint32_t w = (sf << 31) | (opc << 29) | (0x24u << 23) | (N << 22) |
                     (immr << 16) | (imms << 10) | (uint32_t(rn.num) << 5) | rd.num;
        st.emit(w);
        return true;
    }

    Reg rm;
    if (!parse_reg(ops[2], rm) || !is_gpr(rm)) { err = "bad logical rm"; return false; }
    uint32_t shift_type = 0, shift_amt = 0;
    if (nops == 4) {
        ShiftMod sm;
        if (!parse_shift(ops[3], sm) || sm.kind > ShiftMod::ROR) { err = "bad logical shift"; return false; }
        shift_type = static_cast<uint32_t>(sm.kind - ShiftMod::LSL);
        shift_amt = sm.amount;
    }
    uint32_t w = (sf << 31) | (opc << 29) | (0x0au << 24) | (shift_type << 22) | (invert_rm ? (1u << 21) : 0u) |
                 (uint32_t(rm.num) << 16) | ((shift_amt & 0x3fu) << 10) | (uint32_t(rn.num) << 5) | rd.num;
    st.emit(w);
    return true;
}

bool encode_ldr_str(AssemblerState& st, std::string_view mnem, std::string_view ops[6], int nops, std::string& err) {
    bool is_load = (mnem[0] == 'l');
    Reg rt;
    if (nops < 2 || !parse_reg(ops[0], rt)) { err = "bad ldr/str rt"; return false; }

    // Determine size (0=8b, 1=16b, 2=32b, 3=64b), V (0=GPR, 1=SIMD/FP), opc
    uint32_t size = 0, V = 0, opc = 0;
    bool is_ldrsw = (mnem == "ldrsw");
    if (mnem == "ldrb" || mnem == "strb") {
        size = 0; V = 0; opc = is_load ? 1u : 0u;
    } else if (mnem == "ldrh" || mnem == "strh") {
        size = 1; V = 0; opc = is_load ? 1u : 0u;
    } else if (is_ldrsw) {
        size = 2; V = 0; opc = 2u; // sign-extend 32 -> 64
    } else if (rt.kind == RegKind::W) {
        size = 2; V = 0; opc = is_load ? 1u : 0u;
    } else if (rt.kind == RegKind::X) {
        size = 3; V = 0; opc = is_load ? 1u : 0u;
    } else if (rt.kind == RegKind::B) {
        size = 0; V = 1; opc = is_load ? 1u : 0u;
    } else if (rt.kind == RegKind::H) {
        size = 1; V = 1; opc = is_load ? 1u : 0u;
    } else if (rt.kind == RegKind::S) {
        size = 2; V = 1; opc = is_load ? 1u : 0u;
    } else if (rt.kind == RegKind::D) {
        size = 3; V = 1; opc = is_load ? 1u : 0u;
    } else if (rt.kind == RegKind::Q) {
        size = 0; V = 1; opc = is_load ? 3u : 2u;
    } else {
        err = "unsupported ldr/str register";
        return false;
    }
    uint32_t scale = (rt.kind == RegKind::Q) ? 4u : size;

    std::string_view mem = trim(ops[1]);
    bool pre_index = false, post_index = false;
    if (mem.size() >= 3 && mem.front() == '[' && mem.substr(mem.size() - 2) == "]!") {
        pre_index = true;
        mem = mem.substr(1, mem.size() - 3);
    } else if (mem.size() >= 2 && mem.front() == '[' && mem.back() == ']') {
        mem = mem.substr(1, mem.size() - 2);
        if (nops == 3) post_index = true;
    } else {
        err = "malformed memory operand: " + std::string(ops[1]);
        return false;
    }

    std::string_view mparts[6];
    int nm = split_operands(mem, mparts);
    Reg rn;
    if (nm < 1 || !parse_reg(mparts[0], rn) || (rn.kind != RegKind::X && rn.kind != RegKind::SP)) {
        err = "bad base reg in ldr/str";
        return false;
    }

    if (post_index) {
        int64_t imm9 = 0;
        if (!parse_imm(ops[2], imm9) || imm9 < -256 || imm9 > 255) {
            err = "post-index imm9 out of range";
            return false;
        }
        uint32_t w = (size << 30) | (0x38u << 24) | (V << 26) | (opc << 22) |
                     ((static_cast<uint32_t>(imm9) & 0x1ffu) << 12) | (1u << 10) |
                     (uint32_t(rn.num) << 5) | rt.num;
        st.emit(w);
        return true;
    }
    if (pre_index) {
        int64_t imm9 = 0;
        if (nm != 2 || !parse_imm(mparts[1], imm9) || imm9 < -256 || imm9 > 255) {
            err = "pre-index imm9 out of range";
            return false;
        }
        uint32_t w = (size << 30) | (0x38u << 24) | (V << 26) | (opc << 22) |
                     ((static_cast<uint32_t>(imm9) & 0x1ffu) << 12) | (3u << 10) |
                     (uint32_t(rn.num) << 5) | rt.num;
        st.emit(w);
        return true;
    }
    if (nm == 1) {
        // [Xn] -> unsigned offset 0
        uint32_t w = (size << 30) | (0x39u << 24) | (V << 26) | (opc << 22) |
                     (uint32_t(rn.num) << 5) | rt.num;
        st.emit(w);
        return true;
    }
    if (nm == 2 && !mparts[1].empty() && mparts[1][0] == '#') {
        int64_t imm = 0;
        if (!parse_imm(mparts[1], imm)) { err = "bad ldr/str imm"; return false; }
        uint32_t step = 1u << scale;
        if (imm >= 0 && (imm % step) == 0 && (imm / step) <= 4095) {
            uint32_t imm12 = static_cast<uint32_t>(imm / step);
            uint32_t w = (size << 30) | (0x39u << 24) | (V << 26) | (opc << 22) |
                         (imm12 << 10) | (uint32_t(rn.num) << 5) | rt.num;
            st.emit(w);
            return true;
        }
        // Fallback to unscaled LDUR/STUR if in [-256, 255]
        if (imm >= -256 && imm <= 255) {
            uint32_t w = (size << 30) | (0x38u << 24) | (V << 26) | (opc << 22) |
                         ((static_cast<uint32_t>(imm) & 0x1ffu) << 12) |
                         (uint32_t(rn.num) << 5) | rt.num;
            st.emit(w);
            return true;
        }
        err = "ldr/str offset out of range";
        return false;
    }
    // Register offset: [Xn, Xm{, lsl #scale}]
    Reg rm;
    if (!parse_reg(mparts[1], rm) || !is_gpr(rm)) { err = "bad register offset in ldr/str"; return false; }
    uint32_t option = is_64(rm) ? 3u : 2u; // LSL/UXTX=3, UXTW=2
    uint32_t S = 0;
    if (nm == 3) {
        ShiftMod sm;
        if (!parse_shift(mparts[2], sm)) { err = "bad shift in ldr/str [Xn, Xm, ...]"; return false; }
        if (sm.kind == ShiftMod::LSL) option = 3u;
        else if (sm.kind == ShiftMod::UXTW) option = 2u;
        else if (sm.kind == ShiftMod::SXTW) option = 6u;
        else if (sm.kind == ShiftMod::SXTX) option = 7u;
        S = (sm.amount != 0) ? 1u : 0u;
    }
    uint32_t w = (size << 30) | (0x38u << 24) | (V << 26) | (opc << 22) | (1u << 21) |
                 (uint32_t(rm.num) << 16) | (option << 13) | (S << 12) | (2u << 10) |
                 (uint32_t(rn.num) << 5) | rt.num;
    st.emit(w);
    return true;
}

bool encode_ldp_stp(AssemblerState& st, bool is_load, std::string_view ops[6], int nops, std::string& err) {
    Reg rt1, rt2;
    if (nops < 3 || !parse_reg(ops[0], rt1) || !parse_reg(ops[1], rt2)) {
        err = "bad ldp/stp regs";
        return false;
    }
    uint32_t opc = 0, V = 0, scale = 0;
    if (rt1.kind == RegKind::W) { opc = 0; V = 0; scale = 2; }
    else if (rt1.kind == RegKind::X) { opc = 2; V = 0; scale = 3; }
    else if (rt1.kind == RegKind::S) { opc = 0; V = 1; scale = 2; }
    else if (rt1.kind == RegKind::D) { opc = 1; V = 1; scale = 3; }
    else if (rt1.kind == RegKind::Q) { opc = 2; V = 1; scale = 4; }
    else { err = "unsupported ldp/stp reg kind"; return false; }

    std::string_view mem = trim(ops[2]);
    uint32_t mode = 2u; // signed offset
    int64_t imm = 0;
    if (mem.size() >= 3 && mem.front() == '[' && mem.substr(mem.size() - 2) == "]!") {
        mode = 3u; // pre-index
        mem = mem.substr(1, mem.size() - 3);
    } else if (mem.size() >= 2 && mem.front() == '[' && mem.back() == ']') {
        mem = mem.substr(1, mem.size() - 2);
        if (nops == 4) {
            mode = 1u; // post-index
            if (!parse_imm(ops[3], imm)) { err = "bad ldp/stp post imm"; return false; }
        }
    } else {
        err = "bad ldp/stp memory operand";
        return false;
    }
    std::string_view mparts[6];
    int nm = split_operands(mem, mparts);
    Reg rn;
    if (nm < 1 || !parse_reg(mparts[0], rn)) { err = "bad ldp/stp base"; return false; }
    if (nm == 2) {
        if (!parse_imm(mparts[1], imm)) { err = "bad ldp/stp imm"; return false; }
    }
    int64_t step = 1LL << scale;
    if ((imm % step) != 0) { err = "unaligned ldp/stp imm"; return false; }
    int64_t imm7 = imm / step;
    if (imm7 < -64 || imm7 > 63) { err = "ldp/stp imm7 out of range"; return false; }
    uint32_t w = (opc << 30) | (0x28u << 24) | (V << 26) | (mode << 23) | (is_load ? (1u << 22) : 0u) |
                 ((static_cast<uint32_t>(imm7) & 0x7fu) << 15) | (uint32_t(rt2.num) << 10) |
                 (uint32_t(rn.num) << 5) | rt1.num;
    st.emit(w);
    return true;
}

bool encode_instruction(AssemblerState& st, std::string_view mnem, std::string_view ops_str, std::string& err) {
    std::string_view ops[6];
    int nops = split_operands(ops_str, ops);

    // --- Fast path for top-frequency mnemonics ---
    if (mnem == "mov") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd)) { err = "bad mov"; return false; }
        if (rd.kind == RegKind::Vec) {
            if (!parse_reg(ops[1], rn) || rn.kind != RegKind::Vec) { err = "bad vec mov"; return false; }
            // ORR Vd.16b, Vn.16b, Vn.16b
            st.emit(0x0ea01c00u | (uint32_t(rd.q) << 30) | (uint32_t(rn.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        if (!ops[1].empty() && ops[1][0] == '#') {
            int64_t imm = 0;
            if (!parse_imm(ops[1], imm)) { err = "bad mov imm"; return false; }
            bool is64 = is_64(rd);
            uint64_t u = is64 ? static_cast<uint64_t>(imm) : static_cast<uint32_t>(imm);
            uint32_t sf = is64 ? 1u : 0u;
            // Match Clang/LLVM immediate mov preference: MOVZ -> MOVN -> ORR bitmask
            if (u <= 0xffffu) {
                st.emit((sf << 31) | 0x52800000u | (static_cast<uint32_t>(u) << 5) | rd.num);
                return true;
            }
            for (int hw = 1; hw < (is64 ? 4 : 2); ++hw) {
                if ((u & ~(uint64_t(0xffffu) << (hw * 16))) == 0) {
                    uint32_t chunk = static_cast<uint32_t>((u >> (hw * 16)) & 0xffffu);
                    st.emit((sf << 31) | 0x52800000u | (uint32_t(hw) << 21) | (chunk << 5) | rd.num);
                    return true;
                }
            }
            uint64_t inv = is64 ? ~u : (~u & 0xffffffffULL);
            for (int hw = 0; hw < (is64 ? 4 : 2); ++hw) {
                if ((inv & ~(uint64_t(0xffffu) << (hw * 16))) == 0) {
                    uint32_t chunk = static_cast<uint32_t>((inv >> (hw * 16)) & 0xffffu);
                    st.emit((sf << 31) | 0x12800000u | (uint32_t(hw) << 21) | (chunk << 5) | rd.num);
                    return true;
                }
            }
            uint32_t N = 0, immr = 0, imms = 0;
            if (encode_logical_imm(u, is64, N, immr, imms)) {
                st.emit((sf << 31) | (1u << 29) | (0x24u << 23) | (N << 22) | (immr << 16) | (imms << 10) | (31u << 5) | rd.num);
                return true;
            }
            err = "unencodable mov immediate";
            return false;
        }
        if (!parse_reg(ops[1], rn)) { err = "bad mov src"; return false; }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        if (rd.kind == RegKind::SP || rn.kind == RegKind::SP || rd.kind == RegKind::WSP || rn.kind == RegKind::WSP) {
            // ADD Rd, Rn, #0
            st.emit((sf << 31) | 0x11000000u | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        // ORR Rd, xzr/wzr, Rm
        st.emit((sf << 31) | 0x2a0003e0u | (uint32_t(rn.num) << 16) | rd.num);
        return true;
    }

    if (mnem == "add")  return encode_add_sub(st, false, false, ops, nops, err);
    if (mnem == "adds") return encode_add_sub(st, false, true,  ops, nops, err);
    if (mnem == "sub")  return encode_add_sub(st, true,  false, ops, nops, err);
    if (mnem == "subs") return encode_add_sub(st, true,  true,  ops, nops, err);

    if (mnem == "cmp" || mnem == "cmn") {
        // Alias for SUBS/ADDS xzr/wzr, Rn, Op2
        if (nops < 2) { err = "bad cmp/cmn"; return false; }
        Reg rn;
        if (!parse_reg(ops[0], rn)) { err = "bad cmp rn"; return false; }
        std::string_view aops[6];
        aops[0] = is_64(rn) ? "xzr" : "wzr";
        for (int i = 0; i < nops && i < 5; ++i) aops[i + 1] = ops[i];
        return encode_add_sub(st, mnem == "cmp", true, aops, nops + 1, err);
    }

    if (mnem == "movz" || mnem == "movk" || mnem == "movn") {
        Reg rd;
        int64_t imm = 0;
        if (nops < 2 || !parse_reg(ops[0], rd) || !parse_imm(ops[1], imm)) { err = "bad movz/k/n"; return false; }
        uint32_t hw = 0;
        if (nops == 3) {
            ShiftMod sm;
            if (!parse_shift(ops[2], sm) || sm.kind != ShiftMod::LSL || (sm.amount % 16) != 0) {
                err = "bad movz/k/n shift";
                return false;
            }
            hw = sm.amount / 16u;
        }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        uint32_t opc = (mnem == "movn") ? 0u : (mnem == "movz") ? 2u : 3u;
        st.emit((sf << 31) | (opc << 29) | (0x25u << 23) | (hw << 21) |
                ((static_cast<uint32_t>(imm) & 0xffffu) << 5) | rd.num);
        return true;
    }

    if (mnem == "ldr" || mnem == "str" || mnem == "ldrb" || mnem == "strb" ||
        mnem == "ldrh" || mnem == "strh" || mnem == "ldrsw") {
        return encode_ldr_str(st, mnem, ops, nops, err);
    }
    if (mnem == "ldp" || mnem == "stp") {
        return encode_ldp_stp(st, mnem == "ldp", ops, nops, err);
    }

    if (mnem == "and")  return encode_logical(st, 0, false, ops, nops, err);
    if (mnem == "bic")  return encode_logical(st, 0, true,  ops, nops, err);
    if (mnem == "orr")  return encode_logical(st, 1, false, ops, nops, err);
    if (mnem == "orn")  return encode_logical(st, 1, true,  ops, nops, err);
    if (mnem == "eor")  return encode_logical(st, 2, false, ops, nops, err);
    if (mnem == "ands") return encode_logical(st, 3, false, ops, nops, err);
    if (mnem == "tst") {
        if (nops < 2) { err = "bad tst"; return false; }
        Reg rn;
        if (!parse_reg(ops[0], rn)) { err = "bad tst rn"; return false; }
        std::string_view aops[6];
        aops[0] = is_64(rn) ? "xzr" : "wzr";
        for (int i = 0; i < nops && i < 5; ++i) aops[i + 1] = ops[i];
        return encode_logical(st, 3, false, aops, nops + 1, err);
    }

    // Branches
    if (mnem == "b" || mnem == "bl") {
        if (nops != 1) { err = "bad b/bl"; return false; }
        uint32_t base = (mnem == "bl") ? 0x94000000u : 0x14000000u;
        uint32_t wi = st.cur_word();
        st.emit(base);
        std::string_view tgt = ops[0];
        if (!tgt.empty() && (tgt[0] == '.' || std::isdigit(static_cast<unsigned char>(tgt[0])))) {
            return st.add_local_target(wi, LocalFixupKind::B26, tgt);
        }
        st.out.fixups.push_back({wi, (mnem == "bl") ? ExtFixupKind::Call26 : ExtFixupKind::Jump26,
                                 std::string(unwrap_sym(tgt))});
        return true;
    }

    if (mnem.size() == 4 && mnem[0] == 'b' && mnem[1] == '.') {
        int cond = parse_cond(mnem.substr(2));
        if (cond < 0 || nops != 1) { err = "bad b.cond"; return false; }
        uint32_t wi = st.cur_word();
        st.emit(0x54000000u | static_cast<uint32_t>(cond));
        return st.add_local_target(wi, LocalFixupKind::BCond19, ops[0]);
    }

    if (mnem == "cbz" || mnem == "cbnz") {
        Reg rt;
        if (nops != 2 || !parse_reg(ops[0], rt) || !is_gpr(rt)) { err = "bad cbz/cbnz"; return false; }
        uint32_t sf = is_64(rt) ? 1u : 0u;
        uint32_t op = (mnem == "cbnz") ? 1u : 0u;
        uint32_t wi = st.cur_word();
        st.emit((sf << 31) | (0x34u << 24) | (op << 24) | rt.num);
        return st.add_local_target(wi, LocalFixupKind::Cbz19, ops[1]);
    }

    if (mnem == "tbz" || mnem == "tbnz") {
        Reg rt;
        int64_t bit = 0;
        if (nops != 3 || !parse_reg(ops[0], rt) || !parse_imm(ops[1], bit) || bit < 0 || bit > 63) {
            err = "bad tbz/tbnz";
            return false;
        }
        uint32_t b5 = static_cast<uint32_t>((bit >> 5) & 1);
        uint32_t b40 = static_cast<uint32_t>(bit & 31);
        uint32_t op = (mnem == "tbnz") ? 1u : 0u;
        uint32_t wi = st.cur_word();
        st.emit((b5 << 31) | (0x36u << 24) | (op << 24) | (b40 << 19) | rt.num);
        return st.add_local_target(wi, LocalFixupKind::Tbz14, ops[2]);
    }

    if (mnem == "ret") {
        uint32_t rn = 30u;
        if (nops == 1) {
            Reg r;
            if (!parse_reg(ops[0], r) || r.kind != RegKind::X) { err = "bad ret"; return false; }
            rn = r.num;
        }
        st.emit(0xd65f0000u | (rn << 5));
        return true;
    }
    if (mnem == "br" || mnem == "blr") {
        Reg r;
        if (nops != 1 || !parse_reg(ops[0], r) || r.kind != RegKind::X) { err = "bad br/blr"; return false; }
        st.emit(((mnem == "blr") ? 0xd63f0000u : 0xd61f0000u) | (uint32_t(r.num) << 5));
        return true;
    }

    if (mnem == "adr") {
        Reg rd;
        if (nops != 2 || !parse_reg(ops[0], rd) || rd.kind != RegKind::X) { err = "bad adr"; return false; }
        uint32_t wi = st.cur_word();
        st.emit(0x10000000u | rd.num);
        return st.add_local_target(wi, LocalFixupKind::Adr21, ops[1]);
    }
    if (mnem == "adrp") {
        Reg rd;
        if (nops != 2 || !parse_reg(ops[0], rd) || rd.kind != RegKind::X) { err = "bad adrp"; return false; }
        std::string_view sym = unwrap_sym(ops[1]);
        uint32_t wi = st.cur_word();
        st.emit(0x90000000u | rd.num);
        if (st.elf_compat) {
            st.out.fixups.push_back({wi, ExtFixupKind::Adrp21, std::string(sym)});
        } else {
            st.out.fixups.push_back({wi, ExtFixupKind::AdrpBridgePage, std::string(sym)});
        }
        return true;
    }

    // System / Barrier / Hints
    if (mnem == "mrs") {
        Reg rd;
        if (nops != 2 || !parse_reg(ops[0], rd) || rd.kind != RegKind::X) { err = "bad mrs"; return false; }
        if (ops[1] == "nzcv")       { st.emit(0xd53b4200u | rd.num); return true; }
        if (ops[1] == "cntvct_el0") { st.emit(0xd53be040u | rd.num); return true; }
        if (ops[1] == "fpcr")       { st.emit(0xd53b4400u | rd.num); return true; }
        if (ops[1] == "fpsr")       { st.emit(0xd53b4420u | rd.num); return true; }
        err = "unsupported mrs sysreg: " + std::string(ops[1]);
        return false;
    }
    if (mnem == "msr") {
        Reg rt;
        if (nops != 2 || !parse_reg(ops[1], rt) || rt.kind != RegKind::X) { err = "bad msr"; return false; }
        if (ops[0] == "nzcv") { st.emit(0xd51b4200u | rt.num); return true; }
        if (ops[0] == "fpcr") { st.emit(0xd51b4400u | rt.num); return true; }
        if (ops[0] == "fpsr") { st.emit(0xd51b4420u | rt.num); return true; }
        err = "unsupported msr sysreg: " + std::string(ops[0]);
        return false;
    }
    if (mnem == "nop")   { st.emit(kArm64Nop); return true; }
    if (mnem == "yield") { st.emit(0xd503203fu); return true; }
    if (mnem == "clrex") { st.emit(0xd5033f5fu); return true; }
    if (mnem == "dmb") {
        uint32_t crm = 15u;
        if (nops == 1) {
            if      (ops[0] == "ish")   crm = 11u;
            else if (ops[0] == "ishst") crm = 10u;
            else if (ops[0] == "ishld") crm = 9u;
            else if (ops[0] == "sy")    crm = 15u;
            else { err = "unsupported dmb option"; return false; }
        }
        st.emit(0xd50330bfu | (crm << 8));
        return true;
    }
    if (mnem == "brk") {
        int64_t imm = 0;
        if (nops != 1 || !parse_imm(ops[0], imm)) { err = "bad brk"; return false; }
        st.emit(0xd4200000u | ((static_cast<uint32_t>(imm) & 0xffffu) << 5));
        return true;
    }

    // Conditional select / set
    if (mnem == "cset") {
        Reg rd;
        int cond = (nops == 2) ? parse_cond(ops[1]) : -1;
        if (cond < 0 || !parse_reg(ops[0], rd) || !is_gpr(rd)) { err = "bad cset"; return false; }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        // CSINC Rd, xzr/wzr, xzr/wzr, invert(cond)
        st.emit((sf << 31) | 0x1a9f07e0u | (static_cast<uint32_t>(cond ^ 1) << 12) | rd.num);
        return true;
    }
    if (mnem == "csel") {
        Reg rd, rn, rm;
        int cond = (nops == 4) ? parse_cond(ops[3]) : -1;
        if (cond < 0 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm)) {
            err = "bad csel";
            return false;
        }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        st.emit((sf << 31) | 0x1a800000u | (uint32_t(rm.num) << 16) |
                (static_cast<uint32_t>(cond) << 12) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    // Bitfield / Extend / Shift / Rotate
    if (mnem == "uxtb" || mnem == "uxth" || mnem == "sxtb" || mnem == "sxth" || mnem == "sxtw") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) { err = "bad ext"; return false; }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        uint32_t N = sf;
        bool is_signed = (mnem[0] == 's');
        uint32_t opc = is_signed ? 0u : 2u; // SBFM=0, UBFM=2
        uint32_t imms = (mnem == "uxtb" || mnem == "sxtb") ? 7u :
                        (mnem == "uxth" || mnem == "sxth") ? 15u : 31u;
        st.emit((sf << 31) | (opc << 29) | (0x26u << 23) | (N << 22) | (imms << 10) |
                (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }
    if (mnem == "bfi" || mnem == "ubfx" || mnem == "sbfx") {
        Reg rd, rn;
        int64_t lsb = 0, width = 0;
        if (nops != 4 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) ||
            !parse_imm(ops[2], lsb) || !parse_imm(ops[3], width)) {
            err = "bad bitfield";
            return false;
        }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        uint32_t regbits = sf ? 64u : 32u;
        uint32_t opc = (mnem == "sbfx") ? 0u : (mnem == "bfi") ? 1u : 2u;
        uint32_t immr = (mnem == "bfi") ? ((regbits - static_cast<uint32_t>(lsb)) % regbits)
                                        : static_cast<uint32_t>(lsb);
        uint32_t imms = (mnem == "bfi") ? static_cast<uint32_t>(width - 1)
                                        : static_cast<uint32_t>(lsb + width - 1);
        st.emit((sf << 31) | (opc << 29) | (0x26u << 23) | (sf << 22) |
                (immr << 16) | (imms << 10) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "lsl" || mnem == "lsr" || mnem == "asr" || mnem == "ror") {
        Reg rd, rn;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) { err = "bad shift"; return false; }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        uint32_t regbits = sf ? 64u : 32u;
        if (!ops[2].empty() && ops[2][0] == '#') {
            int64_t sh = 0;
            if (!parse_imm(ops[2], sh) || sh < 0 || sh >= static_cast<int64_t>(regbits)) {
                err = "bad shift immediate";
                return false;
            }
            uint32_t s = static_cast<uint32_t>(sh);
            if (mnem == "ror") {
                // EXTR Rd, Rn, Rn, #s
                st.emit((sf << 31) | 0x13800000u | (sf << 22) | (uint32_t(rn.num) << 16) |
                        (s << 10) | (uint32_t(rn.num) << 5) | rd.num);
                return true;
            }
            if (mnem == "lsl") {
                // UBFM Rd, Rn, #(-s mod regbits), #(regbits - 1 - s)
                uint32_t immr = (regbits - s) % regbits;
                uint32_t imms = regbits - 1u - s;
                st.emit((sf << 31) | (2u << 29) | (0x26u << 23) | (sf << 22) |
                        (immr << 16) | (imms << 10) | (uint32_t(rn.num) << 5) | rd.num);
                return true;
            }
            // lsr -> UBFM Rd, Rn, #s, #(regbits-1); asr -> SBFM Rd, Rn, #s, #(regbits-1)
            uint32_t opc = (mnem == "asr") ? 0u : 2u;
            st.emit((sf << 31) | (opc << 29) | (0x26u << 23) | (sf << 22) |
                    (s << 16) | ((regbits - 1u) << 10) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        // Variable register shift: LSLV/LSRV/ASRV/RORV
        Reg rm;
        if (!parse_reg(ops[2], rm)) { err = "bad var shift rm"; return false; }
        uint32_t op2 = (mnem == "lsl") ? 0u : (mnem == "lsr") ? 1u : (mnem == "asr") ? 2u : 3u;
        st.emit((sf << 31) | 0x1ac02000u | (uint32_t(rm.num) << 16) | (op2 << 10) |
                (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "extr") {
        Reg rd, rn, rm;
        int64_t lsb = 0;
        if (nops != 4 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm) ||
            !parse_imm(ops[3], lsb)) {
            err = "bad extr";
            return false;
        }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        st.emit((sf << 31) | 0x13800000u | (sf << 22) | (uint32_t(rm.num) << 16) |
                ((static_cast<uint32_t>(lsb) & 0x3fu) << 10) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    // Carry / Neg / Mvn / Mul / Div / Bit-ops
    if (mnem == "adcs" || mnem == "sbcs" || mnem == "adc" || mnem == "sbc") {
        Reg rd, rn, rm;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm)) {
            err = "bad adc/sbc";
            return false;
        }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        uint32_t op = (mnem[0] == 's') ? 1u : 0u;
        uint32_t S = (mnem.back() == 's') ? 1u : 0u;
        st.emit((sf << 31) | (op << 30) | (S << 29) | 0x1a000000u |
                (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "neg" || mnem == "negs") {
        Reg rd, rm;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rm)) { err = "bad neg"; return false; }
        if (rd.kind == RegKind::Vec && mnem == "neg") {
            st.emit(0x2e20b800u | (uint32_t(rd.q) << 30) | (uint32_t(rd.esize) << 22) | (uint32_t(rm.num) << 5) | rd.num);
            return true;
        }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        uint32_t S = (mnem == "negs") ? 1u : 0u;
        // SUB/SUBS Rd, xzr/wzr, Rm
        st.emit((sf << 31) | (1u << 30) | (S << 29) | (0x0bu << 24) | (uint32_t(rm.num) << 16) | (31u << 5) | rd.num);
        return true;
    }

    if (mnem == "mvn") {
        Reg rd, rm;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rm)) { err = "bad mvn"; return false; }
        if (rd.kind == RegKind::Vec) {
            // NOT Vd.16b, Vn.16b
            st.emit(0x2e205800u | (uint32_t(rd.q) << 30) | (uint32_t(rm.num) << 5) | rd.num);
            return true;
        }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        // ORN Rd, xzr/wzr, Rm
        st.emit((sf << 31) | 0x2a2003e0u | (uint32_t(rm.num) << 16) | rd.num);
        return true;
    }

    if (mnem == "mul") {
        Reg rd, rn, rm;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm)) {
            err = "bad mul";
            return false;
        }
        if (rd.kind == RegKind::Vec) {
            st.emit(0x0e209c00u | (uint32_t(rd.q) << 30) | (uint32_t(rd.esize) << 22) |
                    (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        // MADD Rd, Rn, Rm, xzr/wzr
        st.emit((sf << 31) | 0x1b007c00u | (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "msub" || mnem == "madd") {
        Reg rd, rn, rm, ra;
        if (nops != 4 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm) || !parse_reg(ops[3], ra)) {
            err = "bad madd/msub";
            return false;
        }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        uint32_t o0 = (mnem == "msub") ? 1u : 0u;
        st.emit((sf << 31) | 0x1b000000u | (uint32_t(rm.num) << 16) | (o0 << 15) |
                (uint32_t(ra.num) << 10) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "smull" || mnem == "umull") {
        Reg rd, rn, rm;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm)) {
            err = "bad smull/umull";
            return false;
        }
        if (rd.kind == RegKind::Vec) {
            uint32_t base = (mnem == "umull") ? 0x2e20c000u : 0x0e20c000u;
            st.emit(base | (uint32_t(rn.esize) << 22) | (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        // SMADDL / UMADDL Xd, Wn, Wm, xzr
        uint32_t base = (mnem == "umull") ? 0x9ba07c00u : 0x9b207c00u;
        st.emit(base | (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "smulh" || mnem == "umulh") {
        Reg rd, rn, rm;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm)) {
            err = "bad smulh/umulh";
            return false;
        }
        uint32_t base = (mnem == "umulh") ? 0x9bc07c00u : 0x9b407c00u;
        st.emit(base | (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "udiv" || mnem == "sdiv") {
        Reg rd, rn, rm;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm)) {
            err = "bad udiv/sdiv";
            return false;
        }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        uint32_t o1 = (mnem == "sdiv") ? 1u : 0u;
        st.emit((sf << 31) | 0x1ac00800u | (uint32_t(rm.num) << 16) | (o1 << 10) |
                (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "clz" || mnem == "rbit" || mnem == "rev") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) { err = "bad clz/rbit/rev"; return false; }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        uint32_t opcode = (mnem == "rbit") ? 0u : (mnem == "clz") ? 4u : (sf ? 3u : 2u);
        st.emit((sf << 31) | 0x5ac00000u | (opcode << 10) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    // ARMv8.1 LSE atomics (swpal / casal / ldaddal) — lock-free hardware atomics that avoid
    // LL/SC reservation-granule livelocks on Apple Silicon's 128-byte cache lines.
    if (mnem == "swpal" || mnem == "swpalb" || mnem == "swpalh" ||
        mnem == "ldaddal" || mnem == "ldaddalb" || mnem == "ldaddalh" ||
        mnem == "casal" || mnem == "casalb" || mnem == "casalh") {
        Reg rs, rt, rn;
        if (nops != 3 || !parse_reg(ops[0], rs) || !parse_reg(ops[1], rt)) {
            err = "bad lse atomic";
            return false;
        }
        std::string_view mem = trim(ops[2]);
        if (mem.size() < 3 || mem.front() != '[' || mem.back() != ']' ||
            !parse_reg(mem.substr(1, mem.size() - 2), rn)) {
            err = "bad lse atomic mem";
            return false;
        }
        uint32_t sz = (mnem.back() == 'b') ? 0u : (mnem.back() == 'h') ? 1u : (is_64(rt) ? 3u : 2u);
        uint32_t base = (mnem[0] == 's') ? 0x38e08000u   // swpal*
                      : (mnem[0] == 'l') ? 0x38e00000u   // ldaddal*
                                         : 0x08e0fc00u;  // casal*
        st.emit((sz << 30) | base | (uint32_t(rs.num) << 16) | (uint32_t(rn.num) << 5) | rt.num);
        return true;
    }

    // Exclusive atomics (ldaxr/stlxr/ldaxp/stlxp)
    if (mnem == "ldaxr" || mnem == "ldaxrb" || mnem == "ldaxrh") {
        Reg rt, rn;
        if (nops != 2 || !parse_reg(ops[0], rt)) { err = "bad ldaxr"; return false; }
        std::string_view mem = trim(ops[1]);
        if (mem.size() < 3 || mem.front() != '[' || mem.back() != ']' || !parse_reg(mem.substr(1, mem.size() - 2), rn)) {
            err = "bad ldaxr mem";
            return false;
        }
        uint32_t sz = (mnem == "ldaxrb") ? 0u : (mnem == "ldaxrh") ? 1u : (is_64(rt) ? 3u : 2u);
        st.emit((sz << 30) | 0x085ffc00u | (uint32_t(rn.num) << 5) | rt.num);
        return true;
    }
    if (mnem == "stlxr" || mnem == "stlxrb" || mnem == "stlxrh") {
        Reg rs, rt, rn;
        if (nops != 3 || !parse_reg(ops[0], rs) || !parse_reg(ops[1], rt)) { err = "bad stlxr"; return false; }
        std::string_view mem = trim(ops[2]);
        if (mem.size() < 3 || mem.front() != '[' || mem.back() != ']' || !parse_reg(mem.substr(1, mem.size() - 2), rn)) {
            err = "bad stlxr mem";
            return false;
        }
        uint32_t sz = (mnem == "stlxrb") ? 0u : (mnem == "stlxrh") ? 1u : (is_64(rt) ? 3u : 2u);
        st.emit((sz << 30) | 0x0800fc00u | (uint32_t(rs.num) << 16) | (uint32_t(rn.num) << 5) | rt.num);
        return true;
    }
    if (mnem == "ldaxp") {
        Reg rt1, rt2, rn;
        if (nops != 3 || !parse_reg(ops[0], rt1) || !parse_reg(ops[1], rt2)) { err = "bad ldaxp"; return false; }
        std::string_view mem = trim(ops[2]);
        if (mem.size() < 3 || mem.front() != '[' || mem.back() != ']' || !parse_reg(mem.substr(1, mem.size() - 2), rn)) {
            err = "bad ldaxp mem";
            return false;
        }
        uint32_t sz = is_64(rt1) ? 3u : 2u;
        st.emit((sz << 30) | 0x087f8000u | (uint32_t(rt2.num) << 10) | (uint32_t(rn.num) << 5) | rt1.num);
        return true;
    }
    if (mnem == "stlxp") {
        Reg rs, rt1, rt2, rn;
        if (nops != 4 || !parse_reg(ops[0], rs) || !parse_reg(ops[1], rt1) || !parse_reg(ops[2], rt2)) {
            err = "bad stlxp";
            return false;
        }
        std::string_view mem = trim(ops[3]);
        if (mem.size() < 3 || mem.front() != '[' || mem.back() != ']' || !parse_reg(mem.substr(1, mem.size() - 2), rn)) {
            err = "bad stlxp mem";
            return false;
        }
        uint32_t sz = is_64(rt1) ? 3u : 2u;
        st.emit((sz << 30) | 0x08208000u | (uint32_t(rs.num) << 16) | (uint32_t(rt2.num) << 10) |
                (uint32_t(rn.num) << 5) | rt1.num);
        return true;
    }

    // ==================== Floating-Point & Advanced SIMD ====================
    if (mnem == "fmov") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) { err = "bad fmov"; return false; }
        if (is_fp_scalar(rd) && is_fp_scalar(rn)) {
            st.emit(0x1e204000u | (fp_type(rd) << 22) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        if (is_fp_scalar(rd) && is_gpr(rn)) {
            uint32_t sf = is_64(rn) ? 1u : 0u;
            st.emit((sf << 31) | 0x1e270000u | (fp_type(rd) << 22) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        if (is_gpr(rd) && is_fp_scalar(rn)) {
            uint32_t sf = is_64(rd) ? 1u : 0u;
            st.emit((sf << 31) | 0x1e260000u | (fp_type(rn) << 22) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        err = "unsupported fmov operand combination";
        return false;
    }

    if (mnem == "fadd" || mnem == "fsub" || mnem == "fmul" || mnem == "fdiv") {
        Reg rd, rn, rm;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm)) {
            err = "bad fp alu";
            return false;
        }
        if (is_fp_scalar(rd)) {
            uint32_t op = (mnem == "fmul") ? 0x1e200800u :
                          (mnem == "fdiv") ? 0x1e201800u :
                          (mnem == "fadd") ? 0x1e202800u : 0x1e203800u;
            st.emit(op | (fp_type(rd) << 22) | (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        if (rd.kind == RegKind::Vec) {
            uint32_t sz = (rd.esize == 3) ? 1u : 0u;
            uint32_t base = (mnem == "fadd") ? 0x0e20d400u :
                            (mnem == "fsub") ? 0x0ea0d400u :
                            (mnem == "fmul") ? 0x2e20dc00u : 0x2e20fc00u;
            st.emit(base | (uint32_t(rd.q) << 30) | (sz << 22) | (uint32_t(rm.num) << 16) |
                    (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        err = "bad fp alu reg kind";
        return false;
    }

    if (mnem == "fsqrt") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) { err = "bad fsqrt"; return false; }
        if (is_fp_scalar(rd)) {
            st.emit(0x1e21c000u | (fp_type(rd) << 22) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        if (rd.kind == RegKind::Vec) {
            uint32_t sz = (rd.esize == 3) ? 1u : 0u;
            st.emit(0x2ea1f800u | (uint32_t(rd.q) << 30) | (sz << 22) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        err = "bad fsqrt reg kind";
        return false;
    }

    if (mnem == "fcmp") {
        Reg rn, rm;
        if (nops != 2 || !parse_reg(ops[0], rn) || !is_fp_scalar(rn)) { err = "bad fcmp"; return false; }
        if (ops[1] == "#0.0" || ops[1] == "#0") {
            st.emit(0x1e202008u | (fp_type(rn) << 22) | (uint32_t(rn.num) << 5));
            return true;
        }
        if (!parse_reg(ops[1], rm) || !is_fp_scalar(rm)) { err = "bad fcmp rm"; return false; }
        st.emit(0x1e202000u | (fp_type(rn) << 22) | (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5));
        return true;
    }

    if (mnem == "fcsel") {
        Reg rd, rn, rm;
        int cond = (nops == 4) ? parse_cond(ops[3]) : -1;
        if (cond < 0 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm)) {
            err = "bad fcsel";
            return false;
        }
        st.emit(0x1e200c00u | (fp_type(rd) << 22) | (uint32_t(rm.num) << 16) |
                (static_cast<uint32_t>(cond) << 12) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "fcvt") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) { err = "bad fcvt"; return false; }
        uint32_t ftype = (rn.kind == RegKind::D) ? 1u : (rn.kind == RegKind::H) ? 3u : 0u;
        uint32_t opc = (rd.kind == RegKind::D) ? 1u : (rd.kind == RegKind::H) ? 3u : 0u;
        st.emit(0x1e224000u | (ftype << 22) | (opc << 15) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "scvtf" || mnem == "fcvtzs" || mnem == "fcvtns") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) { err = "bad fp cvt"; return false; }
        if (rd.kind == RegKind::Vec) {
            uint32_t sz = (rd.esize == 3) ? 1u : 0u;
            uint32_t base = (mnem == "scvtf") ? 0x0e21d800u :
                            (mnem == "fcvtzs") ? 0x0ea1b800u : 0x0e21a800u;
            st.emit(base | (uint32_t(rd.q) << 30) | (sz << 22) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        if (mnem == "scvtf") {
            uint32_t sf = is_64(rn) ? 1u : 0u;
            st.emit((sf << 31) | 0x1e220000u | (fp_type(rd) << 22) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        uint32_t sf = is_64(rd) ? 1u : 0u;
        uint32_t base = (mnem == "fcvtzs") ? 0x1e380000u : 0x1e200000u;
        st.emit((sf << 31) | base | (fp_type(rn) << 22) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "frintn" || mnem == "frintp" || mnem == "frintm" || mnem == "frintz") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) { err = "bad frint"; return false; }
        if (is_fp_scalar(rd)) {
            uint32_t rm = (mnem == "frintn") ? 0u : (mnem == "frintp") ? 1u : (mnem == "frintm") ? 2u : 3u;
            st.emit(0x1e244000u | (fp_type(rd) << 22) | (rm << 15) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        if (rd.kind == RegKind::Vec) {
            uint32_t sz = (rd.esize == 3) ? 1u : 0u;
            uint32_t base = (mnem == "frintn") ? 0x0e218800u :
                            (mnem == "frintm") ? 0x0e219800u :
                            (mnem == "frintp") ? 0x0ea18800u : 0x0ea19800u;
            st.emit(base | (uint32_t(rd.q) << 30) | (sz << 22) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        err = "bad frint reg kind";
        return false;
    }

    if (mnem == "faddp") {
        Reg rd, rn;
        if (nops == 2 && parse_reg(ops[0], rd) && parse_reg(ops[1], rn) && is_fp_scalar(rd) && rn.kind == RegKind::Vec) {
            uint32_t sz = (rd.kind == RegKind::D) ? 1u : 0u;
            st.emit(0x7e30d800u | (sz << 22) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        Reg rm;
        if (nops == 3 && parse_reg(ops[0], rd) && parse_reg(ops[1], rn) && parse_reg(ops[2], rm) && rd.kind == RegKind::Vec) {
            uint32_t sz = (rd.esize == 3) ? 1u : 0u;
            st.emit(0x2e20d400u | (uint32_t(rd.q) << 30) | (sz << 22) |
                    (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        err = "bad faddp";
        return false;
    }

    if (mnem == "fcmeq" || mnem == "fcmge" || mnem == "fcmgt") {
        Reg rd, rn, rm;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm)) {
            err = "bad fcmp vec";
            return false;
        }
        uint32_t sz = (rd.esize == 3) ? 1u : 0u;
        uint32_t base = (mnem == "fcmeq") ? 0x0e20e400u :
                        (mnem == "fcmge") ? 0x2e20e400u : 0x2ea0e400u;
        st.emit(base | (uint32_t(rd.q) << 30) | (sz << 22) | (uint32_t(rm.num) << 16) |
                (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "frsqrte" || mnem == "frecpe") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || rd.kind != RegKind::Vec) {
            err = "bad frecpe/frsqrte";
            return false;
        }
        uint32_t sz = (rd.esize == 3) ? 1u : 0u;
        uint32_t base = (mnem == "frsqrte") ? 0x2ea1d800u : 0x0ea1d800u;
        st.emit(base | (uint32_t(rd.q) << 30) | (sz << 22) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }
    if (mnem == "frsqrts" || mnem == "frecps") {
        Reg rd, rn, rm;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm) || rd.kind != RegKind::Vec) {
            err = "bad frecps/frsqrts";
            return false;
        }
        uint32_t sz = (rd.esize == 3) ? 1u : 0u;
        uint32_t base = (mnem == "frsqrts") ? 0x0ea0fc00u : 0x0e20fc00u;
        st.emit(base | (uint32_t(rd.q) << 30) | (sz << 22) | (uint32_t(rm.num) << 16) |
                (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "fcvtl" || mnem == "fcvtn") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) { err = "bad fcvtl/n"; return false; }
        uint32_t base = (mnem == "fcvtl") ? 0x0e617800u : 0x0e616800u;
        st.emit(base | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    // Vector integer / lane / permute / shift
    if (mnem == "movi") {
        Reg rd;
        int64_t imm = 0;
        if (nops != 2 || !parse_reg(ops[0], rd) || rd.kind != RegKind::Vec || !parse_imm(ops[1], imm)) {
            err = "bad movi";
            return false;
        }
        uint32_t u = static_cast<uint32_t>(imm) & 0xffu;
        uint32_t abc = (u >> 5) & 7u;
        uint32_t defgh = u & 0x1fu;
        uint32_t base = 0;
        if (rd.esize == 0)      base = 0x0f00e400u | (uint32_t(rd.q) << 30); // .8b / .16b
        else if (rd.esize == 1) base = 0x0f008400u | (uint32_t(rd.q) << 30); // .4h / .8h
        else if (rd.esize == 2) base = 0x0f000400u | (uint32_t(rd.q) << 30); // .2s / .4s
        else if (rd.esize == 3) {
            // movi Vd.2d, #0 (only 0 or byte-repeated mask; imm==0 -> abc=0, defgh=0)
            if (imm != 0) { err = "movi .2d non-zero imm unsupported"; return false; }
            base = 0x6f00e400u;
        }
        st.emit(base | (abc << 16) | (defgh << 5) | rd.num);
        return true;
    }

    if (mnem == "bsl") {
        Reg rd, rn, rm;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm)) {
            err = "bad bsl";
            return false;
        }
        st.emit(0x2e601c00u | (uint32_t(rd.q) << 30) | (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "ins") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || rd.kind != RegKind::VecElem) {
            err = "bad ins";
            return false;
        }
        uint32_t imm5 = encode_imm5_elem(rd.esize, rd.lane);
        if (rn.kind == RegKind::VecElem) {
            uint32_t imm4 = static_cast<uint32_t>(rn.lane) << rn.esize;
            st.emit(0x6e000400u | (imm5 << 16) | (imm4 << 11) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        if (is_gpr(rn)) {
            st.emit(0x4e001c00u | (imm5 << 16) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        err = "unsupported ins src";
        return false;
    }

    if (mnem == "umov" || mnem == "smov") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || rn.kind != RegKind::VecElem) {
            err = "bad umov/smov";
            return false;
        }
        uint32_t q = is_64(rd) ? 1u : 0u;
        uint32_t imm5 = encode_imm5_elem(rn.esize, rn.lane);
        uint32_t base = (mnem == "umov") ? 0x0e003c00u : 0x0e002c00u;
        st.emit(base | (q << 30) | (imm5 << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "dup") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || rd.kind != RegKind::Vec) {
            err = "bad dup";
            return false;
        }
        if (rn.kind == RegKind::VecElem) {
            uint32_t imm5 = encode_imm5_elem(rn.esize, rn.lane);
            st.emit(0x0e000400u | (uint32_t(rd.q) << 30) | (imm5 << 16) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        if (is_gpr(rn)) {
            uint32_t imm5 = 1u << rd.esize;
            st.emit(0x0e000c00u | (uint32_t(rd.q) << 30) | (imm5 << 16) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        err = "bad dup src";
        return false;
    }

    if (mnem == "cmeq" || mnem == "cmgt" || mnem == "cmlt") {
        Reg rd, rn;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || rd.kind != RegKind::Vec) {
            err = "bad cm*";
            return false;
        }
        if (ops[2] == "#0") {
            uint32_t base = (mnem == "cmgt") ? 0x0e208800u :
                            (mnem == "cmeq") ? 0x0e209800u : 0x0e20a800u;
            st.emit(base | (uint32_t(rd.q) << 30) | (uint32_t(rd.esize) << 22) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        Reg rm;
        if (!parse_reg(ops[2], rm) || rm.kind != RegKind::Vec) { err = "bad cm* rm"; return false; }
        uint32_t base = (mnem == "cmeq") ? 0x2e208c00u : 0x0e203400u; // cmgt
        st.emit(base | (uint32_t(rd.q) << 30) | (uint32_t(rd.esize) << 22) |
                (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "shl" || mnem == "ushr" || mnem == "sshr") {
        Reg rd, rn;
        int64_t sh = 0;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_imm(ops[2], sh)) {
            err = "bad vec shift";
            return false;
        }
        uint32_t ebits = 8u << rd.esize;
        uint32_t imm = (mnem == "shl") ? (ebits + static_cast<uint32_t>(sh))
                                       : (2u * ebits - static_cast<uint32_t>(sh));
        uint32_t base = (mnem == "shl") ? 0x0f005400u : (mnem == "ushr") ? 0x2f000400u : 0x0f000400u;
        st.emit(base | (uint32_t(rd.q) << 30) | (imm << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "ushl" || mnem == "sshl") {
        Reg rd, rn, rm;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm)) {
            err = "bad ushl/sshl";
            return false;
        }
        uint32_t base = (mnem == "ushl") ? 0x2e204400u : 0x0e204400u;
        st.emit(base | (uint32_t(rd.q) << 30) | (uint32_t(rd.esize) << 22) |
                (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "uxtl" || mnem == "sxtl") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) { err = "bad uxtl/sxtl"; return false; }
        uint32_t imm = 8u << rn.esize;
        uint32_t base = (mnem == "uxtl") ? 0x2f00a400u : 0x0f00a400u;
        st.emit(base | (imm << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "zip1" || mnem == "zip2" || mnem == "uzp1" || mnem == "uzp2" || mnem == "trn1" || mnem == "trn2") {
        Reg rd, rn, rm;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm)) {
            err = "bad permute";
            return false;
        }
        uint32_t opcode = (mnem == "uzp1") ? 1u : (mnem == "trn1") ? 2u : (mnem == "zip1") ? 3u :
                          (mnem == "uzp2") ? 5u : (mnem == "trn2") ? 6u : 7u;
        st.emit(0x0e000800u | (uint32_t(rd.q) << 30) | (uint32_t(rd.esize) << 22) |
                (uint32_t(rm.num) << 16) | (opcode << 12) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "ext") {
        Reg rd, rn, rm;
        int64_t imm4 = 0;
        if (nops != 4 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm) || !parse_imm(ops[3], imm4)) {
            err = "bad ext";
            return false;
        }
        st.emit(0x2e000000u | (uint32_t(rd.q) << 30) | (uint32_t(rm.num) << 16) |
                ((static_cast<uint32_t>(imm4) & 0xfu) << 11) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "tbl") {
        Reg rd, rn, rm;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[2], rm)) { err = "bad tbl"; return false; }
        std::string_view list = trim(ops[1]);
        if (list.size() < 3 || list.front() != '{' || list.back() != '}') { err = "bad tbl list"; return false; }
        list = trim(list.substr(1, list.size() - 2));
        if (!parse_reg(list, rn)) { err = "bad tbl vn"; return false; }
        st.emit(0x0e000000u | (uint32_t(rd.q) << 30) | (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "ld1r") {
        Reg rt, rn;
        if (nops != 2) { err = "bad ld1r"; return false; }
        std::string_view list = trim(ops[0]);
        std::string_view mem = trim(ops[1]);
        if (list.size() < 3 || list.front() != '{' || list.back() != '}' ||
            mem.size() < 3 || mem.front() != '[' || mem.back() != ']') {
            err = "bad ld1r operands";
            return false;
        }
        if (!parse_reg(list.substr(1, list.size() - 2), rt) || !parse_reg(mem.substr(1, mem.size() - 2), rn)) {
            err = "bad ld1r regs";
            return false;
        }
        st.emit(0x0d40c000u | (uint32_t(rt.q) << 30) | (uint32_t(rt.esize) << 10) | (uint32_t(rn.num) << 5) | rt.num);
        return true;
    }

    if (mnem == "smax" || mnem == "smin" || mnem == "umax" || mnem == "umin") {
        Reg rd, rn, rm;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm)) {
            err = "bad smax/smin/umax/umin";
            return false;
        }
        uint32_t base = (mnem == "smax") ? 0x0e206400u :
                        (mnem == "smin") ? 0x0e206c00u :
                        (mnem == "umax") ? 0x2e206400u : 0x2e206c00u;
        st.emit(base | (uint32_t(rd.q) << 30) | (uint32_t(rd.esize) << 22) |
                (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "sqadd" || mnem == "uqadd" || mnem == "sqsub" || mnem == "uqsub" || mnem == "uabd" || mnem == "addp") {
        Reg rd, rn, rm;
        if (nops != 3 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || !parse_reg(ops[2], rm)) {
            err = "bad vec binop";
            return false;
        }
        uint32_t base = (mnem == "sqadd") ? 0x0e200c00u :
                        (mnem == "uqadd") ? 0x2e200c00u :
                        (mnem == "sqsub") ? 0x0e202c00u :
                        (mnem == "uqsub") ? 0x2e202c00u :
                        (mnem == "uabd")  ? 0x2e207400u : 0x0e20bc00u; // addp
        st.emit(base | (uint32_t(rd.q) << 30) | (uint32_t(rd.esize) << 22) |
                (uint32_t(rm.num) << 16) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "uaddlp" || mnem == "saddlp") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) { err = "bad addlp"; return false; }
        uint32_t base = (mnem == "uaddlp") ? 0x2e202800u : 0x0e202800u;
        st.emit(base | (uint32_t(rn.q) << 30) | (uint32_t(rn.esize) << 22) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "cnt" || mnem == "abs") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) { err = "bad cnt/abs"; return false; }
        if (mnem == "cnt") {
            st.emit(0x0e205800u | (uint32_t(rd.q) << 30) | (uint32_t(rn.num) << 5) | rd.num);
            return true;
        }
        st.emit(0x0e20b800u | (uint32_t(rd.q) << 30) | (uint32_t(rd.esize) << 22) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "addv") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn) || rn.kind != RegKind::Vec) {
            err = "bad addv";
            return false;
        }
        st.emit(0x0e31b800u | (uint32_t(rn.q) << 30) | (uint32_t(rn.esize) << 22) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    if (mnem == "xtn" || mnem == "xtn2" || mnem == "sqxtn" || mnem == "sqxtn2" ||
        mnem == "sqxtun" || mnem == "sqxtun2" || mnem == "uqxtn" || mnem == "uqxtn2") {
        Reg rd, rn;
        if (nops != 2 || !parse_reg(ops[0], rd) || !parse_reg(ops[1], rn)) { err = "bad xtn"; return false; }
        uint32_t q = (mnem.back() == '2') ? 1u : 0u;
        uint32_t base = 0;
        if (mnem == "xtn" || mnem == "xtn2")           base = 0x0e212800u;
        else if (mnem == "sqxtn" || mnem == "sqxtn2")   base = 0x0e214800u;
        else if (mnem == "sqxtun" || mnem == "sqxtun2") base = 0x2e212800u;
        else                                             base = 0x2e214800u;
        st.emit(base | (q << 30) | (uint32_t(rd.esize) << 22) | (uint32_t(rn.num) << 5) | rd.num);
        return true;
    }

    err = "unsupported ARM64 mnemonic: " + std::string(mnem) + " " + std::string(ops_str);
    return false;
}

} // namespace

bool assemble_arm64_text(std::string_view text, AsmChunk& out, std::string& err, bool elf_compat_mode) {
    AssemblerState st{out, elf_compat_mode, {}, {}, {}};

    size_t pos = 0;
    size_t line_no = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        std::string_view raw = (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? text.size() : nl + 1;
        ++line_no;

        std::string_view s = trim(raw);
        if (s.empty() || s[0] == '#') continue;
        if (s.size() >= 2 && s[0] == '/' && s[1] == '/') continue;

        // Strip trailing // comment
        auto cpos = s.find("//");
        if (cpos != std::string_view::npos) {
            s = trim(s.substr(0, cpos));
            if (s.empty()) continue;
        }

        // Labels
        if (s.back() == ':') {
            std::string_view lbl = trim(s.substr(0, s.size() - 1));
            if (lbl.empty()) continue;
            if (std::isdigit(static_cast<unsigned char>(lbl[0]))) {
                uint64_t n = 0;
                if (!parse_uint(lbl, n)) {
                    err = "line " + std::to_string(line_no) + ": bad numeric label";
                    return false;
                }
                st.num_labels[static_cast<int>(n)].push_back(st.cur_word());
            } else if (lbl[0] == '.') {
                st.local_labels[std::string(lbl)] = st.cur_word();
            } else {
                // Global function/thunk symbol label: flush any pending local labels from previous function!
                if (!st.local_fixups.empty() && !st.resolve_locals(err)) {
                    err = "line " + std::to_string(line_no) + ": " + err;
                    return false;
                }
                st.local_labels.clear();
                st.num_labels.clear();
                out.defs.push_back({std::string(unwrap_sym(lbl)), st.cur_word()});
            }
            continue;
        }

        // Directives
        if (s[0] == '.') {
            auto sp = s.find_first_of(" \t");
            std::string_view dir = (sp == std::string_view::npos) ? s : s.substr(0, sp);
            std::string_view arg = (sp == std::string_view::npos) ? std::string_view{} : trim(s.substr(sp + 1));
            if (dir == ".text" || dir == ".globl" || dir == ".global" || dir == ".type" || dir == ".size") {
                continue;
            }
            if (dir == ".align" || dir == ".p2align") {
                uint64_t p2 = 0;
                if (!parse_uint(arg, p2) || p2 > 12) {
                    err = "line " + std::to_string(line_no) + ": bad .align";
                    return false;
                }
                if (p2 > 2) {
                    // Flush local labels BEFORE padding between functions if any exist
                    if (!st.local_fixups.empty() && !st.resolve_locals(err)) {
                        err = "line " + std::to_string(line_no) + ": " + err;
                        return false;
                    }
                    uint32_t align_words = 1u << (p2 - 2);
                    while ((st.cur_word() & (align_words - 1u)) != 0) {
                        st.emit(kArm64Nop);
                    }
                }
                continue;
            }
            if (dir == ".word") {
                auto minus = arg.find('-');
                if (minus != std::string_view::npos) {
                    std::string_view a = trim(arg.substr(0, minus));
                    std::string_view b = trim(arg.substr(minus + 1));
                    uint32_t wi = st.cur_word();
                    st.emit(0);
                    LocalFixup fx;
                    fx.word_index = wi;
                    fx.kind = LocalFixupKind::WordDiff;
                    fx.target = std::string(a);
                    fx.base = std::string(b);
                    st.local_fixups.push_back(std::move(fx));
                } else {
                    int64_t v = 0;
                    if (!parse_imm(arg, v)) {
                        err = "line " + std::to_string(line_no) + ": bad .word";
                        return false;
                    }
                    st.emit(static_cast<uint32_t>(v));
                }
                continue;
            }
            err = "line " + std::to_string(line_no) + ": unsupported directive " + std::string(dir);
            return false;
        }

        // Instruction
        auto sp = s.find_first_of(" \t");
        std::string_view mnem = (sp == std::string_view::npos) ? s : s.substr(0, sp);
        std::string_view ops_str = (sp == std::string_view::npos) ? std::string_view{} : trim(s.substr(sp + 1));
        if (!encode_instruction(st, mnem, ops_str, err)) {
            err = "line " + std::to_string(line_no) + " (" + std::string(s) + "): " + err;
            return false;
        }
    }

    if (!st.resolve_locals(err)) return false;
    return true;
}

void emit_aot_runtime_bridge(std::vector<uint32_t>& out_words) {
    // 256 bytes = 64 uint32_t words at offset 0 of code image:
    //   [0x000 .. 0x07F]: 9 x uint64_t runtime host pointers (zeroed here, patched by loader_aot.c)
    //   [0x080 .. 0x0CF]: 5 x 16-byte veneers (ldr reg, [pc, #(slot*8 - veneer_off)]; br reg)
    out_words.resize(DS2_AOT_BRIDGE_SIZE / 4u, kArm64Nop);
    for (uint32_t i = 0; i < (DS2_AOT_VENEER_BASE / 4u); ++i) out_words[i] = 0u;

    // Scratch reg per veneer (verified safe against aot_trampoline.S):
    //   slots 0..3 (call_dispatch, tail_dispatch, ret_mismatch, call_host_import): x24
    //   slot  4    (helper_call): x19 (x24/x25 carry arg0/arg1!)
    const uint32_t scratch_reg[5] = {24u, 24u, 24u, 24u, 19u};
    for (uint32_t s = 0; s < 5u; ++s) {
        uint32_t v_byte_off = DS2_AOT_VENEER_BASE + s * DS2_AOT_VENEER_STRIDE;
        uint32_t v_word = v_byte_off / 4u;
        int32_t delta_words = static_cast<int32_t>(s * 8u - v_byte_off) / 4;
        // LDR Xt, label (literal 64-bit): 0x58000000 | ((imm19 & 0x7ffff) << 5) | rt
        out_words[v_word + 0] = 0x58000000u | ((static_cast<uint32_t>(delta_words) & 0x7ffffu) << 5) | scratch_reg[s];
        // BR Xn: 0xd61f0000 | (rn << 5)
        out_words[v_word + 1] = 0xd61f0000u | (scratch_reg[s] << 5);
        out_words[v_word + 2] = kArm64Nop;
        out_words[v_word + 3] = kArm64Nop;
    }
}

bool verify_asm_against_clang_obj(const std::string& shard_s_path,
                                  const std::string& clang_obj_path,
                                  std::string& report,
                                  std::string& err) {
    // 1. Read shard .S
    std::ifstream sfs(shard_s_path, std::ios::binary);
    if (!sfs) { err = "cannot open " + shard_s_path; return false; }
    std::string text((std::istreambuf_iterator<char>(sfs)), {});

    // 2. Assemble with our in-process assembler (elf_compat_mode = true)
    AsmChunk chunk;
    if (!assemble_arm64_text(text, chunk, err, /*elf_compat_mode=*/true)) {
        return false;
    }

    // 3. Read Clang ELF64 .o and extract `.text` section
    std::ifstream ofs(clang_obj_path, std::ios::binary);
    if (!ofs) { err = "cannot open " + clang_obj_path; return false; }
    std::vector<uint8_t> elf((std::istreambuf_iterator<char>(ofs)), {});
    if (elf.size() < 64 || std::memcmp(elf.data(), "\x7f""ELF\x02\x01\x01", 7) != 0) {
        err = "not a 64-bit LE ELF object: " + clang_obj_path;
        return false;
    }

    uint64_t shoff = 0;
    uint16_t shentsize = 0, shnum = 0, shstrndx = 0;
    std::memcpy(&shoff, elf.data() + 40, 8);
    std::memcpy(&shentsize, elf.data() + 58, 2);
    std::memcpy(&shnum, elf.data() + 60, 2);
    std::memcpy(&shstrndx, elf.data() + 62, 2);
    if (shstrndx >= shnum || shoff + uint64_t(shnum) * shentsize > elf.size()) {
        err = "corrupt ELF section headers";
        return false;
    }
    uint64_t str_off = 0, str_sz = 0;
    std::memcpy(&str_off, elf.data() + shoff + uint64_t(shstrndx) * shentsize + 24, 8);
    std::memcpy(&str_sz,  elf.data() + shoff + uint64_t(shstrndx) * shentsize + 32, 8);

    uint64_t text_off = 0, text_sz = 0;
    bool found_text = false;
    for (uint16_t i = 0; i < shnum; ++i) {
        const uint8_t* sh = elf.data() + shoff + uint64_t(i) * shentsize;
        uint32_t name_idx = 0;
        std::memcpy(&name_idx, sh + 0, 4);
        if (name_idx < str_sz && std::strcmp(reinterpret_cast<const char*>(elf.data() + str_off + name_idx), ".text") == 0) {
            std::memcpy(&text_off, sh + 24, 8);
            std::memcpy(&text_sz,  sh + 32, 8);
            found_text = true;
            break;
        }
    }
    if (!found_text || text_off + text_sz > elf.size() || (text_sz & 3u) != 0) {
        err = "cannot find valid .text in " + clang_obj_path;
        return false;
    }

    size_t clang_words = static_cast<size_t>(text_sz / 4u);
    size_t our_words = chunk.words.size();
    size_t min_words = std::min(clang_words, our_words);
    size_t mismatches = 0;
    std::string detail;
    for (size_t i = 0; i < min_words; ++i) {
        uint32_t cw = 0;
        std::memcpy(&cw, elf.data() + text_off + i * 4, 4);
        uint32_t ow = chunk.words[i];
        if (cw != ow) {
            ++mismatches;
            if (mismatches <= 20) {
                char buf[160];
                std::snprintf(buf, sizeof(buf), "  word %zu (off 0x%zx): ours=0x%08x clang=0x%08x\n",
                              i, i * 4, ow, cw);
                detail += buf;
            }
        }
    }

    char summary[256];
    std::snprintf(summary, sizeof(summary), "words: ours=%zu clang=%zu mismatches=%zu defs=%zu fixups=%zu",
                  our_words, clang_words, mismatches, chunk.defs.size(), chunk.fixups.size());
    report = summary;
    if (!detail.empty()) {
        report += "\n" + detail;
    }
    if (our_words != clang_words || mismatches != 0) {
        err = "mismatch against Clang .o: " + report;
        return false;
    }
    return true;
}

} // namespace ds2recomp
