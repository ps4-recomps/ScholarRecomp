// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <boost/container/flat_map.hpp>
#include <queue>
#include "common/arch.h"
#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/signal_context.h"
#include "core/emulator_settings.h"
#include "core/signals.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/opcodes.h"
#include "shader_recompiler/ir/passes/srt.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/ir/reg.h"
#include "shader_recompiler/ir/srt_gvn_table.h"
#include "shader_recompiler/ir/value.h"

#ifdef ARCH_X86_64
#include <xbyak/xbyak.h>
#include <xbyak/xbyak_util.h>
#include "common/decoder.h"

using namespace Xbyak::util;

static Xbyak::CodeGenerator g_srt_codegen(32_MB);
static const u8* g_srt_codegen_start = nullptr;
// dcp: the shader compiler and the background cache warm-up append walkers from different
// threads.
static std::mutex g_srt_codegen_mutex;

namespace Shader {

PFN_SrtWalker RegisterWalkerCode(const u8* ptr, size_t size) {
    std::scoped_lock lock{g_srt_codegen_mutex};
    const auto func_addr = (PFN_SrtWalker)g_srt_codegen.getCurr();
    g_srt_codegen.db(ptr, size);
    g_srt_codegen.ready();
    return func_addr;
}

void ExecuteSrtWalker(PFN_SrtWalker walker, size_t walker_size, const u32* user_data, u32* flat_dst) {
    (void)walker_size;
    if (walker) walker(user_data, flat_dst);
}

} // namespace Shader

namespace {

static void DumpSrtProgram(const Shader::Info& info, const u8* code, size_t codesize) {
    using namespace Common::FS;

    const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(dump_dir)) {
        std::filesystem::create_directories(dump_dir);
    }
    const auto filename = fmt::format("{}_{:#018x}.srtprogram.txt", info.hw_stage, info.pgm_hash);
    const auto file = IOFile{dump_dir / filename, FileAccessMode::Create, FileType::TextFile};

    u64 address = reinterpret_cast<u64>(code);
    u64 code_end = address + codesize;
    ZydisDecodedInstruction instruction;
    ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
    ZyanStatus status = ZYAN_STATUS_SUCCESS;
    while (address < code_end && ZYAN_SUCCESS(Common::Decoder::Instance()->decodeInstruction(
                                     instruction, operands, reinterpret_cast<void*>(address)))) {
        std::string s =
            Common::Decoder::Instance()->disassembleInst(instruction, operands, address);
        s += "\n";
        file.WriteString(s);
        address += instruction.length;
    }
}

static bool SrtWalkerSignalHandler(void* context, void* fault_address) {
    // Only handle if the fault address is within the SRT code range
    const u8* code_start = g_srt_codegen_start;
    const u8* code_end = code_start + g_srt_codegen.getSize();
    const void* code = Common::GetRip(context);
    if (code < code_start || code >= code_end) {
        return false; // Not in SRT code range
    }

    // Patch instruction to zero register
    ZydisDecodedInstruction instruction;
    ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
    ZyanStatus status = Common::Decoder::Instance()->decodeInstruction(instruction, operands,
                                                                       const_cast<void*>(code), 15);

    ASSERT(ZYAN_SUCCESS(status) && instruction.mnemonic == ZYDIS_MNEMONIC_MOV &&
           operands[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
           operands[1].type == ZYDIS_OPERAND_TYPE_MEMORY);

    size_t len = instruction.length;
    const size_t patch_size = 3;
    u8* code_patch = const_cast<u8*>(reinterpret_cast<const u8*>(code));

    // We can only encounter rdi or r10d as the first operand in a
    // fault memory access for SRT walker.
    switch (operands[0].reg.value) {
    case ZYDIS_REGISTER_RDI:
        // mov rdi, [rdi + (off_dw << 2)] -> xor rdi, rdi
        code_patch[0] = 0x48;
        code_patch[1] = 0x31;
        code_patch[2] = 0xFF;
        break;
    case ZYDIS_REGISTER_R10D:
        // mov r10d, [rdi + (off_dw << 2)] -> xor r10d, r10d
        code_patch[0] = 0x45;
        code_patch[1] = 0x31;
        code_patch[2] = 0xD2;
        break;
    default:
        UNREACHABLE_MSG("Unsupported register for SRT walker patch");
        return false;
    }

    // Fill nops
    memset(code_patch + patch_size, 0x90, len - patch_size);

    LOG_WARNING(Render_Recompiler, "Patched SRT walker at {}, fault address {}", code,
                fault_address);

    return true;
}

using namespace Shader;

struct PassInfo {
    struct PointerListCompare {
        bool operator()(const IR::Value& a, const IR::Value& b) const {
            // Keep order with the following criteria:
            // 1. If immediate, sort by immediate value
            // 2. If not immediate, sort by instruction order
            // 3. Immediates come first, then instructions
            if (a.IsImmediate() && b.IsImmediate()) {
                return a.U32() < b.U32();
            } else if (!a.IsImmediate() && !b.IsImmediate()) {
                auto a_inst = a.Inst();
                auto b_inst = b.Inst();
                auto a_block = a_inst->GetParent();
                auto b_block = b_inst->GetParent();
                if (a_block != b_block) {
                    return a_block < b_block; // Sort by block address
                }

                auto it = a_block->Instructions().iterator_to(*a_inst);
                auto end = a_block->Instructions().end();
                for (; it != end; ++it) {
                    if (&*it == b_inst) {
                        return true;
                    }
                }
                return false;
            } else {
                return a.IsImmediate(); // Immediates come first
            }
        }
    };

    // map offset to inst
    using PtrUserList =
        boost::container::flat_map<IR::Value, Shader::IR::Inst*, PointerListCompare>;

    Optimization::SrtGvnTable gvn_table;
    // keys are GetUserData, ReadConst or ReadConstBuffer instructions that are used as pointers
    std::unordered_map<IR::Inst*, PtrUserList> pointer_uses;
    // GetUserData instructions corresponding to sgpr_base of SRT roots
    boost::container::small_flat_map<IR::ScalarReg, IR::Inst*, 1> srt_roots;

    // pick a single inst for a given value number
    std::unordered_map<u32, IR::Inst*> vn_to_inst;

    // Bumped during codegen to assign offsets to readconsts
    u16 dst_off_dw;

    PtrUserList* GetUsesAsPointer(IR::Inst* inst) {
        auto it = pointer_uses.find(inst);
        if (it != pointer_uses.end()) {
            return &it->second;
        }
        return nullptr;
    }

    // Return a single instruction that this instruction is identical to, according
    // to value number
    // The "original" is arbitrary. Here it's the first instruction found for a given value number
    IR::Inst* DeduplicateInstruction(IR::Inst* inst) {
        auto it = vn_to_inst.try_emplace(gvn_table.GetValueNumber(inst), inst);
        return it.first->second;
    }
};
} // namespace

