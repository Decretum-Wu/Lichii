// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <bitset>
#include <optional>
#include <unordered_map>

#include <fmt/format.h>

#include <llvm/Analysis/CGSCCPassManager.h>
#include <llvm/Analysis/LoopAnalysisManager.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/IntrinsicsX86.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>

#include "dynarmic/common/fp/rounding_mode.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/a64_types.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/ir/acc_type.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/cond.h"
#include "dynarmic/ir/opcodes.h"
#include "recompiler/a64_flow.h"
#include "recompiler/compiler.h"
#include "recompiler/guest_state.h"
#include "recompiler/usage.h"

namespace Recompiler {
namespace {

namespace IR = Dynarmic::IR;
namespace A64 = Dynarmic::A64;
using Dynarmic::FP::RoundingMode;
using IR::Cond;
using IR::Opcode;
using llvm::Value;
using Pred = llvm::CmpInst::Predicate;
using ID = llvm::Intrinsic::ID;
namespace In = llvm::Intrinsic;

/// The flags, and what they were made from, so a condition can compare that directly.
struct Flags {
    enum class From { Parts, Sub, Float } from{From::Parts};
    Value* a{};
    Value* b{};
    std::array<Value*, 4> parts{};
};

std::string NameOf(u32 entry) {
    return fmt::format("f_{:x}", entry);
}

class Lifter {
public:
    Lifter(llvm::Module& out_, const Module& module_, const Program& program_, const ProgramUsage& usage_,
           CompileResult& result_)
        : out{out_}, module{module_}, program{program_}, usage{usage_}, result{result_}, context{out.getContext()},
          b{context}, i1{b.getInt1Ty()}, i8{b.getInt8Ty()}, i32{b.getInt32Ty()}, i64{b.getInt64Ty()},
          f32{b.getFloatTy()}, f64{b.getDoubleTy()}, quad{llvm::FixedVectorType::get(i64, 2)},
          ptr{b.getPtrTy()}, type{llvm::FunctionType::get(b.getVoidTy(), {ptr, i32}, false)},
          base{out.getOrInsertGlobal("guest_base", i8)} {
        llvm::MDBuilder md{context};
        auto* root = md.createTBAARoot("recompiler");
        auto* state_type = md.createTBAAScalarTypeNode("state", root);
        auto* guest_type = md.createTBAAScalarTypeNode("guest", root);
        state_tag = md.createTBAAStructTagNode(state_type, state_type, 0);
        guest_tag = md.createTBAAStructTagNode(guest_type, guest_type, 0);
        unlikely = md.createBranchWeights(1, 2000);
    }

    void Lift(const Function& source) {
        function = Declare(source.entry);
        own = usage.functions.at(source.entry);
        function->setLinkage(llvm::Function::ExternalLinkage);
        // A page trap in the code is answered by a call from that place, so nothing lies below the
        // stack pointer, and no loop becomes a call of the C library.
        function->addFnAttr(llvm::Attribute::NoRedZone);
        function->addFnAttr("no-builtins");
        entry = llvm::BasicBlock::Create(context, "entry", function);
        state = function->getArg(0);
        blocks.clear();
        slots.clear();
        calls.clear();
        resumes.clear();
        unlifted.clear();
        paths.clear();
        for (const Block& block : source.blocks) {
            paths[block.begin].kept.set();
            blocks[block.begin] = llvm::BasicBlock::Create(context, fmt::format("b_{:x}", block.begin), function);
        }
        b.SetInsertPoint(entry);
        memory = Load(ptr, offsetof(GuestState, memory));
        slots_end = llvm::cast<llvm::Instruction>(memory);
        for (const Block& block : source.blocks) {
            LiftBlock(source, block);
        }
        b.SetInsertPoint(entry);
        if (!resumes.empty()) {
            auto* start = NewBlock("start");
            auto* resume = NewBlock("resume");
            b.CreateCondBr(b.CreateICmpEQ(function->getArg(1), b.getInt32(0)), start, resume, Likely());
            b.SetInsertPoint(resume);
            auto* nowhere = NewBlock("nowhere");
            auto* at = b.CreateSub(Load(i64, offsetof(GuestState, pc)), Address(0));
            auto* jump = b.CreateSwitch(at, nowhere, static_cast<unsigned>(resumes.size()));
            for (const auto& [pc, block] : resumes) {
                jump->addCase(b.getInt64(pc), block);
                if (!unlifted.contains(pc)) { // Emulation would be sent back there without end
                    result.resumes.emplace_back(pc, source.entry);
                }
            }
            b.SetInsertPoint(nowhere);
            b.CreateUnreachable();
            b.SetInsertPoint(start);
        }
        ReadSlots(~Slots{});
        b.CreateBr(blocks.at(source.entry));
        // Only now is it known which registers the function uses.
        WriteSlots();
        for (const auto& [at, changed] : calls) {
            b.SetInsertPoint(at);
            ReadSlots(changed);
            at->eraseFromParent();
        }
    }

private:
    // State

    Value* Field(size_t offset) {
        return b.CreateConstInBoundsGEP1_64(i8, state, offset);
    }
    llvm::LoadInst* Load(llvm::Type* as, size_t offset) {
        auto* load = b.CreateLoad(as, Field(offset));
        load->setMetadata(llvm::LLVMContext::MD_tbaa, state_tag);
        return load;
    }
    llvm::StoreInst* Store(Value* value, size_t offset) {
        auto* store = b.CreateStore(value, Field(offset));
        store->setMetadata(llvm::LLVMContext::MD_tbaa, state_tag);
        return store;
    }

