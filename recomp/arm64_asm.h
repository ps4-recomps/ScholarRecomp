#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ds2recomp {

enum class ExtFixupKind : uint8_t {
    Jump26,         // B target
    Call26,         // BL target
    AdrpBridgePage, // ADRP x17, code_base (page 0 of bundle)
    Adrp21,         // ELF-compat ADRP (left 0 for Clang .o comparison)
    AddLo12,        // ELF-compat ADD :lo12: (left 0 for Clang .o comparison)
};

struct ExtFixup {
    uint32_t word_index = 0; // index into output uint32_t code buffer
    ExtFixupKind kind = ExtFixupKind::Call26;
    std::string symbol;      // unwrapped symbol name (without SYM(...))
};

struct SymbolDef {
    std::string name;        // unwrapped symbol name (without SYM(...))
    uint32_t word_index = 0; // word index inside output buffer
};

struct AsmChunk {
    std::vector<uint32_t> words;
    std::vector<SymbolDef> defs;
    std::vector<ExtFixup> fixups;
};

// Fast single-pass in-process AArch64 assembler covering every ARM64 instruction, directive,
// and label form emitted by ds2-recomp (lifter.cpp / lifter_simd.cpp / arm64_emit.cpp).
//
// Thread-safe: each call operates purely on its own local state and output `AsmChunk`.
// When `elf_compat_mode == true`, external ADRP/ADD/B/BL leave immediate fields zeroed so
// output `.text` words match Clang/LLVM's unlinked `.o` output bit-for-bit.
bool assemble_arm64_text(std::string_view text,
                         AsmChunk& out,
                         std::string& err,
                         bool elf_compat_mode = false);

// Emit the 256-byte (64-word) DS2AOT01 runtime bridge (9-pointer slot table + 5 direct veneers)
// at the start of `out_words` (must start at offset 0).
void emit_aot_runtime_bridge(std::vector<uint32_t>& out_words);

// Verify `shard_s_path` assembled via `assemble_arm64_text(..., elf_compat_mode=true)` bit-for-bit
// against the `.text` section of Clang-assembled ELF64 relocatable object `clang_obj_path`.
bool verify_asm_against_clang_obj(const std::string& shard_s_path,
                                  const std::string& clang_obj_path,
                                  std::string& report,
                                  std::string& err);

} // namespace ds2recomp
