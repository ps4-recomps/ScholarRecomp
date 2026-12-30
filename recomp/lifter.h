#pragma once

#include "arm64_emit.h"
#include "boot_image.h"
#include "cfg.h"
#include "eh_frame.h"

#include <Zydis/Zydis.h>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ds2recomp {

struct LiftStats {
    uint64_t functions_lifted = 0;
    uint64_t blocks_lifted = 0;
    uint64_t insns_lifted = 0;
    uint64_t insns_unhandled = 0;
    uint64_t pic_tables_lifted = 0;
    std::map<std::string, uint64_t> unhandled_mnemonics;
};

struct LiftOptions {
    bool emit_comments = false;
    bool apple_macho_prefix = false; // prepend '_' to global symbols for macOS/iOS if desired; default uses SYM() macro
    std::string module_filter = "all"; // "libc", "fios", "eboot", "all"
    uint64_t single_func_va = 0;       // if non-zero, lift only this function
    uint32_t shard_count = 16;         // number of .s shards for full-image lift
};

// Shared per-function lifting state passed to core + SIMD + x87 lowering helpers
struct FuncLiftState {
    Arm64Emitter& em;
    const BootImage* img = nullptr; // nullptr for raw-bytes lift
    uint64_t fn_start = 0;
    uint64_t fn_end = 0;
    bool is_leaf = false;
    bool uses_ymm256 = false;
    CfMode cf_mode = CfMode::SubBorrow;
    bool flags_live = true;
    bool cf_live = true;
    bool pf_live = true;
    uint32_t local_label_seq = 0;
    LiftStats* stats = nullptr;

    // Known PLT stubs and direct function symbols (for resolving calls/tail-calls statically)
    const std::unordered_map<uint64_t, PltStub>* plt_map = nullptr;
    const std::unordered_set<uint64_t>* known_funcs = nullptr;
    const std::unordered_map<uint64_t, uint64_t>* native_import_target = nullptr; // import_idx -> guest_va (bundled PRX)

    std::string next_local_label(const char* tag);
    std::string bb_label(uint64_t va) const;
    std::string func_symbol(uint64_t va) const;

    // Emit call to C helper `void helper(GuestContext*, uint64_t arg0, uint64_t arg1)` via ds2_helper_call
    void emit_helper_call(const char* helper_sym);

    // Emit PIC-safe load of a guest VA (image_base + offset) into dst_x
    void emit_guest_va(const char* dst_x, uint64_t guest_offset);
};

// Implemented in lifter_simd.cpp: handles SSE, AVX1 (128b & 256b), and x87 FPU instructions.
// Returns true if handled.
bool lift_simd_or_x87_insn(FuncLiftState& st,
                           const ZydisDecodedInstruction& insn,
                           const ZydisDecodedOperand* ops,
                           uint64_t va);

// Lift a single function [fn_start, fn_end) inside a flat image buffer (supports RIP-rel .rodata & PIC jump tables).
bool lift_raw_function(const uint8_t* image,
                       size_t image_size,
                       uint64_t fn_start,
                       uint64_t fn_end,
                       const std::string& symbol_name,
                       Arm64Emitter& em,
                       LiftStats& stats,
                       bool emit_comments = true);

// Lift selected modules/functions from a loaded DCPBOOT1 BootImage into `out_dir` as sharded .s files
// plus a generated `ds2_dispatch_table.S` + `ds2_import_thunks.S`.
bool lift_boot_image(const BootImage& img,
                     const EhFrameDiscovery& eh,
                     const AnalysisReport& analysis,
                     const std::string& out_dir,
                     const LiftOptions& opts,
                     LiftStats& stats,
                     std::string& err);

// Lift and assemble ALL functions + import thunks directly in-process into a standalone
// DS2AOT01 binary code bundle (`out_bundle_path`), using `threads` worker threads (0 = auto).
// Optional `progress_cb(done, total)` is invoked periodically from the main thread / workers.
using LiftProgressFn = std::function<void(uint32_t done, uint32_t total)>;
bool lift_boot_image_to_bundle(const BootImage& img,
                               const EhFrameDiscovery& eh,
                               const AnalysisReport& analysis,
                               const std::string& out_bundle_path,
                               uint32_t threads,
                               LiftStats& stats,
                               std::string& err,
                               const LiftProgressFn& progress_cb = {});

} // namespace ds2recomp