    /// A block's writes, for finding which registers may differ from the state where it leaves.
    struct Path {
        struct Exit {
            llvm::Instruction* at;
            Slots dirty, kept, mask;
        };
        Slots in;
        Slots dirty; ///< Written since the last call
        Slots kept;  ///< Not written, and no call since the start
        std::vector<u32> next;
        std::vector<Exit> exits;
    };
    static size_t OffsetOf(u32 slot) {
        if (slot < SlotQ) {
            return offsetof(GuestState, x) + slot * 8;
        }
        if (slot < SlotFlags) {
            return offsetof(GuestState, q) + (slot - SlotQ) * 16;
        }
        return offsetof(GuestState, nzcv) + slot - SlotFlags;
    }
    llvm::Type* TypeOf(u32 slot) const {
        return slot < SlotQ ? static_cast<llvm::Type*>(i64) : slot < SlotFlags ? quad : i8;
    }
    llvm::AllocaInst* Slot(u32 slot) {
        auto& at = slots[slot];
        if (!at) {
            llvm::IRBuilder<>::InsertPointGuard guard{b};
            b.SetInsertPoint(slots_end);
            at = b.CreateAlloca(TypeOf(slot));
        }
        return at;
    }
    Value* Get(u32 slot) {
        if (pending) {
            if (const auto it = pending->find(slot); it != pending->end()) {
                return it->second;
            }
        }
        return b.CreateLoad(TypeOf(slot), Slot(slot));
    }
    void Set(u32 slot, Value* value) {
        if (pending) {
            (*pending)[slot] = value;
            return;
        }
        path->dirty[slot] = true;
        path->kept[slot] = false;
        b.CreateStore(value, Slot(slot));
    }
    void ReadSlots(const Slots& mask) {
        for (const auto& [slot, at] : slots) {
            if (!mask[slot]) {
                continue;
            }
            b.CreateStore(Load(TypeOf(slot), OffsetOf(slot)), at);
        }
    }
    /// Stores, where the state leaves the function, the registers that may differ from it there.
    void WriteSlots() {
        for (bool changed = true; changed;) {
            changed = false;
            for (auto& [_, from] : paths) {
                const Slots out_of = from.dirty | (from.in & from.kept);
                for (const u32 next : from.next) {
                    auto& in = paths.at(next).in;
                    changed |= (out_of & ~in).any();
                    in |= out_of;
                }
            }
        }
        for (const auto& [_, from] : paths) {
            for (const auto& [at, dirty, kept, mask] : from.exits) {
                b.SetInsertPoint(at);
                const Slots store = (dirty | (from.in & kept)) & mask;
                for (const auto& [slot, _slot] : slots) {
                    if (store[slot]) {
                        Store(b.CreateLoad(TypeOf(slot), slots.at(slot)), OffsetOf(slot));
                    }
                }
                at->eraseFromParent();
            }
        }
    }
    llvm::Instruction* Mark() {
        return b.CreateFence(llvm::AtomicOrdering::SequentiallyConsistent, llvm::SyncScope::SingleThread);
    }
    void SaveHere(const Slots& mask) {
        path->exits.push_back({Mark(), path->dirty, path->kept, mask});
    }
    void RestoreHere(const Slots& changed) {
        path->dirty &= ~changed;
        path->kept &= ~changed;
        calls.emplace_back(Mark(), changed);
    }

    Value* X(u32 reg) {
        return reg == 31 ? b.getInt64(0) : Get(reg);
    }
    void SetX(u32 reg, Value* value) {
        if (reg != 31) {
            Set(reg, value);
        }
    }

    // Flow

