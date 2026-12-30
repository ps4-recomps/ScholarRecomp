#include "cfg.h"

#include <Zydis/Zydis.h>
#include <algorithm>
#include <cstdio>
#include <deque>
#include <map>
#include <unordered_set>

namespace ds2recomp {

namespace {

struct DecodedInsn {
    uint64_t va = 0;
    uint8_t len = 0;
    ZydisDecodedInstruction insn;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
};

ZydisRegister canonical_gpr64(ZydisRegister r) {
    if (r >= ZYDIS_REGISTER_RAX && r <= ZYDIS_REGISTER_R15) return r;
    if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_R15D) {
        return static_cast<ZydisRegister>(ZYDIS_REGISTER_RAX + (r - ZYDIS_REGISTER_EAX));
    }
    return ZYDIS_REGISTER_NONE;
}

struct ModuleTextRange {
    uint64_t seg_start = 0;
    uint64_t text_start = 0;
    uint64_t text_end = 0; // end of FDEs + PLT stubs (before .rodata / .eh_frame)
    int module_index = -1;
};

// Match Clang/LLVM PIC 32-bit offset jump table ending at `block` (`jmp reg`).
// Also recovers exact switch table size from preceding `cmp idx, N; ja/jae` (either in the same block
// or in the immediate predecessor block recorded in `pred_cmp_bounds`).
struct CmpBound {
    ZydisRegister reg = ZYDIS_REGISTER_NONE;
    uint32_t count = 0; // valid indices are [0, count)
};

bool match_pic_jump_table(const BootImage& img,
                          uint64_t fn_start,
                          uint64_t fn_end,
                          const std::vector<DecodedInsn>& block,
                          const std::unordered_map<ZydisRegister, std::vector<std::pair<uint64_t, uint64_t>>>& fn_rip_leas,
                          const std::unordered_map<uint64_t, CmpBound>& pred_cmp_bounds,
                          uint64_t& out_table_va,
                          std::vector<uint64_t>& out_targets) {
    if (block.empty()) return false;
    const auto& jmp = block.back();
    if (jmp.ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER) return false;
    ZydisRegister target_reg = canonical_gpr64(jmp.ops[0].reg.value);
    if (target_reg == ZYDIS_REGISTER_NONE) return false;

    size_t idx = block.size() - 1;
    size_t add_pos = idx;

    // 1. Find `add target_reg, X` or `lea target_reg, [A + B]`
    for (size_t k = idx; k-- > 0;) {
        const auto& d = block[k];
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_ADD &&
            d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            d.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            canonical_gpr64(d.ops[0].reg.value) == target_reg) {
            add_pos = k;
            break;
        }
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_LEA &&
            d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            d.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
            canonical_gpr64(d.ops[0].reg.value) == target_reg &&
            d.ops[1].mem.base != ZYDIS_REGISTER_NONE &&
            d.ops[1].mem.index != ZYDIS_REGISTER_NONE &&
            d.ops[1].mem.scale <= 1) {
            add_pos = k;
            break;
        }
        if (d.insn.meta.category == ZYDIS_CATEGORY_CALL) break;
    }
    if (add_pos == idx) return false;

    ZydisRegister cand_a = ZYDIS_REGISTER_NONE, cand_b = ZYDIS_REGISTER_NONE;
    if (block[add_pos].insn.mnemonic == ZYDIS_MNEMONIC_ADD) {
        cand_a = canonical_gpr64(block[add_pos].ops[0].reg.value);
        cand_b = canonical_gpr64(block[add_pos].ops[1].reg.value);
    } else {
        cand_a = canonical_gpr64(block[add_pos].ops[1].mem.base);
        cand_b = canonical_gpr64(block[add_pos].ops[1].mem.index);
    }

    // 2. Find `movsxd R, dword ptr [B + idx*4]`
    ZydisRegister base_reg = ZYDIS_REGISTER_NONE;
    ZydisRegister index_reg = ZYDIS_REGISTER_NONE;
    int64_t load_disp = 0;
    size_t load_pos = idx;
    for (size_t k = add_pos; k-- > 0;) {
        const auto& d = block[k];
        if ((d.insn.mnemonic == ZYDIS_MNEMONIC_MOVSXD || d.insn.mnemonic == ZYDIS_MNEMONIC_MOV) &&
            d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            d.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
            d.ops[1].size == 32 &&
            (d.ops[1].mem.scale == 4 || d.ops[1].mem.scale == 1)) {
            ZydisRegister dst = canonical_gpr64(d.ops[0].reg.value);
            ZydisRegister mb = canonical_gpr64(d.ops[1].mem.base);
            if ((dst == cand_a && mb == cand_b) || (dst == cand_b && mb == cand_a)) {
                base_reg = mb;
                index_reg = canonical_gpr64(d.ops[1].mem.index);
                load_disp = d.ops[1].mem.disp.has_displacement ? d.ops[1].mem.disp.value : 0;
                load_pos = k;
                break;
            }
        }
    }
    if (load_pos == idx || base_reg == ZYDIS_REGISTER_NONE) return false;

    // 3. Find `lea base_reg, [rip + disp]` in this block (tracking register-to-register `mov`) or function-wide RIP-LEA map
    uint64_t base_va = 0;
    ZydisRegister tracked_base = base_reg;
    for (size_t k = load_pos; k-- > 0;) {
        const auto& d = block[k];
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV &&
            d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            d.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            canonical_gpr64(d.ops[0].reg.value) == tracked_base) {
            tracked_base = canonical_gpr64(d.ops[1].reg.value);
            continue;
        }
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_LEA &&
            d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            canonical_gpr64(d.ops[0].reg.value) == tracked_base &&
            d.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
            d.ops[1].mem.base == ZYDIS_REGISTER_RIP) {
            ZyanU64 abs = 0;
            if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &d.ops[1], d.va, &abs))) {
                base_va = abs;
                break;
            }
        }
    }
    std::vector<uint64_t> cand_bases;
    if (base_va) {
        cand_bases.push_back(base_va);
    } else {
        auto it = fn_rip_leas.find(tracked_base);
        if (it != fn_rip_leas.end()) {
            uint64_t load_va = block[load_pos].va;
            auto sorted = it->second;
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
    if (cand_bases.empty()) return false;

    // 3b. Determine exact bound if predecessor block ended with `cmp idx, N; ja/jae`
    //     Trace index_reg back through simple `mov/movzx` in current block first.
    ZydisRegister tracked_idx = index_reg;
    for (size_t k = load_pos; k-- > 0;) {
        const auto& d = block[k];
        if ((d.insn.mnemonic == ZYDIS_MNEMONIC_MOV || d.insn.mnemonic == ZYDIS_MNEMONIC_MOVZX ||
             d.insn.mnemonic == ZYDIS_MNEMONIC_MOVSXD) &&
            d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            d.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            canonical_gpr64(d.ops[0].reg.value) == tracked_idx) {
            tracked_idx = canonical_gpr64(d.ops[1].reg.value);
        }
    }

    uint32_t max_entries = 4096;
    auto bnd_it = pred_cmp_bounds.find(block.front().va);
    if (bnd_it != pred_cmp_bounds.end() && bnd_it->second.count >= 2 && bnd_it->second.count <= 4096) {
        max_entries = bnd_it->second.count;
    }

    // 4. Try each candidate base_va and read 32-bit signed offsets starting at table_va.
    for (uint64_t cand_base : cand_bases) {
        uint64_t table_va = static_cast<uint64_t>(static_cast<int64_t>(cand_base) + load_disp);
        out_targets.clear();
        for (uint32_t i = 0; i < max_entries; ++i) {
            uint64_t entry_va = table_va + uint64_t(i) * 4;
            if (table_va >= fn_start && table_va < fn_end && entry_va + 4 > fn_end) break;
            int32_t rel = 0;
            if (!img.read_i32(entry_va, rel)) break;
            uint64_t tgt = static_cast<uint64_t>(static_cast<int64_t>(cand_base) + rel);
            if (tgt < fn_start || tgt >= fn_end) break;
            if (table_va >= fn_start && table_va < fn_end && tgt >= table_va) break;
            out_targets.push_back(tgt);
        }
        if (out_targets.size() >= 2) {
            out_table_va = table_va;
            return true;
        }
    }
    out_targets.clear();
    return false;
}

} // namespace

