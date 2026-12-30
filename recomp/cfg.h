#pragma once

#include "boot_image.h"
#include "eh_frame.h"

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace ds2recomp {

enum class IndirectJumpKind {
    PltImport,       // jmp qword ptr [rip + disp] targeting a reloc kind==1
    PicJumpTable,    // lea base, [rip+tbl]; movsxd/mov idx, [base+reg*4]; add idx, base; jmp idx
    AbsJumpTable,    // jmp qword ptr [base + reg*8] / [rip+tbl + reg*8]
    TailCallOrOther, // jmp reg / jmp [reg+off] (function pointer / vtable tail call)
};

struct PltStub {
    uint64_t va = 0;
    uint64_t got_slot = 0;
    uint64_t import_index = 0;
    int module_index = -1;
};

struct IndirectJumpSite {
    uint64_t insn_va = 0;
    uint64_t func_start = 0;
    int module_index = -1;
    IndirectJumpKind kind = IndirectJumpKind::TailCallOrOther;
    uint64_t table_va = 0;
    uint32_t table_entries = 0;
    std::vector<uint64_t> targets;
    uint64_t import_index = 0;
    std::string detail;
};

struct AnalysisReport {
    uint64_t fde_functions = 0;
    uint64_t discovered_extra_functions = 0;
    uint64_t plt_stubs = 0;
    uint64_t functions_analyzed = 0;
    uint64_t total_blocks = 0;
    uint64_t total_insns = 0;
    uint64_t decode_failures = 0;
    std::vector<std::pair<uint64_t, uint64_t>> decode_fail_samples; // (func_start, va)

    // Feature buckets (reachable code only!)
    uint64_t avx_insns = 0;
    uint64_t avx_256_insns = 0;
    uint64_t sse_insns = 0;
    uint64_t x87_insns = 0;
    uint64_t bmi_insns = 0;
    uint64_t lock_insns = 0;
    uint64_t fs_insns = 0;
    uint64_t gs_insns = 0;
    uint64_t rep_insns = 0;
    uint64_t system_insns = 0;
    uint64_t cmpxchg16b_insns = 0;
    uint64_t indirect_calls = 0;
    uint64_t rip_got_calls = 0;

    // Control flow
    uint64_t direct_branches_intra = 0;
    uint64_t direct_tail_calls = 0;
    uint64_t direct_cross_mid_jumps = 0;
    std::vector<std::pair<uint64_t, uint64_t>> cross_mid_samples;

    uint64_t ind_jmp_plt = 0;
    uint64_t ind_jmp_pic_table = 0;
    uint64_t ind_jmp_abs_table = 0;
    uint64_t ind_jmp_tail_vtable = 0;
    uint64_t ind_jmp_other = 0;
    std::vector<IndirectJumpSite> pic_tables;
    std::vector<IndirectJumpSite> other_ind_jmps;

    std::map<std::string, uint64_t> mnemonic_counts;

    // Code relocs within [.text_start, plt_end)
    uint64_t text_code_relocs_total = 0;
    uint64_t text_code_relocs_resolved = 0;
    uint64_t text_code_relocs_mid_func = 0;

    std::unordered_map<uint64_t, PltStub> plt_map;
    std::vector<FunctionInfo> all_functions; // FDEs + transitively discovered extra functions
};

void run_static_analysis(const BootImage& img, const EhFrameDiscovery& eh, AnalysisReport& out);

} // namespace ds2recomp