    llvm::Function* Declare(u32 at) {
        auto* callee = llvm::cast<llvm::Function>(out.getOrInsertFunction(NameOf(at), type).getCallee());
        callee->addParamAttr(0, llvm::Attribute::NoAlias);
        callee->addParamAttr(0, llvm::Attribute::NonNull);
        callee->addParamAttr(0, llvm::Attribute::getWithDereferenceableBytes(context, sizeof(GuestState)));
        callee->setDoesNotThrow();
        return callee;
    }
    Value* Address(s64 offset) {
        return b.CreatePtrToInt(b.CreateConstGEP1_64(i8, base, offset), i64);
    }
    llvm::BasicBlock* NewBlock(const char* name) {
        return llvm::BasicBlock::Create(context, name, function);
    }
    void Return(Value* pc, const Slots& mask = ~Slots{}) {
        SaveHere(mask);
        Store(pc, offsetof(GuestState, pc));
        b.CreateRetVoid();
    }
    /// Lets emulation go on at an instruction.
    void Leave(const Function& source, u32 pc) {
        if (pc == source.entry) {
            result.unstarted.push_back(pc);
        }
        unlifted.insert(pc);
        Return(Address(pc));
    }
    /// From here on is code the function can also be entered at, with the registers of the state.
    void Resume(u32 pc, const Slots& live) {
        auto* block = NewBlock("resume");
        b.SetInsertPoint(block);
        calls.emplace_back(Mark(), live);
        resumes.emplace_back(pc, block);
    }
    /// The same after the code left: nothing else comes here.
    void ResumeOnly(u32 pc, const Slots& live) {
        Resume(pc, live);
        path->dirty.reset();
        path->kept.reset();
        flags.reset();
    }
    Slots After(u32 pc) const {
        const auto it = usage.after_call.find(pc);
        return it == usage.after_call.end() ? ~Slots{} : it->second;
    }
    /// The code of a function that starts at a guest address, or one that returns at once.
    Value* Lookup(Value* target) {
        auto* index = b.CreateLShr(b.CreateSub(target, Load(i64, offsetof(GuestState, code_begin))), 2);
        auto* inside = b.CreateICmpULT(index, Load(i64, offsetof(GuestState, code_count)));
        auto* table = Load(ptr, offsetof(GuestState, code));
        auto* in = b.CreateSelect(inside, index, b.getInt64(0));
        auto* code = b.CreateLoad(ptr, b.CreateGEP(ptr, table, in));
        code->setMetadata(llvm::LLVMContext::MD_tbaa, state_tag);
        return code;
    }
    /// `known` is what the callee does when it is a function of the program. Registers it doesn't touch
    /// stay where they are, and ones no one reads any more aren't stored.
    void Call(Value* callee, Value* target, u32 pc, const Usage* known) {
        auto* back = Address(s64{pc} + 4);
        SetX(30, back);
        const Slots after = After(pc);
        const Slots changed = known ? known->writes : ~Slots{};
        SaveHere(known ? known->reads | (changed & after) : ProgramUsage::Passed() | after);
        Store(target, offsetof(GuestState, pc));
        b.CreateCall(type, callee, {state, b.getInt32(0)});
        auto* same = b.CreateICmpEQ(Load(i64, offsetof(GuestState, pc)), back);
        auto* next = NewBlock("back");
        auto* away = NewBlock("away");
        b.CreateCondBr(same, next, away)->setMetadata(llvm::LLVMContext::MD_prof, Likely());
        b.SetInsertPoint(away);
        SaveHere(~changed);
        b.CreateRetVoid();
        b.SetInsertPoint(next);
        RestoreHere(changed);
        if (!known || known->leaves) {
            auto* on = NewBlock("on");
            b.CreateBr(on);
            Resume(pc + 4, after);
            b.CreateBr(on);
            b.SetInsertPoint(on);
        }
    }
    void TailCall(Value* callee, Value* target, const Usage* known) {
        SaveHere(own.returns | (known ? known->reads : ProgramUsage::PassedByJump()));
        Store(target, offsetof(GuestState, pc));
        auto* call = b.CreateCall(type, callee, {state, b.getInt32(0)});
        call->setTailCallKind(llvm::CallInst::TCK_MustTail);
        b.CreateRetVoid();
    }
    llvm::MDNode* Likely() {
        return llvm::MDBuilder{context}.createBranchWeights(2000, 1);
    }
    /// Where a direct jump goes: a block of this function, or the end of it.
    llvm::BasicBlock* Destination(s64 target, u32 pc) {
        llvm::IRBuilder<>::InsertPointGuard guard{b};
        const auto it = module.InText(target) ? blocks.find(static_cast<u32>(target)) : blocks.end();
        if (it != blocks.end()) {
            path->next.push_back(it->first);
        }
        if (it != blocks.end() && target > pc) {
            return it->second;
        }
        auto* at = NewBlock("go");
        b.SetInsertPoint(at);
        auto* halted = Load(i32, offsetof(GuestState, halt));
        halted->setVolatile(true);
        auto* stop = NewBlock("stop");
        auto* go = NewBlock("on");
        b.CreateCondBr(b.CreateICmpNE(halted, b.getInt32(0)), stop, go)
            ->setMetadata(llvm::LLVMContext::MD_prof, unlikely);
        b.SetInsertPoint(stop);
        Return(Address(target));
        b.SetInsertPoint(go);
        if (it != blocks.end()) {
            b.CreateBr(it->second);
        } else if (module.InText(target) && program.Find(static_cast<u32>(target))) {
            TailCall(Declare(static_cast<u32>(target)), Address(target),
                     &usage.functions.at(static_cast<u32>(target)));
        } else {
            Return(Address(target));
        }
        return at;
    }

    void LiftBlock(const Function& source, const Block& block) {
        b.SetInsertPoint(blocks.at(block.begin));
        path = &paths.at(block.begin);
        flags.reset();
        for (u32 pc = block.begin; pc < block.end; pc += 4) {
            const u32 word = module.Word(pc);
            const Flow flow = DecodeFlow(word);
#ifdef LICHII_RECOMPILER_TEST_STOPS // Stops and goes on at many places, to test just that
            if (pc % (LICHII_RECOMPILER_TEST_STOPS * 4) == 0 && pc != source.entry &&
                std::ranges::find(resumes, pc, [](const auto& resume) { return resume.first; }) == resumes.end()) {
                Return(Address(pc));
                ResumeOnly(pc, ~Slots{});
            }
#endif
            if (flow.kind == Flow::Kind::Next) {
                if (!LiftInstruction(pc, word)) {
                    Leave(source, pc);
                    ResumeOnly(pc + 4, ~Slots{});
                }
                continue;
            }
            if (flow.kind == Flow::Kind::System) {
                Store(b.getInt32(((word >> 5) & 0xFFFF) + 1), offsetof(GuestState, system_call));
                Return(Address(s64{pc} + 4));
                ResumeOnly(pc + 4, After(pc));
                continue;
            }
            if (flow.kind == Flow::Kind::Call || flow.kind == Flow::Kind::CallReg) {
                flags.reset();
                const s64 target = s64{pc} + flow.offset;
                if (flow.kind == Flow::Kind::CallReg) {
                    auto* to = X(flow.reg);
                    Call(Lookup(to), to, pc, nullptr);
                } else if (module.InText(target) && program.Find(static_cast<u32>(target))) {
                    Call(Declare(static_cast<u32>(target)), Address(target), pc,
                         &usage.functions.at(static_cast<u32>(target)));
                } else {
                    SetX(30, Address(s64{pc} + 4));
                    Return(Address(target));
                    ResumeOnly(pc + 4, ~Slots{});
                }
                continue;
            }
            LiftEnd(source, pc, word, flow);
            return;
        }
        b.CreateBr(Destination(block.end, block.end - 4));
    }