namespace Shader::Optimization {

namespace {

static inline u16 GetFlatbufOffset(const IR::Inst* inst) {
    if (inst->GetOpcode() == IR::Opcode::ReadConstBuffer) {
        auto inst_info = inst->Flags<IR::BufferInstInfo>();
        return inst_info.flatbuf_off_dw;
    }
    if (inst->GetOpcode() == IR::Opcode::ReadConst) {
        return inst->Flags<u16>();
    }
    UNREACHABLE_MSG("Instruction not supported");
}

static inline void SetFlatbufOffset(IR::Inst* inst, u16 offset) {
    if (inst->GetOpcode() == IR::Opcode::ReadConstBuffer) {
        auto inst_info = inst->Flags<IR::BufferInstInfo>();
        inst_info.flatbuf_off_dw.Assign(offset);
        inst->SetFlags(inst_info);
        return;
    }
    if (inst->GetOpcode() == IR::Opcode::ReadConst) {
        inst->SetFlags(offset);
        return;
    }
    UNREACHABLE_MSG("Instruction not supported");
}

static bool ComputeOffset(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg, PassInfo& pass_info,
                          const IR::Value& off_dw);

#define ABORT_ON_FAILURE(expr)                                                                     \
    if (!(expr)) {                                                                                 \
        return false;                                                                              \
    }

#define POP_ABORT_ON_FAILURE(expr)                                                                 \
    if (!(expr)) {                                                                                 \
        c.add(rsp, 8);                                                                             \
        return false;                                                                              \
    }

static bool EmitComputeOffsetIAdd32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg, PassInfo& pass_info,
                                    IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.add(reg, inst->Arg(0).U32());
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.add(reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.add(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetISub32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg, PassInfo& pass_info,
                                    IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.neg(reg);
        c.add(reg, inst->Arg(0).U32());
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.sub(reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.neg(reg);
        c.add(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetIMul32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg, PassInfo& pass_info,
                                    IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.imul(reg, reg, inst->Arg(0).U32());
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.imul(reg, reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.imul(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetShiftLeftLogical32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg,
                                                PassInfo& pass_info, IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.shl(reg, inst->Arg(0).U32());
        c.mov(ecx, reg);
        c.mov(reg, inst->Arg(0).U32());
        c.shl(reg, cl);
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.shl(reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.pop(rcx);
        c.shl(reg, cl);
    }
    return true;
}

static bool EmitComputeOffsetShiftRightLogical32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg,
                                                 PassInfo& pass_info, IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.mov(ecx, reg);
        c.mov(reg, inst->Arg(0).U32());
        c.shr(reg, cl);
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.shr(reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.pop(rcx);
        c.shr(reg, cl);
    }
    return true;
}

static bool EmitComputeOffsetBitwiseAnd32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg,
                                          PassInfo& pass_info, IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.and_(reg, inst->Arg(0).U32());
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.and_(reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.and_(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetBitwiseOr32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg,
                                         PassInfo& pass_info, IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.or_(reg, inst->Arg(0).U32());
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.or_(reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.or_(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetBitwiseXor32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg,
                                          PassInfo& pass_info, IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.xor_(reg, inst->Arg(0).U32());
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.xor_(reg, inst->Arg(1).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.xor_(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetBitwiseNot32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg,
                                          PassInfo& pass_info, IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
    c.not_(reg);
    return true;
}

static bool EmitComputeOffsetUMin32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg, PassInfo& pass_info,
                                    IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.mov(ecx, inst->Arg(0).U32());
        c.cmp(reg, ecx);
        c.cmova(reg, ecx);
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.mov(ecx, inst->Arg(1).U32());
        c.cmp(reg, ecx);
        c.cmova(reg, ecx);
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.cmp(reg, dword[rsp]);
        c.cmova(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetUMax32(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg, PassInfo& pass_info,
                                    IR::Inst* inst) {
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.mov(ecx, inst->Arg(0).U32());
        c.cmp(reg, ecx);
        c.cmovb(reg, ecx);
    } else if (inst->Arg(1).IsImmediate()) {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.mov(ecx, inst->Arg(1).U32());
        c.cmp(reg, ecx);
        c.cmovb(reg, ecx);
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
        c.push(reg.cvt64());
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.cmp(reg, dword[rsp]);
        c.cmovb(reg, dword[rsp]);
        c.add(rsp, 8);
    }
    return true;
}

static bool EmitComputeOffsetBitFieldUExtract(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg,
                                              PassInfo& pass_info, IR::Inst* inst) {
    // We asume that the count is always less than 32, Is this correct?
    ASSERT(!inst->AreAllArgsImmediates());
    if (inst->Arg(0).IsImmediate()) {
        c.mov(reg, inst->Arg(0).U32());
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(0)));
    }
    bool in_stack = false;
    if (inst->Arg(1).IsImmediate()) {
        c.shr(reg, inst->Arg(1).U32());
    } else {
        c.push(reg.cvt64());
        in_stack = true;
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(1)));
        c.mov(ecx, reg);
        c.shr(dword[rsp], cl);
    }
    if (inst->Arg(2).IsImmediate()) {
        if (in_stack) {
            c.pop(reg.cvt64());
        }
        c.and_(reg, (1U << inst->Arg(2).U32()) - 1);
    } else {
        if (!in_stack) {
            c.push(reg.cvt64());
        }
        POP_ABORT_ON_FAILURE(ComputeOffset(c, reg, pass_info, inst->Arg(2)));
        c.mov(ecx, reg);
        c.mov(edx, 1);
        c.shl(edx, cl);
        c.dec(edx);
        c.and_(dword[rsp], edx);
        c.pop(reg.cvt64());
    }
    return true;
}

static bool IsAllowedOffsetInstruction(const IR::Inst* inst) {
    switch (inst->GetOpcode()) {
    case IR::Opcode::GetUserData:
    case IR::Opcode::ReadConst:
    case IR::Opcode::ReadConstBuffer:
    case IR::Opcode::IAdd32:
    case IR::Opcode::ISub32:
    case IR::Opcode::IMul32:
    case IR::Opcode::ShiftLeftLogical32:
    case IR::Opcode::ShiftRightLogical32:
    case IR::Opcode::BitwiseAnd32:
    case IR::Opcode::BitwiseOr32:
    case IR::Opcode::BitwiseXor32:
    case IR::Opcode::BitwiseNot32:
    case IR::Opcode::UMin32:
    case IR::Opcode::UMax32:
    case IR::Opcode::BitFieldUExtract:
        return true;
    default:
        return false;
    }
}

static bool ComputeOffset(Xbyak::CodeGenerator& c, Xbyak::Reg32 reg, PassInfo& pass_info,
                          const IR::Value& off_dw) {
    ASSERT(reg != ecx && reg != edx);
    auto inst = off_dw.Inst();
    switch (inst->GetOpcode()) {
    case IR::Opcode::GetUserData:
        c.mov(reg, ptr[rsi + (static_cast<u32>(inst->Arg(0).ScalarReg()) << 2)]);
        return true;
    case IR::Opcode::ReadConst:
    case IR::Opcode::ReadConstBuffer:
        if (u16 offset = GetFlatbufOffset(pass_info.DeduplicateInstruction(inst)); offset != 0) {
            c.mov(reg, ptr[rsi + (offset << 2)]);
            return true;
        }
        return false;
    case IR::Opcode::IAdd32:
        ABORT_ON_FAILURE(EmitComputeOffsetIAdd32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::ISub32:
        ABORT_ON_FAILURE(EmitComputeOffsetISub32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::IMul32:
        ABORT_ON_FAILURE(EmitComputeOffsetIMul32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::ShiftLeftLogical32:
        ABORT_ON_FAILURE(EmitComputeOffsetShiftLeftLogical32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::ShiftRightLogical32:
        ABORT_ON_FAILURE(EmitComputeOffsetShiftRightLogical32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::BitwiseAnd32:
        ABORT_ON_FAILURE(EmitComputeOffsetBitwiseAnd32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::BitwiseOr32:
        ABORT_ON_FAILURE(EmitComputeOffsetBitwiseOr32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::BitwiseXor32:
        ABORT_ON_FAILURE(EmitComputeOffsetBitwiseXor32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::BitwiseNot32:
        ABORT_ON_FAILURE(EmitComputeOffsetBitwiseNot32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::UMin32:
        ABORT_ON_FAILURE(EmitComputeOffsetUMin32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::UMax32:
        ABORT_ON_FAILURE(EmitComputeOffsetUMax32(c, reg, pass_info, inst));
        return true;
    case IR::Opcode::BitFieldUExtract:
        ABORT_ON_FAILURE(EmitComputeOffsetBitFieldUExtract(c, reg, pass_info, inst));
        return true;
    default:
        LOG_ERROR(Render_Recompiler, "Unexpected instruction for offset computation, {}",
                  magic_enum::enum_name(inst->GetOpcode()));
        return false;
    }
}

static inline bool PushPtr(Xbyak::CodeGenerator& c, PassInfo& pass_info, const IR::Value& off_dw) {
    c.push(rdi);
    if (off_dw.IsImmediate()) {
        c.mov(rdi, ptr[rdi + (off_dw.U32() << 2)]);
    } else {
        ABORT_ON_FAILURE(ComputeOffset(c, r10d, pass_info, off_dw));
        c.shl(r10d, 2);
        c.mov(r10d, r10d);
        c.mov(rdi, ptr[rdi + r10]);
    }
    c.mov(r10, 0xFFFFFFFFFFFFULL);
    c.and_(rdi, r10);
    return true;
}

static inline void PopPtr(Xbyak::CodeGenerator& c) {
    c.pop(rdi);
}

static void VisitPointer(const IR::Value& off_dw, IR::Inst* subtree, PassInfo& pass_info,
                         Xbyak::CodeGenerator& c) {
    if (subtree->GetOpcode() == IR::Opcode::ReadConst && subtree->Flags<u16>() == 0 ||
        subtree->GetOpcode() == IR::Opcode::ReadConstBuffer &&
            subtree->Flags<IR::BufferInstInfo>().flatbuf_off_dw == 0) {
        return;
    }

    if (!PushPtr(c, pass_info, off_dw)) {
        LOG_ERROR(Render_Recompiler, "Failed to compute offset for SRT walker");
        return;
    }
    PassInfo::PtrUserList* use_list = pass_info.GetUsesAsPointer(subtree);
    ASSERT(use_list);

    // First copy all the src data from this tree level
    // That way, all data that was contiguous in the guest SRT is also contiguous in the
    // flattened buffer.
    // TODO src and dst are contiguous. Optimize with wider loads/stores
    // TODO if this subtree is dynamically indexed, don't compact it (keep it sparse)
    for (auto [src_off_dw, use] : *use_list) {
        if (src_off_dw.IsImmediate()) {
            c.mov(r10d, ptr[rdi + (src_off_dw.U32() << 2)]);
        } else {
            if (!ComputeOffset(c, r10d, pass_info, src_off_dw)) {
                LOG_ERROR(Render_Recompiler, "Failed to compute offset for SRT walker");
                continue;
            }
            c.shl(r10d, 2);
            c.mov(r10d, r10d);
            c.mov(r10d, dword[rdi + r10]);
        }
        c.mov(ptr[rsi + (pass_info.dst_off_dw << 2)], r10d);

        SetFlatbufOffset(use, pass_info.dst_off_dw);
        pass_info.dst_off_dw++;
    }

    // Then visit any children used as pointers
    for (const auto [src_off_dw, use] : *use_list) {
        if (pass_info.GetUsesAsPointer(use)) {
            VisitPointer(src_off_dw, use, pass_info, c);
        }
    }

    PopPtr(c);
}

static void GenerateSrtProgram(Info& info, PassInfo& pass_info) {
    Xbyak::CodeGenerator& c = g_srt_codegen;

    if (pass_info.srt_roots.empty()) {
        return;
    }
    std::scoped_lock lock{g_srt_codegen_mutex};

    // Register the signal handler for SRT walker, if not already registered
    if (g_srt_codegen_start == nullptr) {
        g_srt_codegen_start = c.getCurr();
        auto* signals = Core::Signals::Instance();
        // Call after the memory invalidation handler
        constexpr u32 priority = 1;
        signals->RegisterAccessViolationHandler(SrtWalkerSignalHandler, priority);
    }

    info.srt_info.walker_func = c.getCurr<PFN_SrtWalker>();
    pass_info.dst_off_dw = NUM_USER_DATA_REGS;
    ASSERT(pass_info.dst_off_dw == info.srt_info.flattened_bufsize_dw);

    for (const auto& [sgpr_base, root] : pass_info.srt_roots) {
        VisitPointer(IR::Value(static_cast<u32>(sgpr_base)), root, pass_info, c);
    }

    c.ret();
    c.ready();

    info.srt_info.walker_func_size =
        c.getCurr() - reinterpret_cast<const u8*>(info.srt_info.walker_func);

    if (EmulatorSettings.IsDumpShaders()) {
        DumpSrtProgram(info, reinterpret_cast<const u8*>(info.srt_info.walker_func),
                       info.srt_info.walker_func_size);
    }

    info.srt_info.flattened_bufsize_dw = pass_info.dst_off_dw;
}

static bool IsReadConstSource(const IR::Value base) {
    auto* inst = base.TryInst();
    if (!inst) {
        return false;
    }
    return inst->GetOpcode() == IR::Opcode::GetUserData ||
           inst->GetOpcode() == IR::Opcode::ReadConst ||
           inst->GetOpcode() == IR::Opcode::ReadConstBuffer;
}

void SimplifyReadConstAddressAdd(IR::Inst& inst) {
    // This handles the following pattern by combining the addition with the offset
    // s_add_u32    s12, s2, <offset>
    // s_addc_u32   s13, s3, 0
    // s_load_dword s16, s[12:13], 0x0

    if (inst.GetOpcode() != IR::Opcode::ReadConst) {
        return;
    }
    IR::Inst* addr = inst.Arg(0).Inst();
    IR::Inst* hi = addr->Arg(1).TryInst();
    IR::Inst* lo = addr->Arg(0).TryInst();
    if (!hi || !lo) {
        return;
    }

    if (lo->GetOpcode() != IR::Opcode::IAdd32 || hi->GetOpcode() != IR::Opcode::IAdd32) {
        return;
    }

    IR::Value add_offset;
    IR::Value base;
    if (base = lo->Arg(0); IsReadConstSource(base)) {
        add_offset = lo->Arg(1);
    } else if (base = lo->Arg(1); IsReadConstSource(base)) {
        add_offset = lo->Arg(0);
    } else {
        return;
    }

    IR::Inst* sel = hi->Arg(1).TryInst();
    if (!sel || sel->GetOpcode() != IR::Opcode::SelectU32) {
        return;
    }

    IR::Value sel_true = sel->Arg(1);
    IR::Value sel_false = sel->Arg(2);
    if (!sel_true.IsImmediate() || !sel_false.IsImmediate() || sel_true.U32() != 1 ||
        sel_false.U32() != 0) {
        return;
    }

    addr->SetArg(0, base);
    addr->SetArg(1, hi->Arg(0));
    for (auto [user, operand] : addr->Uses()) {
        ASSERT(user->GetOpcode() == IR::Opcode::ReadConst && operand == 0);
        IR::IREmitter ir{*user->GetParent(), IR::Block::InstructionList::s_iterator_to(*user)};
        IR::U32 offset = IR::U32{user->Arg(1)};
        IR::U32 dw_add_offset =
            add_offset.IsImmediate()
                ? ir.Imm32(add_offset.U32() >> 2u)
                : IR::U32{ir.ShiftRightLogical(IR::U32{add_offset}, ir.Imm32(2u))};
        if (offset.IsImmediate() && dw_add_offset.IsImmediate()) {
            user->SetArg(1, ir.Imm32(offset.U32() + dw_add_offset.U32()));
        } else {
            user->SetArg(1, ir.IAdd(offset, dw_add_offset));
        }
    }
}

} // Anonymous namespace

void FlattenExtendedUserdataPass(IR::Program& program) {
    auto& post_order = program.post_order_blocks;
    PassInfo pass_info;

    // traverse at end and assign offsets to duplicate readconsts, using
    // vn_to_inst as the source
    boost::container::small_vector<IR::Inst*, 32> all_readconsts, visited;
    std::queue<IR::Inst*> queue;

    for (auto it = post_order.rbegin(); it != post_order.rend(); it++) {
        IR::Block* block{*it};
        for (IR::Inst& inst : *block) {
            if (inst.GetOpcode() != IR::Opcode::ReadConst &&
                inst.GetOpcode() != IR::Opcode::ReadConstBuffer) {
                continue;
            }

            if (inst.GetOpcode() == IR::Opcode::ReadConstBuffer) {
                // Only flatten ReadConstBuffer if it was marked as a sharp source in the
                // resource discovery pass
                auto inst_info = inst.Flags<IR::BufferInstInfo>();
                if (!inst_info.sharp_source) {
                    continue;
                }
            }

            SimplifyReadConstAddressAdd(inst);

            all_readconsts.push_back(&inst);

            auto offset = inst.Arg(1);
            if (offset.IsImmediate()) {
                continue;
            }

            queue.push(offset.Inst());
            while (!queue.empty()) {
                IR::Inst* inst{queue.front()};
                queue.pop();

                if (inst->GetOpcode() == IR::Opcode::ReadConstBuffer) {
                    auto buffer_inst_info = inst->Flags<IR::BufferInstInfo>();
                    if (!buffer_inst_info.sharp_source.Value()) {
                        all_readconsts.push_back(inst);
                        auto offset = inst->Arg(1);
                        if (!offset.IsImmediate()) {
                            auto arg_inst = offset.Inst();
                            if (std::ranges::find(visited, arg_inst) == visited.end()) {
                                visited.push_back(arg_inst);
                                queue.push(arg_inst);
                            }
                        }
                    }
                    continue;
                }
                if (inst->GetOpcode() == IR::Opcode::GetUserData ||
                    inst->GetOpcode() == IR::Opcode::ReadConst ||
                    !IsAllowedOffsetInstruction(inst)) {
                    continue;
                }
                for (size_t arg = inst->NumArgs(); arg--;) {
                    const IR::Value arg_value = inst->Arg(arg);
                    if (arg_value.IsImmediate()) {
                        continue;
                    }
                    IR::Inst* arg_inst = arg_value.Inst();
                    if (std::ranges::find(visited, arg_inst) == visited.end()) {
                        visited.push_back(arg_inst);
                        queue.push(arg_inst);
                    }
                }
            }
        }
    }

    for (auto inst : all_readconsts) {
        if (pass_info.DeduplicateInstruction(inst) != inst) {
            // This is a duplicate of a readconst we've already visited
            continue;
        }

        IR::Inst* base = inst->Arg(0).Inst();
        if (auto* inst = base->Arg(0).TryInst();
            inst && inst->GetOpcode() == IR::Opcode::ReadFirstLane) {
            continue;
        }
        ASSERT_MSG(IsReadConstSource(base->Arg(0)), "ReadConst base low not from constant memory");
        ASSERT_MSG(IsReadConstSource(base->Arg(1)), "ReadConst base high not from constant memory");

        IR::Inst* ptr_lo = base->Arg(0).Inst();
        ptr_lo = pass_info.DeduplicateInstruction(ptr_lo);

        auto ptr_uses_kv = pass_info.pointer_uses.try_emplace(ptr_lo, PassInfo::PtrUserList{});
        PassInfo::PtrUserList& user_list = ptr_uses_kv.first->second;

        user_list[inst->Arg(1)] = inst;

        if (ptr_lo->GetOpcode() == IR::Opcode::GetUserData) {
            IR::ScalarReg ud_reg = ptr_lo->Arg(0).ScalarReg();
            pass_info.srt_roots[ud_reg] = ptr_lo;
        }
    }

    GenerateSrtProgram(program.info, pass_info);

    // Assign offsets to duplicate readconsts
    for (IR::Inst* readconst : all_readconsts) {
        ASSERT(pass_info.vn_to_inst.contains(pass_info.gvn_table.GetValueNumber(readconst)));
        IR::Inst* original = pass_info.DeduplicateInstruction(readconst);
        SetFlatbufOffset(readconst, GetFlatbufOffset(original));
    }

    program.info.RefreshFlatBuf();
}

} // namespace Shader::Optimization

#else

#include "dcp_toggles.h"
extern "C" int runtime_memory_is_mapped(uintptr_t address, uint64_t size);

namespace {

enum SrtOp : u8 {
    OP_RET = 0,
    OP_PUSH_IMM32,
    OP_PUSH_UD,
    OP_PUSH_FLAT,
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_SHL,
    OP_SHR,
    OP_AND,
    OP_OR,
    OP_XOR,
    OP_NOT,
    OP_UMIN,
    OP_UMAX,
    OP_BFE,
    OP_PUSH_PTR_IMM,
    OP_PUSH_PTR_DYN,
    OP_COPY_IMM,
    OP_COPY_DYN,
    OP_POP_PTR,
};

static std::mutex g_srt_arena_mutex;
static std::deque<std::vector<u8>> g_srt_arena;

static inline void EmitU8(std::vector<u8>& buf, u8 v) { buf.push_back(v); }
static inline void EmitU16(std::vector<u8>& buf, u16 v) {
    buf.push_back(static_cast<u8>(v & 0xffu));
    buf.push_back(static_cast<u8>((v >> 8) & 0xffu));
}
static inline void EmitU32(std::vector<u8>& buf, u32 v) {
    for (int i = 0; i < 4; ++i) buf.push_back(static_cast<u8>((v >> (i * 8)) & 0xffu));
}

static inline u16 ReadU16(const u8*& p) {
    u16 v;
    std::memcpy(&v, p, 2);
    p += 2;
    return v;
}
static inline u32 ReadU32(const u8*& p) {
    u32 v;
    std::memcpy(&v, p, 4);
    p += 4;
    return v;
}

struct PortablePassInfo {
    struct PointerListCompare {
        bool operator()(const Shader::IR::Value& a, const Shader::IR::Value& b) const {
            if (a.IsImmediate() && b.IsImmediate()) {
                return a.U32() < b.U32();
            } else if (!a.IsImmediate() && !b.IsImmediate()) {
                auto a_inst = a.Inst();
                auto b_inst = b.Inst();
                auto a_block = a_inst->GetParent();
                auto b_block = b_inst->GetParent();
                if (a_block != b_block) return a_block < b_block;
                auto it = a_block->Instructions().iterator_to(*a_inst);
                auto end = a_block->Instructions().end();
                for (; it != end; ++it) {
                    if (&*it == b_inst) return true;
                }
                return false;
            } else {
                return a.IsImmediate();
            }
        }
    };

    using PtrUserList =
        boost::container::flat_map<Shader::IR::Value, Shader::IR::Inst*, PointerListCompare>;

    Shader::Optimization::SrtGvnTable gvn_table;
    std::unordered_map<Shader::IR::Inst*, PtrUserList> pointer_uses;
    boost::container::small_flat_map<Shader::IR::ScalarReg, Shader::IR::Inst*, 1> srt_roots;
    std::unordered_map<u32, Shader::IR::Inst*> vn_to_inst;
    u16 dst_off_dw = 0;

    PtrUserList* GetUsesAsPointer(Shader::IR::Inst* inst) {
        auto it = pointer_uses.find(inst);
        return it != pointer_uses.end() ? &it->second : nullptr;
    }

    Shader::IR::Inst* DeduplicateInstruction(Shader::IR::Inst* inst) {
        auto it = vn_to_inst.try_emplace(gvn_table.GetValueNumber(inst), inst);
        return it.first->second;
    }
};

static inline u16 PortableGetFlatbufOffset(const Shader::IR::Inst* inst) {
    if (inst->GetOpcode() == Shader::IR::Opcode::ReadConstBuffer) {
        return inst->Flags<Shader::IR::BufferInstInfo>().flatbuf_off_dw;
    }
    if (inst->GetOpcode() == Shader::IR::Opcode::ReadConst) {
        return inst->Flags<u16>();
    }
    UNREACHABLE_MSG("Instruction not supported");
}

static inline void PortableSetFlatbufOffset(Shader::IR::Inst* inst, u16 offset) {
    if (inst->GetOpcode() == Shader::IR::Opcode::ReadConstBuffer) {
        auto inst_info = inst->Flags<Shader::IR::BufferInstInfo>();
        inst_info.flatbuf_off_dw.Assign(offset);
        inst->SetFlags(inst_info);
        return;
    }
    if (inst->GetOpcode() == Shader::IR::Opcode::ReadConst) {
        inst->SetFlags(offset);
        return;
    }
    UNREACHABLE_MSG("Instruction not supported");
}

static bool PortableIsAllowedOffsetInstruction(const Shader::IR::Inst* inst) {
    switch (inst->GetOpcode()) {
    case Shader::IR::Opcode::IAdd32:
    case Shader::IR::Opcode::ISub32:
    case Shader::IR::Opcode::IMul32:
    case Shader::IR::Opcode::ShiftLeftLogical32:
    case Shader::IR::Opcode::ShiftRightLogical32:
    case Shader::IR::Opcode::BitwiseAnd32:
    case Shader::IR::Opcode::BitwiseOr32:
    case Shader::IR::Opcode::BitwiseXor32:
    case Shader::IR::Opcode::BitwiseNot32:
    case Shader::IR::Opcode::UMin32:
    case Shader::IR::Opcode::UMax32:
    case Shader::IR::Opcode::BitFieldUExtract:
        return true;
    default:
        return false;
    }
}

static bool PortableIsReadConstSource(const Shader::IR::Value base) {
    auto* inst = base.TryInst();
    if (!inst) return false;
    return inst->GetOpcode() == Shader::IR::Opcode::GetUserData ||
           inst->GetOpcode() == Shader::IR::Opcode::ReadConst ||
           inst->GetOpcode() == Shader::IR::Opcode::ReadConstBuffer;
}

static void PortableSimplifyReadConstAddressAdd(Shader::IR::Inst& inst) {
    if (inst.GetOpcode() != Shader::IR::Opcode::ReadConst) return;
    Shader::IR::Inst* addr = inst.Arg(0).Inst();
    Shader::IR::Inst* hi = addr->Arg(1).TryInst();
    if (!hi || hi->GetOpcode() != Shader::IR::Opcode::IAddCarry32) return;
    Shader::IR::Inst* lo = addr->Arg(0).TryInst();
    if (!lo || lo->GetOpcode() != Shader::IR::Opcode::IAdd32) return;
    if (hi->Arg(0).TryInst() != lo) return;
    if (!hi->Arg(2).IsImmediate() || hi->Arg(2).U32() != 0) return;

    const auto base_lo = lo->Arg(0);
    const auto base_hi = hi->Arg(1);
    const auto add_offset = lo->Arg(1);
    if (!PortableIsReadConstSource(base_lo) || !PortableIsReadConstSource(base_hi)) return;

    Shader::IR::IREmitter ir{*addr->GetParent(),
                             Shader::IR::Block::InstructionList::s_iterator_to(*addr)};
    const auto new_addr = ir.PackUint2x32(
        ir.CompositeConstruct(Shader::IR::U32{base_lo}, Shader::IR::U32{base_hi}));
    inst.SetArg(0, new_addr);

    const auto offset = inst.Arg(1);
    const auto dw_add_offset = add_offset.IsImmediate()
                                   ? ir.Imm32(add_offset.U32() >> 2u)
                                   : Shader::IR::U32{ir.ShiftRightLogical(
                                         Shader::IR::U32{add_offset}, ir.Imm32(2u))};
    if (offset.IsImmediate() && dw_add_offset.IsImmediate()) {
        inst.SetArg(1, ir.Imm32(offset.U32() + dw_add_offset.U32()));
    } else {
        inst.SetArg(1, ir.IAdd(Shader::IR::U32{offset}, Shader::IR::U32{dw_add_offset}));
    }
}

static bool EmitOffsetExpr(std::vector<u8>& code, PortablePassInfo& pass_info,
                           const Shader::IR::Value& val) {
    if (val.IsImmediate()) {
        EmitU8(code, OP_PUSH_IMM32);
        EmitU32(code, val.U32());
        return true;
    }
    Shader::IR::Inst* inst = pass_info.DeduplicateInstruction(val.Inst());
    switch (inst->GetOpcode()) {
    case Shader::IR::Opcode::GetUserData:
        EmitU8(code, OP_PUSH_UD);
        EmitU16(code, static_cast<u16>(inst->Arg(0).ScalarReg()));
        return true;
    case Shader::IR::Opcode::ReadConst:
    case Shader::IR::Opcode::ReadConstBuffer:
        EmitU8(code, OP_PUSH_FLAT);
        EmitU16(code, PortableGetFlatbufOffset(inst));
        return true;
    case Shader::IR::Opcode::IAdd32:
        if (!EmitOffsetExpr(code, pass_info, inst->Arg(0)) ||
            !EmitOffsetExpr(code, pass_info, inst->Arg(1))) return false;
        EmitU8(code, OP_ADD);
        return true;
    case Shader::IR::Opcode::ISub32:
        if (!EmitOffsetExpr(code, pass_info, inst->Arg(0)) ||
            !EmitOffsetExpr(code, pass_info, inst->Arg(1))) return false;
        EmitU8(code, OP_SUB);
        return true;
    case Shader::IR::Opcode::IMul32:
        if (!EmitOffsetExpr(code, pass_info, inst->Arg(0)) ||
            !EmitOffsetExpr(code, pass_info, inst->Arg(1))) return false;
        EmitU8(code, OP_MUL);
        return true;
    case Shader::IR::Opcode::ShiftLeftLogical32:
        if (!EmitOffsetExpr(code, pass_info, inst->Arg(0)) ||
            !EmitOffsetExpr(code, pass_info, inst->Arg(1))) return false;
        EmitU8(code, OP_SHL);
        return true;
    case Shader::IR::Opcode::ShiftRightLogical32:
        if (!EmitOffsetExpr(code, pass_info, inst->Arg(0)) ||
            !EmitOffsetExpr(code, pass_info, inst->Arg(1))) return false;
        EmitU8(code, OP_SHR);
        return true;
    case Shader::IR::Opcode::BitwiseAnd32:
        if (!EmitOffsetExpr(code, pass_info, inst->Arg(0)) ||
            !EmitOffsetExpr(code, pass_info, inst->Arg(1))) return false;
        EmitU8(code, OP_AND);
        return true;
    case Shader::IR::Opcode::BitwiseOr32:
        if (!EmitOffsetExpr(code, pass_info, inst->Arg(0)) ||
            !EmitOffsetExpr(code, pass_info, inst->Arg(1))) return false;
        EmitU8(code, OP_OR);
        return true;
    case Shader::IR::Opcode::BitwiseXor32:
        if (!EmitOffsetExpr(code, pass_info, inst->Arg(0)) ||
            !EmitOffsetExpr(code, pass_info, inst->Arg(1))) return false;
        EmitU8(code, OP_XOR);
        return true;
    case Shader::IR::Opcode::BitwiseNot32:
        if (!EmitOffsetExpr(code, pass_info, inst->Arg(0))) return false;
        EmitU8(code, OP_NOT);
        return true;
    case Shader::IR::Opcode::UMin32:
        if (!EmitOffsetExpr(code, pass_info, inst->Arg(0)) ||
            !EmitOffsetExpr(code, pass_info, inst->Arg(1))) return false;
        EmitU8(code, OP_UMIN);
        return true;
    case Shader::IR::Opcode::UMax32:
        if (!EmitOffsetExpr(code, pass_info, inst->Arg(0)) ||
            !EmitOffsetExpr(code, pass_info, inst->Arg(1))) return false;
        EmitU8(code, OP_UMAX);
        return true;
    case Shader::IR::Opcode::BitFieldUExtract:
        if (!EmitOffsetExpr(code, pass_info, inst->Arg(0)) ||
            !EmitOffsetExpr(code, pass_info, inst->Arg(1)) ||
            !EmitOffsetExpr(code, pass_info, inst->Arg(2))) return false;
        EmitU8(code, OP_BFE);
        return true;
    default:
        return false;
    }
}

static void PortableVisitPointer(const Shader::IR::Value& off_dw, Shader::IR::Inst* subtree,
                                 PortablePassInfo& pass_info, std::vector<u8>& code) {
    if ((subtree->GetOpcode() == Shader::IR::Opcode::ReadConst && subtree->Flags<u16>() == 0) ||
        (subtree->GetOpcode() == Shader::IR::Opcode::ReadConstBuffer &&
         subtree->Flags<Shader::IR::BufferInstInfo>().flatbuf_off_dw == 0)) {
        return;
    }
    if (off_dw.IsImmediate()) {
        EmitU8(code, OP_PUSH_PTR_IMM);
        EmitU32(code, off_dw.U32());
    } else {
        if (!EmitOffsetExpr(code, pass_info, off_dw)) return;
        EmitU8(code, OP_PUSH_PTR_DYN);
    }

    auto* use_list = pass_info.GetUsesAsPointer(subtree);
    ASSERT(use_list);

    for (auto [src_off_dw, use] : *use_list) {
        if (src_off_dw.IsImmediate()) {
            EmitU8(code, OP_COPY_IMM);
            EmitU32(code, src_off_dw.U32());
            EmitU16(code, pass_info.dst_off_dw);
        } else {
            if (!EmitOffsetExpr(code, pass_info, src_off_dw)) continue;
            EmitU8(code, OP_COPY_DYN);
            EmitU16(code, pass_info.dst_off_dw);
        }
        PortableSetFlatbufOffset(use, pass_info.dst_off_dw);
        pass_info.dst_off_dw++;
    }

    for (const auto [src_off_dw, use] : *use_list) {
        if (pass_info.GetUsesAsPointer(use)) {
            PortableVisitPointer(src_off_dw, use, pass_info, code);
        }
    }

    EmitU8(code, OP_POP_PTR);
}

static inline u32 SafeReadU32(uintptr_t addr, uintptr_t ud_base) {
    if (addr < 0x10000) return 0;
    if (addr >= ud_base && addr < ud_base + 64) {
        u32 v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(addr), 4);
        return v;
    }
    if (!runtime_memory_is_mapped(addr, 4)) return 0;
    u32 v = 0;
    std::memcpy(&v, reinterpret_cast<const void*>(addr), 4);
    return v;
}

static inline u64 SafeReadU64(uintptr_t addr, uintptr_t ud_base) {
    if (addr < 0x10000) return 0;
    if (addr >= ud_base && addr + 8 <= ud_base + 64) {
        u64 v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(addr), 8);
        return v;
    }
    if (!runtime_memory_is_mapped(addr, 8)) return 0;
    u64 v = 0;
    std::memcpy(&v, reinterpret_cast<const void*>(addr), 8);
    return v;
}

} // namespace

namespace Shader {

PFN_SrtWalker RegisterWalkerCode(const u8* ptr, size_t size) {
    std::scoped_lock lock{g_srt_arena_mutex};
    g_srt_arena.emplace_back(ptr, ptr + size);
    return reinterpret_cast<PFN_SrtWalker>(g_srt_arena.back().data());
}

void ExecuteSrtWalker(PFN_SrtWalker walker, size_t walker_size, const u32* user_data, u32* flat_dst) {
    if (!walker || !walker_size) return;
    const u8* p = reinterpret_cast<const u8*>(walker);
    const u8* end = p + walker_size;

    const uintptr_t ud_base = reinterpret_cast<uintptr_t>(user_data);
    uintptr_t cur_ptr = ud_base;
    uintptr_t ptr_stack[32];
    int ptr_sp = 0;
    u32 val_stack[32];
    int val_sp = 0;

    while (p < end) {
        const u8 op = *p++;
        switch (op) {
        case OP_RET:
            return;
        case OP_PUSH_IMM32:
            val_stack[val_sp++] = ReadU32(p);
            break;
        case OP_PUSH_UD:
            val_stack[val_sp++] = user_data[ReadU16(p)];
            break;
        case OP_PUSH_FLAT:
            val_stack[val_sp++] = flat_dst[ReadU16(p)];
            break;
        case OP_ADD: { u32 b = val_stack[--val_sp]; val_stack[val_sp - 1] += b; break; }
        case OP_SUB: { u32 b = val_stack[--val_sp]; val_stack[val_sp - 1] -= b; break; }
        case OP_MUL: { u32 b = val_stack[--val_sp]; val_stack[val_sp - 1] *= b; break; }
        case OP_SHL: { u32 b = val_stack[--val_sp]; val_stack[val_sp - 1] <<= (b & 31u); break; }
        case OP_SHR: { u32 b = val_stack[--val_sp]; val_stack[val_sp - 1] >>= (b & 31u); break; }
        case OP_AND: { u32 b = val_stack[--val_sp]; val_stack[val_sp - 1] &= b; break; }
        case OP_OR:  { u32 b = val_stack[--val_sp]; val_stack[val_sp - 1] |= b; break; }
        case OP_XOR: { u32 b = val_stack[--val_sp]; val_stack[val_sp - 1] ^= b; break; }
        case OP_NOT: { val_stack[val_sp - 1] = ~val_stack[val_sp - 1]; break; }
        case OP_UMIN: { u32 b = val_stack[--val_sp]; val_stack[val_sp - 1] = std::min(val_stack[val_sp - 1], b); break; }
        case OP_UMAX: { u32 b = val_stack[--val_sp]; val_stack[val_sp - 1] = std::max(val_stack[val_sp - 1], b); break; }
        case OP_BFE: {
            u32 count = val_stack[--val_sp];
            u32 offset = val_stack[--val_sp];
            u32 base = val_stack[--val_sp];
            u32 mask = count >= 32u ? ~0u : ((1u << count) - 1u);
            val_stack[val_sp++] = (offset >= 32u ? 0u : (base >> offset)) & mask;
            break;
        }
        case OP_PUSH_PTR_IMM: {
            u32 off_dw = ReadU32(p);
            ptr_stack[ptr_sp++] = cur_ptr;
            cur_ptr = static_cast<uintptr_t>(SafeReadU64(cur_ptr + (static_cast<u64>(off_dw) << 2), ud_base) &
                                             0xFFFFFFFFFFFFULL);
            break;
        }
        case OP_PUSH_PTR_DYN: {
            u32 off_dw = val_stack[--val_sp];
            ptr_stack[ptr_sp++] = cur_ptr;
            cur_ptr = static_cast<uintptr_t>(SafeReadU64(cur_ptr + (static_cast<u64>(off_dw) << 2), ud_base) &
                                             0xFFFFFFFFFFFFULL);
            break;
        }
        case OP_COPY_IMM: {
            u32 src_off_dw = ReadU32(p);
            u16 dst_off_dw = ReadU16(p);
            flat_dst[dst_off_dw] = SafeReadU32(cur_ptr + (static_cast<u64>(src_off_dw) << 2), ud_base);
            break;
        }
        case OP_COPY_DYN: {
            u32 src_off_dw = val_stack[--val_sp];
            u16 dst_off_dw = ReadU16(p);
            flat_dst[dst_off_dw] = SafeReadU32(cur_ptr + (static_cast<u64>(src_off_dw) << 2), ud_base);
            break;
        }
        case OP_POP_PTR:
            cur_ptr = ptr_stack[--ptr_sp];
            break;
        default:
            return;
        }
    }
}

namespace Optimization {

void FlattenExtendedUserdataPass(IR::Program& program) {
    auto& post_order = program.post_order_blocks;
    PortablePassInfo pass_info;

    boost::container::small_vector<IR::Inst*, 32> all_readconsts, visited;
    std::queue<IR::Inst*> queue;

    for (auto it = post_order.rbegin(); it != post_order.rend(); ++it) {
        IR::Block* block{*it};
        for (IR::Inst& inst : *block) {
            if (inst.GetOpcode() != IR::Opcode::ReadConst &&
                inst.GetOpcode() != IR::Opcode::ReadConstBuffer) {
                continue;
            }
            if (inst.GetOpcode() == IR::Opcode::ReadConstBuffer &&
                !inst.Flags<IR::BufferInstInfo>().sharp_source.Value()) {
                continue;
            }

            PortableSimplifyReadConstAddressAdd(inst);
            all_readconsts.push_back(&inst);

            auto offset = inst.Arg(1);
            if (offset.IsImmediate()) continue;

            queue.push(offset.Inst());
            while (!queue.empty()) {
                IR::Inst* cur = queue.front();
                queue.pop();
                if (cur->GetOpcode() == IR::Opcode::ReadConstBuffer) {
                    if (!cur->Flags<IR::BufferInstInfo>().sharp_source.Value()) {
                        all_readconsts.push_back(cur);
                        auto coff = cur->Arg(1);
                        if (!coff.IsImmediate()) {
                            auto* a = coff.Inst();
                            if (std::ranges::find(visited, a) == visited.end()) {
                                visited.push_back(a);
                                queue.push(a);
                            }
                        }
                    }
                    continue;
                }
                if (cur->GetOpcode() == IR::Opcode::GetUserData ||
                    cur->GetOpcode() == IR::Opcode::ReadConst ||
                    !PortableIsAllowedOffsetInstruction(cur)) {
                    continue;
                }
                for (size_t arg = cur->NumArgs(); arg--;) {
                    const IR::Value av = cur->Arg(arg);
                    if (av.IsImmediate()) continue;
                    IR::Inst* a = av.Inst();
                    if (std::ranges::find(visited, a) == visited.end()) {
                        visited.push_back(a);
                        queue.push(a);
                    }
                }
            }
        }
    }

    for (auto* inst : all_readconsts) {
        if (pass_info.DeduplicateInstruction(inst) != inst) continue;
        IR::Inst* base = inst->Arg(0).Inst();
        if (auto* b0 = base->Arg(0).TryInst(); b0 && b0->GetOpcode() == IR::Opcode::ReadFirstLane) {
            continue;
        }
        ASSERT_MSG(PortableIsReadConstSource(base->Arg(0)), "ReadConst base low not from constant memory");
        ASSERT_MSG(PortableIsReadConstSource(base->Arg(1)), "ReadConst base high not from constant memory");

        IR::Inst* ptr_lo = pass_info.DeduplicateInstruction(base->Arg(0).Inst());
        auto& user_list = pass_info.pointer_uses.try_emplace(ptr_lo, PortablePassInfo::PtrUserList{}).first->second;
        user_list[inst->Arg(1)] = inst;

        if (ptr_lo->GetOpcode() == IR::Opcode::GetUserData) {
            pass_info.srt_roots[ptr_lo->Arg(0).ScalarReg()] = ptr_lo;
        }
    }

    if (!pass_info.srt_roots.empty()) {
        std::vector<u8> code;
        code.reserve(128);
        pass_info.dst_off_dw = Shader::NUM_USER_DATA_REGS;
        for (const auto& [sgpr_base, root] : pass_info.srt_roots) {
            PortableVisitPointer(IR::Value(static_cast<u32>(sgpr_base)), root, pass_info, code);
        }
        EmitU8(code, OP_RET);

        program.info.srt_info.walker_func = RegisterWalkerCode(code.data(), code.size());
        program.info.srt_info.walker_func_size = code.size();
        program.info.srt_info.flattened_bufsize_dw = pass_info.dst_off_dw;
    }

    for (IR::Inst* readconst : all_readconsts) {
        ASSERT(pass_info.vn_to_inst.contains(pass_info.gvn_table.GetValueNumber(readconst)));
        IR::Inst* original = pass_info.DeduplicateInstruction(readconst);
        PortableSetFlatbufOffset(readconst, PortableGetFlatbufOffset(original));
    }

    program.info.RefreshFlatBuf();
}

} // namespace Optimization

} // namespace Shader

#endif