void run_static_analysis(const BootImage& img, const EhFrameDiscovery& eh, AnalysisReport& out) {
    out = {};
    out.fde_functions = eh.functions.size();

    ZydisDecoder decoder;
    ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);

    ZydisFormatter formatter;
    ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);

    // 1. Discover PLT stubs across every executable segment (in [seg_start, hdr_va))
    //    PLT stub pattern: `ff 25 <rel32>` (`jmp qword ptr [rip + disp]`) whose slot has a reloc kind==1
    std::vector<ModuleTextRange> mod_ranges;
    for (const auto& reg : eh.regions) {
        uint64_t first_fde = reg.seg_end;
        uint64_t last_fde_end = reg.seg_start;
        for (const auto& fn : eh.functions) {
            if (fn.start >= reg.seg_start && fn.start < reg.seg_end) {
                if (fn.start < first_fde) first_fde = fn.start;
                if (fn.end > last_fde_end) last_fde_end = fn.end;
            }
        }
        uint64_t max_plt_end = last_fde_end;
        // Scan for `ff 25` stubs in [seg_start, hdr_va)
        const uint8_t* raw = img.data.data();
        for (uint64_t va = reg.seg_start; va + 6 <= reg.hdr_va; ++va) {
            if (raw[va] == 0xFF && raw[va + 1] == 0x25) {
                int32_t disp = 0;
                std::memcpy(&disp, raw + va + 2, 4);
                uint64_t slot = static_cast<uint64_t>(static_cast<int64_t>(va + 6) + disp);
                const Reloc* r = img.find_reloc(slot);
                if (r && r->kind == 1) {
                    PltStub stub;
                    stub.va = va;
                    stub.got_slot = slot;
                    stub.import_index = r->value;
                    stub.module_index = reg.module_index;
                    out.plt_map[va] = stub;
                    if (va + 16 > max_plt_end) max_plt_end = va + 16;
                    va += 5; // skip rest of this jmp
                }
            }
        }
        ModuleTextRange mtr;
        mtr.seg_start = reg.seg_start;
        mtr.text_start = std::min(first_fde, reg.seg_start);
        mtr.text_end = max_plt_end;
        mtr.module_index = reg.module_index;
        mod_ranges.push_back(mtr);
    }
    out.plt_stubs = out.plt_map.size();

    auto find_text_range = [&](uint64_t va) -> const ModuleTextRange* {
        for (const auto& r : mod_ranges) {
            if (va >= r.text_start && va < r.text_end) return &r;
        }
        return nullptr;
    };

    // 2. Build map of all known functions: start -> FunctionInfo
    std::map<uint64_t, FunctionInfo> func_map;
    for (const auto& fn : eh.functions) {
        func_map[fn.start] = fn;
    }

    auto inside_existing_func = [&](uint64_t va) -> FunctionInfo* {
        auto it = func_map.upper_bound(va);
        if (it == func_map.begin()) return nullptr;
        --it;
        if (va >= it->second.start && va < it->second.end) return &it->second;
        return nullptr;
    };

    std::deque<uint64_t> func_worklist;
    std::unordered_set<uint64_t> queued_funcs;
    for (const auto& [start, _] : func_map) {
        func_worklist.push_back(start);
        queued_funcs.insert(start);
    }

    auto add_discovered_func = [&](uint64_t va) {
        if (out.plt_map.count(va) || queued_funcs.count(va)) return;
        const ModuleTextRange* tr = find_text_range(va);
        if (!tr) return;
        // If inside a real FDE (not at its start), don't split it here.
        // If inside a previously discovered non-FDE function's synthetic [start, next_fde) span,
        // shrink that synthetic span to `va` so consecutive FDE-less functions are all discovered!
        if (FunctionInfo* existing = inside_existing_func(va)) {
            if (existing->start == va) return;
            if (existing->from_fde) return;
            existing->end = va;
        }
        // Determine upper bound = start of next function or text_end
        uint64_t upper = tr->text_end;
        auto it = func_map.upper_bound(va);
        if (it != func_map.end() && it->first < upper) upper = it->first;
        if (upper <= va) return;

        FunctionInfo fn;
        fn.start = va;
        fn.end = upper;
        fn.module_index = tr->module_index;
        fn.from_fde = false;
        func_map[va] = fn;
        func_worklist.push_back(va);
        queued_funcs.insert(va);
        ++out.discovered_extra_functions;
    };

    // Seed entry, module inits, native function bindings, and .text relocations
    add_discovered_func(img.entry);
    for (const auto& m : img.modules) add_discovered_func(m.init);
    for (const auto& b : img.bindings) {
        if (b.kind == 1) add_discovered_func(b.address);
    }
    for (const auto& r : img.relocs) {
        if (r.kind == 0 && find_text_range(r.value)) {
            ++out.text_code_relocs_total;
            if (func_map.count(r.value) || out.plt_map.count(r.value)) {
                ++out.text_code_relocs_resolved;
            } else {
                FunctionInfo* ex = inside_existing_func(r.value);
                if (ex && ex->from_fde) {
                    ++out.text_code_relocs_mid_func;
                } else {
                    add_discovered_func(r.value);
                    ++out.text_code_relocs_resolved;
                }
            }
        }
    }

    // Identify well-known noreturn PLT stubs (e.g. __stack_chk_fail, abort, _Unwind_Resume, __cxa_throw)
    // Wait: we don't even have to guess NIDs! Inline jump tables start right after `ret`/`jmp` or right after
    // `call __stack_chk_fail` followed by alignment NOP/0xCC or jump-table target bytes. Even better:
    // if a basic block falls through from a `call` into a known jump-table byte range, we stop immediately!
    // And we can resolve known noreturn PLT stubs by detecting `call plt; <non-code>` or checking if the call
    // target is a PLT stub whose NID is __stack_chk_fail (`70a0...`) — wait, let's check both!
    // Specifically, in PS4 Clang, `__stack_chk_fail` is called at the very end of a function right before inline jump tables.
    // Let's detect inline jump tables FIRST (via indirect jmp in earlier blocks of the same function) and mark their
    // byte spans `[table_va, table_va + entries * 4)` as data!

    // Identify standard C/C++ noreturn PLT stubs so CFG BFS does not fall through into inline jump tables / padding.
    static const char* const kNoreturnNids[] = {
        "Ou3iL1abvng#libkernel", // __stack_chk_fail
        "L1SBTkC+Cvw#libc",      // abort
        "6Z83sYWFlA8#libkernel", // _exit
        "uMei1W9uyNo#libc",      // exit
        "vkuuLfhnSZI#libc",      // __cxa_throw
        "ZL9FV4mJXxo#libc",      // __cxa_rethrow
        "f1zwJ3jAI2k#libc",      // _Unwind_Resume
        "zr094EQ39Ww#libc",      // __cxa_pure_virtual
        "qYhnoevd9bI#libc",      // std::terminate
    };
    std::unordered_set<uint64_t> noreturn_targets;
    for (const auto& [plt_va, stub] : out.plt_map) {
        if (stub.import_index < img.import_names.size()) {
            const std::string& nm = img.import_names[static_cast<size_t>(stub.import_index)];
            for (const char* nr : kNoreturnNids) {
                if (nm == nr) {
                    noreturn_targets.insert(plt_va);
                    break;
                }
            }
        }
    }
    for (const auto& b : img.bindings) {
        if (b.kind == 1 && b.import_index < img.import_names.size()) {
            const std::string& nm = img.import_names[static_cast<size_t>(b.import_index)];
            for (const char* nr : kNoreturnNids) {
                if (nm == nr) {
                    noreturn_targets.insert(b.address);
                    break;
                }
            }
        }
    }

    // 3. CFG-guided BFS over all functions (including newly discovered functions from direct calls/tail calls)
    std::unordered_set<uint64_t> visited_insns;
    std::deque<uint64_t> bb_queue;
    std::unordered_set<uint64_t> bb_queued;
    std::vector<std::pair<uint64_t, uint64_t>> data_ranges; // inline jump tables within current function

    auto in_data_range = [&](uint64_t va) -> bool {
        for (const auto& [ds, de] : data_ranges) {
            if (va >= ds && va < de) return true;
        }
        return false;
    };

    // Pass 1: identify noreturn PLT stubs? Better: process blocks in BFS order, defer fallthrough after `call`
    // until all non-call-fallthrough blocks in the function have been explored? Wait — normal calls ALWAYS fall
    // through! Only noreturn calls at the end of a function (like `__stack_chk_fail`) precede inline jump tables.
    // If we process jump-table blocks BEFORE deferred post-call blocks ONLY when the call is to a PLT stub?
    // Even simpler: in `boot.bin`, `__stack_chk_fail` is literally `imp[...]` = `vNe1w4diLCs#libkernel` or `z+P+xCnWLBk#libc`?
    // Actually we can just check: if `call` is followed by bytes inside a recovered jump table, don't decode it!
    // Let's use a 2-level priority queue per function: normal blocks first, and if a block hits a `call` to a PLT
    // whose next byte is NOT preceded by normal code — wait: normal PLT calls (malloc, memcpy, etc.) return!
    // So just deferring `call` fallthroughs to the back of the queue ensures that if ANY earlier block in the
    // function has the `jmp reg` switch jump table, we discover `data_ranges` BEFORE we ever inspect the
    // fallthrough of `__stack_chk_fail`! Genius!

    while (!func_worklist.empty()) {
        uint64_t fn_start = func_worklist.front();
        func_worklist.pop_front();
        auto fn_it = func_map.find(fn_start);
        if (fn_it == func_map.end()) continue;
        const FunctionInfo fn = fn_it->second;
        ++out.functions_analyzed;

        visited_insns.clear();
        bb_queue.clear();
        bb_queued.clear();
        data_ranges.clear();
        std::deque<uint64_t> call_fallthrough_queue;
        std::unordered_map<ZydisRegister, std::vector<std::pair<uint64_t, uint64_t>>> fn_rip_leas;
        std::unordered_map<uint64_t, CmpBound> pred_cmp_bounds;

        auto enqueue_bb = [&](uint64_t va, bool is_call_ft = false) {
            if (va < fn.start || va >= fn.end) return;
            if (bb_queued.count(va) || visited_insns.count(va)) return;
            bb_queued.insert(va);
            if (is_call_ft) call_fallthrough_queue.push_back(va);
            else bb_queue.push_back(va);
        };

        enqueue_bb(fn.start);
        for (uint64_t lp : fn.landing_pads) enqueue_bb(lp);

        std::vector<DecodedInsn> block;
        block.reserve(64);

        while (!bb_queue.empty() || !call_fallthrough_queue.empty()) {
            uint64_t bb_start = 0;
            bool from_call_ft = false;
            if (!bb_queue.empty()) {
                bb_start = bb_queue.front();
                bb_queue.pop_front();
            } else {
                bb_start = call_fallthrough_queue.front();
                call_fallthrough_queue.pop_front();
                from_call_ft = true;
            }

            if (visited_insns.count(bb_start) || in_data_range(bb_start)) continue;
            // Skip alignment padding right after a noreturn call if it leads straight into a jump table
            if (from_call_ft) {
                uint64_t probe = bb_start;
                while (probe < fn.end && (img.data[probe] == 0x90 || img.data[probe] == 0xCC || img.data[probe] == 0x00)) {
                    ++probe;
                }
                if (probe >= fn.end || in_data_range(probe)) continue;
            }

            ++out.total_blocks;
            block.clear();
            uint64_t at = bb_start;

            while (at < fn.end && !visited_insns.count(at) && !in_data_range(at)) {
                DecodedInsn d;
                d.va = at;
                if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, img.data.data() + at, fn.end - at, &d.insn, d.ops))) {
                    ++out.decode_failures;
                    if (out.decode_fail_samples.size() < 20) {
                        out.decode_fail_samples.emplace_back(fn.start, at);
                    }
                    break;
                }
                d.len = d.insn.length;
                visited_insns.insert(at);
                ++out.total_insns;

                const char* mname = ZydisMnemonicGetString(d.insn.mnemonic);
                out.mnemonic_counts[mname ? mname : "?"]++;

                // Track function-level RIP-relative LEAs for hoisted jump-table bases & PIC function pointers
                if (d.insn.mnemonic == ZYDIS_MNEMONIC_LEA &&
                    d.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                    d.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                    d.ops[1].mem.base == ZYDIS_REGISTER_RIP) {
                    ZyanU64 abs = 0;
                    if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &d.ops[1], d.va, &abs))) {
                        ZydisRegister r64 = canonical_gpr64(d.ops[0].reg.value);
                        if (r64 != ZYDIS_REGISTER_NONE) fn_rip_leas[r64].emplace_back(d.va, abs);
                        if ((abs & 0xFULL) == 0 && (abs < fn.start || abs >= fn.end) && find_text_range(abs)) {
                            FunctionInfo* ex = inside_existing_func(abs);
                            if (!ex || !ex->from_fde) add_discovered_func(abs);
                        }
                    }
                }

                // Feature stats
                const auto iset = d.insn.meta.isa_set;
                const auto cat = d.insn.meta.category;
                if (iset == ZYDIS_ISA_SET_AVX || iset == ZYDIS_ISA_SET_AVX2 || iset == ZYDIS_ISA_SET_F16C || iset == ZYDIS_ISA_SET_FMA) {
                    ++out.avx_insns;
                    if (d.insn.avx.vector_length == 256) ++out.avx_256_insns;
                } else if (iset == ZYDIS_ISA_SET_SSE || iset == ZYDIS_ISA_SET_SSE2 || iset == ZYDIS_ISA_SET_SSE3 ||
                           iset == ZYDIS_ISA_SET_SSSE3 || iset == ZYDIS_ISA_SET_SSE4 || iset == ZYDIS_ISA_SET_AES ||
                           iset == ZYDIS_ISA_SET_PCLMULQDQ) {
                    ++out.sse_insns;
                } else if (cat == ZYDIS_CATEGORY_X87_ALU || iset == ZYDIS_ISA_SET_X87) {
                    ++out.x87_insns;
                } else if (iset == ZYDIS_ISA_SET_BMI1 || iset == ZYDIS_ISA_SET_BMI2 ||
                           iset == ZYDIS_ISA_SET_LZCNT || iset == ZYDIS_ISA_SET_POPCNT || iset == ZYDIS_ISA_SET_MOVBE) {
                    ++out.bmi_insns;
                }
                if (d.insn.attributes & ZYDIS_ATTRIB_HAS_LOCK) ++out.lock_insns;
                if (d.insn.attributes & ZYDIS_ATTRIB_HAS_SEGMENT_FS) ++out.fs_insns;
                if (d.insn.attributes & ZYDIS_ATTRIB_HAS_SEGMENT_GS) ++out.gs_insns;
                if (d.insn.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE)) {
                    ++out.rep_insns;
                }
                if (cat == ZYDIS_CATEGORY_SYSTEM || cat == ZYDIS_CATEGORY_SYSCALL || cat == ZYDIS_CATEGORY_INTERRUPT) {
                    ++out.system_insns;
                }
                if (d.insn.mnemonic == ZYDIS_MNEMONIC_CMPXCHG16B) ++out.cmpxchg16b_insns;

                block.push_back(d);
                uint64_t next_va = at + d.len;

                // Control-flow terminators
                if (cat == ZYDIS_CATEGORY_RET || d.insn.mnemonic == ZYDIS_MNEMONIC_UD2 ||
                    d.insn.mnemonic == ZYDIS_MNEMONIC_UD0 || d.insn.mnemonic == ZYDIS_MNEMONIC_HLT ||
                    d.insn.mnemonic == ZYDIS_MNEMONIC_INT3) {
                    break;
                }

                if (cat == ZYDIS_CATEGORY_CALL) {
                    bool is_noreturn = false;
                    if (d.ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                        ZyanU64 tgt = 0;
                        if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &d.ops[0], d.va, &tgt))) {
                            add_discovered_func(tgt);
                            if (noreturn_targets.count(tgt)) is_noreturn = true;
                        }
                    } else {
                        ++out.indirect_calls;
                        if (d.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY && d.ops[0].mem.base == ZYDIS_REGISTER_RIP) {
                            ++out.rip_got_calls;
                        }
                    }
                    // Defer fallthrough so any switch jump tables in earlier blocks register data_ranges first
                    if (!is_noreturn) {
                        enqueue_bb(next_va, true);
                    }
                    break;
                }

                if (cat == ZYDIS_CATEGORY_COND_BR) {
                    ZyanU64 tgt = 0;
                    if (d.ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                        ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &d.ops[0], d.va, &tgt))) {
                        // Record `cmp reg, imm; ja/jae/jbe/jb` switch bounds for the fallthrough or taken block
                        if (block.size() >= 2) {
                            const auto& cmp = block[block.size() - 2];
                            if (cmp.insn.mnemonic == ZYDIS_MNEMONIC_CMP &&
                                cmp.ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                                uint64_t imm = cmp.ops[1].imm.value.u;
                                ZydisRegister creg = (cmp.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER)
                                                         ? canonical_gpr64(cmp.ops[0].reg.value)
                                                         : ZYDIS_REGISTER_NONE;
                                if (imm < 4096) {
                                    if (d.insn.mnemonic == ZYDIS_MNEMONIC_JNBE) { // ja -> fallthrough has [0..imm]
                                        pred_cmp_bounds[next_va] = {creg, static_cast<uint32_t>(imm + 1)};
                                    } else if (d.insn.mnemonic == ZYDIS_MNEMONIC_JNB) { // jae -> fallthrough has [0..imm-1]
                                        pred_cmp_bounds[next_va] = {creg, static_cast<uint32_t>(imm)};
                                    } else if (d.insn.mnemonic == ZYDIS_MNEMONIC_JBE) { // jbe -> taken has [0..imm]
                                        pred_cmp_bounds[tgt] = {creg, static_cast<uint32_t>(imm + 1)};
                                    } else if (d.insn.mnemonic == ZYDIS_MNEMONIC_JB) { // jb -> taken has [0..imm-1]
                                        pred_cmp_bounds[tgt] = {creg, static_cast<uint32_t>(imm)};
                                    }
                                }
                            }
                        }

                        if (tgt >= fn.start && tgt < fn.end && !out.plt_map.count(tgt)) {
                            ++out.direct_branches_intra;
                            enqueue_bb(tgt);
                        } else if (func_map.count(tgt) || out.plt_map.count(tgt)) {
                            ++out.direct_tail_calls;
                        } else {
                            ++out.direct_cross_mid_jumps;
                            if (out.cross_mid_samples.size() < 15) out.cross_mid_samples.emplace_back(d.va, tgt);
                        }
                    }
                    enqueue_bb(next_va);
                    break;
                }

                if (cat == ZYDIS_CATEGORY_UNCOND_BR) {
                    const auto& op0 = d.ops[0];
                    if (op0.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                        ZyanU64 tgt = 0;
                        if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &op0, d.va, &tgt))) {
                            if (tgt >= fn.start && tgt < fn.end && !out.plt_map.count(tgt) &&
                                !(tgt != fn.start && func_map.count(tgt))) {
                                ++out.direct_branches_intra;
                                enqueue_bb(tgt);
                            } else if (func_map.count(tgt) || out.plt_map.count(tgt)) {
                                ++out.direct_tail_calls;
                            } else if (find_text_range(tgt)) {
                                FunctionInfo* ex = inside_existing_func(tgt);
                                if (!ex || !ex->from_fde) {
                                    add_discovered_func(tgt);
                                    ++out.direct_tail_calls;
                                } else {
                                    ++out.direct_cross_mid_jumps;
                                    if (out.cross_mid_samples.size() < 15) out.cross_mid_samples.emplace_back(d.va, tgt);
                                }
                            } else {
                                ++out.direct_cross_mid_jumps;
                                if (out.cross_mid_samples.size() < 15) out.cross_mid_samples.emplace_back(d.va, tgt);
                            }
                        }
                        break;
                    }

                    // Indirect jump
                    if (op0.type == ZYDIS_OPERAND_TYPE_MEMORY && op0.mem.base == ZYDIS_REGISTER_RIP) {
                        ZyanU64 slot = 0;
                        if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &op0, d.va, &slot))) {
                            const Reloc* r = img.find_reloc(slot);
                            if (r && r->kind == 1) {
                                ++out.ind_jmp_plt;
                                break;
                            }
                        }
                    }

                    uint64_t tbl_va = 0;
                    std::vector<uint64_t> targets;
                    if (match_pic_jump_table(img, fn.start, fn.end, block, fn_rip_leas, pred_cmp_bounds, tbl_va, targets)) {
                        ++out.ind_jmp_pic_table;
                        data_ranges.emplace_back(tbl_va, tbl_va + uint64_t(targets.size()) * 4);
                        for (uint64_t t : targets) enqueue_bb(t);
                        IndirectJumpSite site;
                        site.insn_va = d.va;
                        site.func_start = fn.start;
                        site.module_index = fn.module_index;
                        site.kind = IndirectJumpKind::PicJumpTable;
                        site.table_va = tbl_va;
                        site.table_entries = static_cast<uint32_t>(targets.size());
                        out.pic_tables.push_back(std::move(site));
                        break;
                    }

                    if (op0.type == ZYDIS_OPERAND_TYPE_MEMORY && op0.mem.scale == 8 && op0.mem.index != ZYDIS_REGISTER_NONE) {
                        ++out.ind_jmp_abs_table;
                        break;
                    }

                    // Indirect tail call through function pointer or vtable: `jmp [reg + off]` or `jmp reg`
                    if (op0.type == ZYDIS_OPERAND_TYPE_MEMORY && op0.mem.base != ZYDIS_REGISTER_NONE && op0.mem.scale <= 1) {
                        ++out.ind_jmp_tail_vtable;
                        break;
                    }

                    ++out.ind_jmp_other;
                    if (out.other_ind_jmps.size() < 30) {
                        IndirectJumpSite site;
                        site.insn_va = d.va;
                        site.func_start = fn.start;
                        site.module_index = fn.module_index;
                        char buf[128];
                        ZydisFormatterFormatInstruction(&formatter, &d.insn, d.ops, d.insn.operand_count_visible,
                                                        buf, sizeof(buf), d.va, ZYAN_NULL);
                        site.detail = buf;
                        out.other_ind_jmps.push_back(std::move(site));
                    }
                    break;
                }

                at = next_va;
            }
        }
    }

    out.all_functions.reserve(func_map.size());
    for (const auto& [_, fn] : func_map) {
        out.all_functions.push_back(fn);
    }
}

} // namespace ds2recomp