    void LiftEnd(const Function& source, u32 pc, u32 word, const Flow& flow) {
        const s64 target = s64{pc} + flow.offset;
        const auto branch = [&](Value* condition) {
            b.CreateCondBr(condition, Destination(target, pc), Destination(s64{pc} + 4, pc));
        };
        switch (flow.kind) {
        case Flow::Kind::Jump:
            b.CreateBr(Destination(target, pc));
            break;
        case Flow::Kind::Condition:
            branch(Test(static_cast<Cond>(word & 15)));
            break;
        case Flow::Kind::Zero: {
            Value* value = X(flow.reg);
            if (word >> 31 == 0) {
                value = b.CreateTrunc(value, i32);
            }
            auto* zero = llvm::Constant::getNullValue(value->getType());
            branch((word >> 24) & 1 ? b.CreateICmpNE(value, zero) : b.CreateICmpEQ(value, zero));
            break;
        }
        case Flow::Kind::Bit: {
            const u32 bit = ((word >> 31) << 5) | ((word >> 19) & 31);
            auto* set = b.CreateICmpNE(b.CreateAnd(X(flow.reg), b.getInt64(u64{1} << bit)), b.getInt64(0));
            branch((word >> 24) & 1 ? set : b.CreateNot(set));
            break;
        }
        case Flow::Kind::Return:
            Return(X(flow.reg), own.returns);
            break;
        case Flow::Kind::JumpReg: {
            auto* to = X(flow.reg);
            if (const auto it = source.jump_tables.find(pc); it != source.jump_tables.end()) {
                auto* other = NewBlock("other");
                auto* jump = b.CreateSwitch(b.CreateSub(to, Address(0)), other,
                                            static_cast<unsigned>(it->second.size()));
                for (const u32 at : it->second) {
                    jump->addCase(b.getInt64(at), Destination(at, pc));
                }
                b.SetInsertPoint(other);
            }
            TailCall(Lookup(to), to, nullptr);
            break;
        }
        default: // Traps: emulation runs them
            Leave(source, pc);
            break;
        }
    }

    // Conditions

    Flags Parts(Value* n, Value* z, Value* c, Value* v) {
        return {.parts = {n, z, c, v}};
    }
    Value* Part(const Flags& from, int index) {
        if (from.from == Flags::From::Parts) {
            return from.parts[index];
        }
        static constexpr std::array conditions{Cond::MI, Cond::EQ, Cond::CS, Cond::VS};
        return Test(from, conditions[index]);
    }
    Value* Test(Cond condition) {
        if (!flags) {
            std::array<Value*, 4> parts;
            for (u32 i = 0; i < 4; ++i) {
                parts[i] = b.CreateTrunc(Get(SlotFlags + i), i1);
            }
            flags = Flags{.parts = parts};
        }
        return Test(*flags, condition);
    }
    Value* Test(const Flags& from, Cond condition) {
        if (condition == Cond::AL || condition == Cond::NV) {
            return b.getTrue();
        }
        const auto index = static_cast<size_t>(condition);
        if (from.from == Flags::From::Float) {
            static constexpr std::array predicates{
                Pred::FCMP_OEQ, Pred::FCMP_UNE, Pred::FCMP_UGE, Pred::FCMP_OLT, Pred::FCMP_OLT,
                Pred::FCMP_UGE, Pred::FCMP_UNO, Pred::FCMP_ORD, Pred::FCMP_UGT, Pred::FCMP_OLE,
                Pred::FCMP_OGE, Pred::FCMP_ULT, Pred::FCMP_OGT, Pred::FCMP_ULE};
            return b.CreateFCmp(predicates[index], from.a, from.b);
        }
        if (from.from == Flags::From::Sub) {
            static constexpr std::array predicates{
                Pred::ICMP_EQ,  Pred::ICMP_NE,  Pred::ICMP_UGE, Pred::ICMP_ULT, Pred::BAD_ICMP_PREDICATE,
                Pred::BAD_ICMP_PREDICATE, Pred::BAD_ICMP_PREDICATE, Pred::BAD_ICMP_PREDICATE,
                Pred::ICMP_UGT, Pred::ICMP_ULE, Pred::ICMP_SGE, Pred::ICMP_SLT, Pred::ICMP_SGT,
                Pred::ICMP_SLE};
            if (predicates[index] != Pred::BAD_ICMP_PREDICATE) {
                return b.CreateICmp(predicates[index], from.a, from.b);
            }
            Value* set;
            if (condition == Cond::MI || condition == Cond::PL) {
                set = Negative(b.CreateSub(from.a, from.b));
            } else {
                set = b.CreateExtractValue(b.CreateBinaryIntrinsic(In::ssub_with_overflow, from.a, from.b), 1);
            }
            return index & 1 ? b.CreateNot(set) : set;
        }
        const auto& [n, z, c, v] = from.parts;
        Value* set{};
        switch (index & ~size_t{1}) {
        case 0: set = z; break;
        case 2: set = c; break;
        case 4: set = n; break;
        case 6: set = v; break;
        case 8: set = b.CreateAnd(c, b.CreateNot(z)); break;
        case 10: set = b.CreateICmpEQ(n, v); break;
        default: set = b.CreateAnd(b.CreateICmpEQ(n, v), b.CreateNot(z)); break;
        }
        return index & 1 ? b.CreateNot(set) : set;
    }
    Value* Negative(Value* value) {
        return b.CreateICmpSLT(value, llvm::Constant::getNullValue(value->getType()));
    }
    Value* IsZero(Value* value) {
        return b.CreateICmpEQ(value, llvm::Constant::getNullValue(value->getType()));
    }
    Flags FlagsOf(const IR::Inst& inst) {
        switch (inst.GetOpcode()) {
        case Opcode::FPCompare32:
        case Opcode::FPCompare64:
            return {.from = Flags::From::Float, .a = Float(inst, 0), .b = Float(inst, 1)};
        case Opcode::Add32:
        case Opcode::Add64:
        case Opcode::Sub32:
        case Opcode::Sub64: {
            auto* l = Arg(inst, 0);
            auto* r = Arg(inst, 1);
            auto* carry = Arg(inst, 2);
            const bool sub = inst.GetOpcode() == Opcode::Sub32 || inst.GetOpcode() == Opcode::Sub64;
            if (sub && carry == b.getTrue()) {
                return {.from = Flags::From::Sub, .a = l, .b = r};
            }
            if (sub) {
                r = b.CreateNot(r);
            }
            auto* value = values.at(&inst);
            auto* first = b.CreateAdd(l, r);
            auto* c = b.CreateOr(b.CreateICmpULT(first, l), b.CreateICmpULT(value, first));
            auto* v = Negative(b.CreateAnd(b.CreateXor(l, value), b.CreateXor(r, value)));
            return Parts(Negative(value), IsZero(value), c, v);
        }
        case Opcode::NZCVFromPackedFlags: {
            auto* packed = Arg(inst, 0);
            const auto bit = [&](u32 at) {
                return b.CreateICmpNE(b.CreateAnd(packed, b.getInt32(1u << at)), b.getInt32(0));
            };
            return Parts(bit(31), bit(30), bit(29), bit(28));
        }
        case Opcode::ConditionalSelectNZCV: {
            auto* condition = Test(inst.GetArg(0).GetCond());
            const Flags yes = FlagsOf(*inst.GetArg(1).GetInstRecursive());
            const Flags no = FlagsOf(*inst.GetArg(2).GetInstRecursive());
            std::array<Value*, 4> parts;
            for (int i = 0; i < 4; ++i) {
                parts[i] = b.CreateSelect(condition, Part(yes, i), Part(no, i));
            }
            return {.parts = parts};
        }
        case Opcode::GetNZCVFromOp:
        case Opcode::GetNZFromOp:
            return FlagsOf(*inst.GetArg(0).GetInstRecursive());
        default: {
            auto* value = values.at(&inst);
            return Parts(Negative(value), IsZero(value), b.getFalse(), b.getFalse());
        }
        }
    }

    // Values

    Value* Arg(const IR::Inst& inst, size_t index) {
        const IR::Value value = inst.GetArg(index);
        if (!value.IsImmediate()) {
            return values.at(value.GetInstRecursive());
        }
        switch (value.GetType()) {
        case IR::Type::U1:
            return b.getInt1(value.GetU1());
        case IR::Type::U8:
            return b.getInt8(value.GetU8());
        case IR::Type::U16:
            return b.getInt16(value.GetU16());
        case IR::Type::U32:
            return b.getInt32(value.GetU32());
        default:
            return b.getInt64(value.GetU64());
        }
    }
    static u64 Number(const IR::Inst& inst, size_t index) {
        return inst.GetArg(index).GetImmediateAsU64();
    }
    llvm::Type* IntType(unsigned bits) {
        return b.getIntNTy(bits);
    }
    llvm::FixedVectorType* IntVector(unsigned bits, unsigned total = 128) {
        return llvm::FixedVectorType::get(IntType(bits), total / bits);
    }
    llvm::FixedVectorType* FloatVector(unsigned bits) {
        return llvm::FixedVectorType::get(bits == 32 ? f32 : f64, 128 / bits);
    }
    Value* Lanes(const IR::Inst& inst, size_t index, unsigned bits) {
        return b.CreateBitCast(Arg(inst, index), IntVector(bits));
    }
    Value* FloatLanes(const IR::Inst& inst, size_t index, unsigned bits) {
        return b.CreateBitCast(Arg(inst, index), FloatVector(bits));
    }
    Value* Float(const IR::Inst& inst, size_t index) {
        auto* value = Arg(inst, index);
        return b.CreateBitCast(value, value->getType()->isIntegerTy(32) ? f32 : f64);
    }
    Value* Bits(Value* value) {
        return b.CreateBitCast(value, value->getType()->isFloatTy() ? i32 : static_cast<llvm::Type*>(i64));
    }
    Value* Quad(Value* value) {
        return b.CreateBitCast(value, quad);
    }
    Value* Zero(Value* like) {
        return llvm::Constant::getNullValue(like->getType());
    }
    Value* ZeroUpper(Value* value) {
        return b.CreateInsertElement(Quad(value), b.getInt64(0), u64{1});
    }
    /// Lanes chosen by a function of the place, from a vector and a second one after it.
    template <typename Fn>
    Value* Pick(Value* l, Value* r, unsigned count, Fn&& from) {
        llvm::SmallVector<int, 16> mask;
        for (unsigned i = 0; i < count; ++i) {
            mask.push_back(static_cast<int>(from(i)));
        }
        return b.CreateShuffleVector(l, r, mask);
    }
    Value* LowHalf(Value* value) {
        const unsigned count = llvm::cast<llvm::FixedVectorType>(value->getType())->getNumElements();
        return Pick(value, Zero(value), count / 2, [](unsigned i) { return i; });
    }
    Value* WithZeroHalf(Value* value) {
        const unsigned count = llvm::cast<llvm::FixedVectorType>(value->getType())->getNumElements();
        return Quad(Pick(value, Zero(value), count * 2, [](unsigned i) { return i; }));
    }
    Value* Extend(Value* value, unsigned bits, bool is_signed) {
        auto* to = value->getType()->getWithNewBitWidth(bits);
        return is_signed ? b.CreateSExt(value, to) : b.CreateZExt(value, to);
    }

    // Memory

    Value* Pointer(const IR::Inst& inst, size_t index = 1) {
        return b.CreateGEP(i8, memory, Arg(inst, index));
    }
    static bool Ordered(const IR::Inst& inst, size_t index) {
        switch (inst.GetArg(index).GetAccType()) {
        case IR::AccType::ATOMIC:
        case IR::AccType::ORDERED:
        case IR::AccType::ORDEREDRW:
        case IR::AccType::LIMITEDORDERED:
            return true;
        default:
            return false;
        }
    }
    Value* ReadMemory(const IR::Inst& inst, llvm::Type* as) {
        auto* load = b.CreateAlignedLoad(as, Pointer(inst), llvm::Align{1});
        load->setMetadata(llvm::LLVMContext::MD_tbaa, guest_tag);
        if (Ordered(inst, 2)) { // x86 loads are acquiring: only the compiler has to keep the order
            load->setVolatile(true);
            b.CreateFence(llvm::AtomicOrdering::Acquire, llvm::SyncScope::SingleThread);
        }
        return load;
    }
    void WriteMemory(const IR::Inst& inst) {
        const bool ordered = Ordered(inst, 3);
        if (ordered) {
            b.CreateFence(llvm::AtomicOrdering::Release, llvm::SyncScope::SingleThread);
        }
        auto* store = b.CreateAlignedStore(Arg(inst, 2), Pointer(inst), llvm::Align{1});
        store->setMetadata(llvm::LLVMContext::MD_tbaa, guest_tag);
        store->setVolatile(ordered);
        if (ordered) { // A later ordered load must not pass it
            b.CreateFence(llvm::AtomicOrdering::SequentiallyConsistent);
        }
    }
    Value* ReadExclusive(const IR::Inst& inst, unsigned bits) {
        auto* load = b.CreateAlignedLoad(IntType(bits), Pointer(inst), llvm::Align{bits / 8});
        load->setAtomic(llvm::AtomicOrdering::SequentiallyConsistent);
        Store(Arg(inst, 1), offsetof(GuestState, exclusive_address));
        Store(load, offsetof(GuestState, exclusive_value));
        return bits == 128 ? b.CreateBitCast(load, quad) : load;
    }
    Value* WriteExclusive(const IR::Inst& inst, unsigned bits) {
        auto* address = Arg(inst, 1);
        auto* mine = b.CreateICmpEQ(Load(i64, offsetof(GuestState, exclusive_address)), address);
        auto* before = b.GetInsertBlock();
        auto* attempt = NewBlock("exclusive");
        auto* done = NewBlock("exclusive_done");
        b.CreateCondBr(mine, attempt, done);
        b.SetInsertPoint(attempt);
        auto* expected = Load(IntType(bits), offsetof(GuestState, exclusive_value));
        auto* value = b.CreateBitCast(Arg(inst, 2), IntType(bits));
        auto* swap = b.CreateAtomicCmpXchg(b.CreateGEP(i8, memory, address), expected, value,
                                           llvm::Align{bits / 8},
                                           llvm::AtomicOrdering::SequentiallyConsistent,
                                           llvm::AtomicOrdering::SequentiallyConsistent);
        auto* failed = b.CreateZExt(b.CreateNot(b.CreateExtractValue(swap, 1)), i32);
        b.CreateBr(done);
        b.SetInsertPoint(done);
        auto* status = b.CreatePHI(i32, 2);
        status->addIncoming(b.getInt32(1), before);
        status->addIncoming(failed, attempt);
        Store(b.getInt64(~u64{0}), offsetof(GuestState, exclusive_address));
        return status;
    }
    Value* Atomic(const IR::Inst& inst, llvm::AtomicRMWInst::BinOp op, unsigned bits) {
        return b.CreateAtomicRMW(op, Pointer(inst), Arg(inst, 2), llvm::Align{bits / 8},
                                 llvm::AtomicOrdering::SequentiallyConsistent);
    }
    Value* CompareAndSwap(const IR::Inst& inst, unsigned bits) {
        return b.CreateExtractValue(
            b.CreateAtomicCmpXchg(Pointer(inst), Arg(inst, 2), Arg(inst, 3), llvm::Align{bits / 8},
                                  llvm::AtomicOrdering::SequentiallyConsistent,
                                  llvm::AtomicOrdering::SequentiallyConsistent),
            0);
    }

    // Shifts

    /// A shift whose amount may be as large as the value or larger.
    Value* Shift(const IR::Inst& inst, llvm::Instruction::BinaryOps op, bool masked) {
        auto* value = Arg(inst, 0);
        const unsigned bits = value->getType()->getIntegerBitWidth();
        auto* amount = b.CreateZExtOrTrunc(Arg(inst, 1), value->getType());
        auto* most = llvm::ConstantInt::get(value->getType(), bits - 1);
        if (masked) {
            return b.CreateBinOp(op, value, b.CreateAnd(amount, most));
        }
        auto* fits = b.CreateICmpULE(amount, most);
        if (op == llvm::Instruction::AShr) {
            return b.CreateAShr(value, b.CreateSelect(fits, amount, most));
        }
        return b.CreateSelect(fits, b.CreateBinOp(op, value, b.CreateAnd(amount, most)), Zero(value));
    }
    Value* Rotate(const IR::Inst& inst) {
        auto* value = Arg(inst, 0);
        return b.CreateIntrinsic(In::fshr, {value->getType()},
                                 {value, value, b.CreateZExtOrTrunc(Arg(inst, 1), value->getType())});
    }
    Value* VectorShift(const IR::Inst& inst, unsigned bits, llvm::Instruction::BinaryOps op) {
        auto* value = Lanes(inst, 0, bits);
        u64 amount = Number(inst, 1);
        if (amount >= bits) {
            if (op != llvm::Instruction::AShr) {
                return Quad(Zero(value));
            }
            amount = bits - 1;
        }
        return Quad(b.CreateBinOp(op, value, llvm::ConstantInt::get(value->getType(), amount)));
    }
    /// Each lane by the signed low byte of the other's: left, or right when it is negative.
    Value* VectorVariableShift(const IR::Inst& inst, unsigned bits, bool is_signed) {
        auto* value = Lanes(inst, 0, bits);
        auto* as = value->getType();
        auto* amount = b.CreateSExt(b.CreateTrunc(Lanes(inst, 1, bits), as->getWithNewBitWidth(8)), as);
        auto* most = llvm::ConstantInt::get(as, bits - 1);
        auto* left_fits = b.CreateICmpULE(amount, most);
        auto* left = b.CreateSelect(left_fits, b.CreateShl(value, b.CreateAnd(amount, most)), Zero(value));
        auto* down = b.CreateNeg(amount);
        auto* right_fits = b.CreateICmpULE(down, most);
        auto* right = is_signed
                          ? b.CreateAShr(value, b.CreateSelect(right_fits, down, most))
                          : b.CreateSelect(right_fits, b.CreateLShr(value, b.CreateAnd(down, most)), Zero(value));
        return Quad(b.CreateSelect(Negative(amount), right, left));
    }

    // Floating point

    Value* Round(Value* value, RoundingMode mode) {
        ID id = In::roundeven;
        switch (mode) {
        case RoundingMode::TowardsPlusInfinity: id = In::ceil; break;
        case RoundingMode::TowardsMinusInfinity: id = In::floor; break;
        case RoundingMode::TowardsZero: id = In::trunc; break;
        case RoundingMode::ToNearest_TieAwayFromZero: id = In::round; break;
        default: break;
        }
        return b.CreateUnaryIntrinsic(id, value);
    }
    Value* Scale(Value* value, u64 fraction_bits, bool up) {
        if (fraction_bits == 0) {
            return value;
        }
        const double scale = up ? static_cast<double>(u64{1} << (fraction_bits / 2)) *
                                      static_cast<double>(u64{1} << (fraction_bits - fraction_bits / 2))
                                : 1.0 / (static_cast<double>(u64{1} << (fraction_bits / 2)) *
                                         static_cast<double>(u64{1} << (fraction_bits - fraction_bits / 2)));
        return b.CreateFMul(value, llvm::ConstantFP::get(value->getType(), scale));
    }
    Value* ToFixed(Value* value, llvm::Type* as, u64 fraction_bits, RoundingMode mode, bool is_signed) {
        value = Scale(value, fraction_bits, true);
        if (mode != RoundingMode::TowardsZero) {
            value = Round(value, mode);
        }
        return b.CreateIntrinsic(is_signed ? In::fptosi_sat : In::fptoui_sat, {as, value->getType()}, {value});
    }
    Value* ToFixed(const IR::Inst& inst, unsigned bits, bool is_signed) {
        return ToFixed(Float(inst, 0), IntType(bits), Number(inst, 1),
                       static_cast<RoundingMode>(Number(inst, 2)), is_signed);
    }
    Value* FromFixed(const IR::Inst& inst, llvm::Type* as, bool is_signed) {
        auto* value = Arg(inst, 0);
        return Bits(Scale(is_signed ? b.CreateSIToFP(value, as) : b.CreateUIToFP(value, as), Number(inst, 1), false));
    }
    Value* Larger(Value* l, Value* r, bool max) {
        return b.CreateSelect(max ? b.CreateFCmpOGT(l, r) : b.CreateFCmpOLT(l, r), l, r);
    }
    /// The number when only one side is none
    Value* LargerNumber(Value* l, Value* r, bool max) {
        return b.CreateBinaryIntrinsic(max ? In::maxnum : In::minnum, l, r);
    }
    Value* MulAdd(Value* addend, Value* l, Value* r) {
        return b.CreateIntrinsic(In::fma, {l->getType()}, {l, r, addend});
    }
    template <typename Fn>
    Value* Floats(const IR::Inst& inst, unsigned bits, Fn&& make) {
        return Quad(make(FloatLanes(inst, 0, bits), FloatLanes(inst, 1, bits)));
    }
    Value* FloatTest(const IR::Inst& inst, unsigned bits, Pred predicate) {
        auto* test = b.CreateFCmp(predicate, FloatLanes(inst, 0, bits), FloatLanes(inst, 1, bits));
        return Quad(b.CreateSExt(test, IntVector(bits)));
    }

    // Instructions

    bool LiftInstruction(u32 pc, u32 word) {
        const u32 rd = word & 31;
        if (IsAdr(word) || IsAdrp(word)) {
            SetX(rd, Address(AdrTarget(word, pc)));
            return true;
        }
        if (IsLoadLiteral(word)) {
            const s64 at = s64{pc} + SignExtend((word >> 5) & 0x7FFFF, 19) * 4;
            const bool vector = ((word >> 26) & 1) != 0;
            const u32 size = word >> 30;
            if (!vector && size == 3) {
                return true;
            }
            auto* as = vector ? IntType(32u << size) : size == 1 ? i64 : static_cast<llvm::Type*>(i32);
            auto* load = b.CreateAlignedLoad(as, b.CreateGEP(i8, memory, Address(at)), llvm::Align{1});
            load->setMetadata(llvm::LLVMContext::MD_tbaa, guest_tag);
            if (vector) {
                Set(SlotQ + rd, Quad(b.CreateZExt(load, IntType(128))));
            } else {
                SetX(rd, size == 2 ? b.CreateSExt(load, i64) : b.CreateZExt(load, i64));
            }
            return true;
        }
        if ((word & 0xFFFFF01F) == 0xD503201F) { // Hints: YIELD and WFE only save power
            return true;
        }
        if ((word & 0x3F208C00) == 0x38200000) {
            LiftAtomic(word);
            return true;
        }
        const A64::LocationDescriptor location{pc, Dynarmic::FP::FPCR{0}};
        IR::Block block{location};
        A64::TranslateSingleInstruction(block, location, word);
        values.clear();
        pending.emplace();
        for (const auto& inst : block.Instructions()) {
            missing = false;
            values[&inst] = LiftOperation(inst);
            if (missing) { // Nothing of it is done but reads: emulation starts at this instruction
                ++result.emulated[fmt::format("{} ({:08x})", IR::GetNameOf(inst.GetOpcode()), word)];
                pending.reset();
                return false;
            }
        }
        const auto writes = std::move(*pending);
        pending.reset();
        for (const auto& [slot, value] : writes) {
            Set(slot, value);
        }
        return true;
    }

    /// LDADD, LDCLR, LDEOR, LDSET, LDSMAX, LDSMIN, LDUMAX and LDUMIN: Dynarmic makes most of them loops.
    void LiftAtomic(u32 word) {
        using Rmw = llvm::AtomicRMWInst;
        static constexpr std::array operations{Rmw::Add, Rmw::And, Rmw::Xor, Rmw::Or,
                                               Rmw::Max, Rmw::Min, Rmw::UMax, Rmw::UMin};
        const unsigned bits = 8u << (word >> 30);
        const u32 operation = (word >> 12) & 7;
        const u32 rn = (word >> 5) & 31;
        auto* value = b.CreateTrunc(X((word >> 16) & 31), IntType(bits));
        if (operation == 1) {
            value = b.CreateNot(value);
        }
        auto* old = b.CreateAtomicRMW(operations[operation], b.CreateGEP(i8, memory, Get(rn)), value,
                                      llvm::Align{bits / 8}, llvm::AtomicOrdering::SequentiallyConsistent);
        SetX(word & 31, b.CreateZExt(old, i64));
    }

    Value* LiftOperation(const IR::Inst& inst);
    Value* LiftVector(const IR::Inst& inst);
    Value* LiftFloat(const IR::Inst& inst);

    llvm::Module& out;
    const Module& module;
    const Program& program;
    const ProgramUsage& usage;
    CompileResult& result;
    Usage own;
    llvm::LLVMContext& context;
    llvm::IRBuilder<> b;
    llvm::Type *i1, *i8;
    llvm::IntegerType *i32, *i64;
    llvm::Type *f32, *f64;
    llvm::FixedVectorType* quad;
    llvm::Type* ptr;
    llvm::FunctionType* type;
    llvm::Constant* base;
    llvm::MDNode *state_tag, *guest_tag, *unlikely;

    llvm::Function* function{};
    llvm::BasicBlock* entry{};
    llvm::Instruction* slots_end{};
    Value* state{};
    Value* memory{};
    std::map<u32, llvm::BasicBlock*> blocks;
    std::map<u32, llvm::AllocaInst*> slots;
    std::vector<std::pair<llvm::Instruction*, Slots>> calls;
    std::vector<std::pair<u32, llvm::BasicBlock*>> resumes;
    std::set<u32> unlifted; ///< Instructions left to emulation
    std::map<u32, Path> paths;
    Path* path{};
    std::unordered_map<const IR::Inst*, Value*> values;
    std::optional<Flags> flags;
    std::optional<std::map<u32, Value*>> pending; ///< Writes of the instruction being lifted
    bool missing{};
};

#include "recompiler/operations.inc"

} // Anonymous namespace

CompileResult Compile(const Module& module, const Program& program, const ProgramUsage& usage,
                      std::span<const Function* const> functions, bool print) {
    static const bool ready = [] {
        LLVMInitializeX86TargetInfo();
        LLVMInitializeX86Target();
        LLVMInitializeX86TargetMC();
        LLVMInitializeX86AsmPrinter();
        return true;
    }();
    static_cast<void>(ready);
    CompileResult result;
    llvm::LLVMContext context;
    llvm::Module out{module.name, context};
    const llvm::Triple triple{"x86_64-unknown-linux-gnu"};
    out.setTargetTriple(triple);
    const auto* target = llvm::TargetRegistry::lookupTarget(triple, result.error);
    if (!target) {
        return result;
    }
    const std::unique_ptr<llvm::TargetMachine> machine{
        target->createTargetMachine(triple, "x86-64-v3", "+cx16", {}, llvm::Reloc::PIC_)};
    out.setDataLayout(machine->createDataLayout());

    Lifter lifter{out, module, program, usage, result};
    for (const Function* function : functions) {
        lifter.Lift(*function);
    }
    llvm::raw_string_ostream error{result.error};
    if (llvm::verifyModule(out, &error)) {
        return result;
    }
    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager function_analyses;
    llvm::CGSCCAnalysisManager groups;
    llvm::ModuleAnalysisManager modules;
    llvm::PassBuilder passes{machine.get()};
    passes.registerModuleAnalyses(modules);
    passes.registerCGSCCAnalyses(groups);
    passes.registerFunctionAnalyses(function_analyses);
    passes.registerLoopAnalyses(loops);
    passes.crossRegisterProxies(loops, function_analyses, groups, modules);
    passes.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O2).run(out, modules);
    if (print) {
        out.print(llvm::errs(), nullptr);
    }
    llvm::SmallVector<char, 0> object;
    llvm::raw_svector_ostream stream{object};
    llvm::legacy::PassManager emit;
    if (machine->addPassesToEmitFile(emit, stream, nullptr, llvm::CodeGenFileType::ObjectFile)) {
        result.error = "no object writer";
        return result;
    }
    emit.run(out);
    result.object.assign(object.begin(), object.end());
    return result;
}

} // namespace Recompiler
