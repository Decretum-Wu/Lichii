// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

// Eden's Xbyak configuration (its hash maps): every translation unit must see the same one.
#include "common/x64/xbyak.h"

#include "video_core/macro_turing.h"

namespace Tegra {

// x86-64 code for the TU104/GA10x MME: every instruction of the uploaded macro memory compiled
// once (each a block that falls through to the next one, branches and loops through a jump
// table), with the semantics of TuringMacroInterpreter::Execute. Title 1 calls macros ~1.3
// million times a second; the interpreter and the macro memo's lookups were ~10% of its GPU
// thread. Emits (method writes) and register reads call back into C++.
class TuringMacroJit {
public:
    using Word = std::uint32_t;
    using Result = TuringMacroInterpreter::Result;

    enum class EmitResult { Rejected, Accepted, FifoChanged };

    struct State {
        std::array<Word, 24> regs;
        // Contiguous 32-byte zeroed run for ExecuteRawPrepared.
        Word carry;
        Word method;
        Word increment;
        Word loop_count;
        Word loop_start;
        Word loop_end;
        Word consumed;
        std::uint8_t end_next;
        std::uint8_t stopped;
        std::uint8_t cancel_end;
        std::uint8_t pad;
        Word next_pc;
        Word steps;
        Word start;
        Word params_size;
        Word fail_pc;
        Word last_pc;
        Word scratch_x;
        Word scratch_y;
        const Word* params;
        Word* dram;
        void* user;
        bool (*emit)(State*, Word method, Word value);
        Word (*read)(State*, Word address);
        const std::vector<Word>* fifo;
        const Word* fast_regs;
        const Word* fast_shadow;
        const std::uint8_t* fast_skip_mask;
        const std::uint8_t* fast_read_mask;
        Word fast_regs_limit;
        Word control_method;
        // Optional inline fast_state write path (front-thread Maxwell3D macros).
        // `inline_state` points to GpuSplit::InlineStateBlock (count@0, break@4, breaks@8,
        // anywhere@9, flags@16, writes@48). `fast_state_table` encodes dirty0@0..7, dirty1@8..15,
        // fast_state@24, break@25, keep_coal@26, can_skip@27.
        Word* fast_regs_w;
        Word* fast_shadow_w;
        const Word* fast_state_table;
        void* inline_state;
        std::uint8_t* instance_coalesce_ready;
        std::uint8_t* sink_pending;
        Word state_cap;
        std::uint8_t fast_state_anywhere;
    };

    struct FastAccess {
        const Word* regs{};
        const Word* shadow{};
        const std::uint8_t* skip_mask{};
        const std::uint8_t* read_mask{};
        Word regs_limit{};
        Word control_method{~0U};
    };

    enum Error : Word {
        None = 0,
        FifoUnderflow,
        InvalidSource,
        InvalidDestination,
        UnsupportedExtended,
        InvalidMerge,
        InvalidLoop,
        DataRamReadOutOfBounds,
        DataRamWriteOutOfBounds,
        InvalidOutput,
        UnsupportedEmit,
        OutsideCode,
        StepLimit,
    };

    static std::string_view ErrorText(Word error) {
        constexpr std::array<std::string_view, 13> texts{
            "",
            "parameter FIFO underflow",
            "invalid source register",
            "invalid destination register",
            "unsupported extended operation",
            "invalid merge destination",
            "invalid loop",
            "data RAM read out of bounds",
            "data RAM write out of bounds",
            "invalid output selector",
            "unsupported emitted method",
            "instruction outside uploaded RAM",
            "instruction limit exceeded",
        };
        return error < texts.size() ? texts[error] : "unknown";
    }

    /// Compiles `code` (3 words per instruction) when it differs from what was compiled.
    void Prepare(std::span<const Word> code, std::uint64_t generation, bool trace_pc = false) {
        auto& [program, compiled_generation] = programs[trace_pc];
        if (program && generation == compiled_generation) {
            return;
        }
        program = std::make_unique<Program>(code, trace_pc);
        compiled_generation = generation;
    }

    template <typename Read, typename Emit>
    Result Execute(Word start, std::vector<Word>& parameters, std::span<Word> data_ram, Read read,
                   Emit emit, Word* last_pc = nullptr) {
        return Execute(start, parameters, data_ram, std::move(read), std::move(emit), last_pc,
                       FastAccess{});
    }

    template <typename Read, typename Emit>
    Result Execute(Word start, std::vector<Word>& parameters, std::span<Word> data_ram, Read read,
                   Emit emit, Word* last_pc, const FastAccess& fast) {
        return Execute(start, std::span<const Word>{parameters}, parameters, data_ram,
                       std::move(read), std::move(emit), last_pc, fast);
    }

    /// Fast entry reusing a caller-owned `State` whose invariant fields (dram, fifo, fast_regs,
    /// fast_read_mask, fast_regs_limit, control_method, user, emit, read) are already populated.
    /// Zeroes only the registers that can be read before being written starting from `start`.
    Result ExecuteRawPrepared(State& state, Word start, std::span<const Word> initial_params) {
        const auto& prog = *programs[0].program;
        if (start < prog.live_in_regs.size()) [[likely]] {
            for (Word mask = prog.live_in_regs[start]; mask != 0; mask &= mask - 1) {
                state.regs[static_cast<size_t>(std::countr_zero(mask))] = 0;
            }
        }
        static_assert(offsetof(State, next_pc) - offsetof(State, carry) == 32);
        std::memset(&state.carry, 0, 32);
        state.start = start;
        state.steps = 1000000;
        state.params = initial_params.data();
        state.params_size = static_cast<Word>(initial_params.size());
        const Word error = prog.entry(&state);
        if (error == None) [[likely]] {
            return {true, 0, state.consumed, {}};
        }
        return {false, 0, state.consumed, ErrorText(error)};
    }

    Result ExecuteRaw(Word start, std::span<const Word> initial_params, std::vector<Word>& fifo,
                      std::span<Word> data_ram, void* user,
                      bool (*emit_fn)(State*, Word, Word), Word (*read_fn)(State*, Word),
                      const FastAccess& fast) {
        State state;
        std::memset(state.regs.data(), 0, sizeof(state.regs));
        state.carry = state.method = state.increment = 0;
        state.loop_count = state.loop_start = state.loop_end = 0;
        state.consumed = 0;
        state.fail_pc = 0;
        state.last_pc = ~0U;
        state.end_next = state.stopped = state.cancel_end = 0;
        state.start = start;
        state.steps = 1000000;
        state.params = initial_params.data();
        state.params_size = static_cast<Word>(initial_params.size());
        state.dram = data_ram.data();
        state.fifo = &fifo;
        state.fast_regs = fast.regs;
        state.fast_shadow = fast.shadow;
        state.fast_skip_mask = fast.skip_mask;
        state.fast_read_mask = fast.read_mask;
        state.fast_regs_limit = fast.regs_limit;
        state.control_method = fast.control_method;
        state.fast_state_table = nullptr;
        state.user = user;
        state.emit = emit_fn;
        state.read = read_fn;
        const Word error = programs[0].program->entry(&state);
        if (error == None) {
            return {true, state.fail_pc, state.consumed, {}};
        }
        return {false, state.fail_pc, state.consumed, ErrorText(error)};
    }

    template <typename Read, typename Emit>
    Result Execute(Word start, std::span<const Word> initial_params, std::vector<Word>& fifo,
                   std::span<Word> data_ram, Read read, Emit emit, Word* last_pc,
                   const FastAccess& fast) {
        State state;
        // Direct zero loop avoids MSVC STL's non-inlined _Is_all_bits_zero/memset under /Ob1.
        for (Word& r : state.regs) {
            r = 0;
        }
        state.carry = state.method = state.increment = 0;
        state.loop_count = state.loop_start = state.loop_end = 0;
        state.consumed = 0;
        state.fail_pc = 0;
        state.last_pc = ~0U;
        state.end_next = state.stopped = state.cancel_end = 0;
        state.start = start;
        state.steps = 1000000;
        state.params = initial_params.data();
        state.params_size = static_cast<Word>(initial_params.size());
        state.dram = data_ram.data();
        state.fifo = &fifo;
        state.fast_regs = fast.regs;
        state.fast_shadow = fast.shadow;
        state.fast_skip_mask = fast.skip_mask;
        state.fast_read_mask = fast.read_mask;
        state.fast_regs_limit = fast.regs_limit;
        state.control_method = fast.control_method;
        state.fast_state_table = nullptr;
        Thunks<Read, Emit> thunks{read, emit};
        state.user = &thunks;
        state.emit = &Thunks<Read, Emit>::CallEmit;
        state.read = &Thunks<Read, Emit>::CallRead;
        const Word error = programs[last_pc != nullptr].program->entry(&state);
        if (last_pc != nullptr) {
            *last_pc = state.last_pc;
        }
        if (error == None) {
            return {true, state.fail_pc, state.consumed, {}};
        }
        return {false, state.fail_pc, state.consumed, ErrorText(error)};
    }

private:
    template <typename Read, typename Emit>
    struct Thunks {
        Read& read;
        Emit& emit;
        static bool CallEmit(State* state, Word method, Word value) {
            auto result = static_cast<Thunks*>(state->user)->emit(method, value);
            if (method == state->control_method) [[unlikely]] {
                // Shadow RAM control changed mid-macro: fall back to C++ for remaining emits.
                state->fast_skip_mask = nullptr;
                state->fast_shadow = nullptr;
            }
            if constexpr (std::is_same_v<decltype(result), EmitResult>) {
                if (result != EmitResult::FifoChanged) [[likely]] {
                    return result == EmitResult::Accepted;
                }
            }
            state->params = state->fifo->data();
            state->params_size = static_cast<Word>(state->fifo->size());
            if constexpr (std::is_same_v<decltype(result), EmitResult>) {
                return true;
            } else {
                return result;
            }
        }
        static Word CallRead(State* state, Word address) {
            return static_cast<Thunks*>(state->user)->read(address);
        }
    };

    struct Program : Xbyak::CodeGenerator {
        explicit Program(std::span<const Word> code, bool trace_pc_)
            : Xbyak::CodeGenerator(1 << 20, Xbyak::AutoGrow), trace_pc{trace_pc_} {
            Generate(code);
            ready();
            entry = getCode<Word (*)(State*)>();
        }

        Word (*entry)(State*) = nullptr;
        /// Per-PC bitmask of MME regs (0..23) that may be read before being unconditionally written.
        std::vector<Word> live_in_regs;

    private:
        using Decoded = TuringMacroInterpreter::Decoded;
#ifdef _WIN32
        const Xbyak::Reg64 arg0 = rcx, arg1 = rdx, arg2 = r8;
#else
        const Xbyak::Reg64 arg0 = rdi, arg1 = rsi, arg2 = rdx;
#endif
        // rbx: State*; r12d/r13d: the instruction's FIFO loads; r14d/r15d: its ALU results.
        const Xbyak::Reg64 st = rbx;

        static constexpr std::size_t RegOffset(Word reg) {
            return offsetof(State, regs) + reg * sizeof(Word);
        }

        void Generate(std::span<const Word> code) {
            const Word count = static_cast<Word>(code.size() / 3);
            labels.resize(count);
            std::vector<Decoded> decoded(count);
            for (Word pc = 0; pc < count; ++pc) {
                decoded[pc] = TuringMacroInterpreter::Decode(
                    {code[pc * 3 + 2], code[pc * 3 + 1], code[pc * 3]});
            }
            Analyze(decoded);
            push(rbx); push(rbp); push(r12); push(r13); push(r14); push(r15);
            sub(rsp, 40);
            mov(st, arg0);
            mov(rbp, qword[st + offsetof(State, params)]);
            mov(eax, dword[st + offsetof(State, start)]);
            cmp(eax, count);
            jae(fail_outside, T_NEAR);
            lea(rcx, ptr[rip + table]);
            jmp(ptr[rcx + rax * 8]);

            for (Word pc = 0; pc < count; ++pc) {
                L(labels[pc]);
                if (trace_pc) {
                    mov(dword[st + offsetof(State, last_pc)], pc);
                }
                Instruction(pc, count, decoded[pc]);
            }

            // Dispatch on eax (the next pc). Every backward edge comes through here, so the
            // instruction limit is counted here.
            L(dispatch);
            sub(dword[st + offsetof(State, steps)], 1);
            jz(fail_steps, T_NEAR);
            cmp(eax, count);
            jae(fail_outside, T_NEAR);
            lea(rcx, ptr[rip + table]);
            jmp(ptr[rcx + rax * 8]);

            L(success);
            xor_(eax, eax);
            L(leave);
            add(rsp, 40);
            pop(r15); pop(r14); pop(r13); pop(r12); pop(rbp); pop(rbx);
            ret();

            // Shared register-emit helper: arg1 = method, arg2 = value; returns al = ok (1/0).
            L(emit_stub);
            {
                Xbyak::Label fallback_skip, do_fast_state, slow_emit, done_ok, no_break, keep_coal,
                    no_any;
                // Combined hot path when fast_state_table is armed: one 32-bit table lookup gives
                // can_skip (bit 27), fast_state (bit 24), break (bit 25), keep_coal (bit 26), and
                // dirty0/dirty1 (bits 0..15). One inline_state base pointer holds all GpuSplit
                // block fields in a single cache line.
                mov(r10, qword[st + offsetof(State, fast_state_table)]);
                test(r10, r10);
                jz(fallback_skip, T_NEAR);
                cmp(arg1.cvt32(), dword[st + offsetof(State, fast_regs_limit)]);
                jae(slow_emit, T_NEAR);
                mov(r11d, dword[r10 + arg1 * 4]);
                test(r11d, 0x08000000);
                jz(slow_emit, T_NEAR);
                mov(r9, qword[st + offsetof(State, fast_regs)]);
                cmp(dword[r9 + arg1 * 4], arg2.cvt32());
                jne(do_fast_state);
                mov(rax, qword[st + offsetof(State, fast_shadow)]);
                cmp(dword[rax + arg1 * 4], arg2.cvt32());
                je(done_ok, T_NEAR);
                L(do_fast_state);
                test(r11d, 0x01000000);
                jz(slow_emit, T_NEAR);
                mov(r10, qword[st + offsetof(State, inline_state)]);
                mov(eax, dword[r10 + 0]); // InlineStateBlock::count
                cmp(eax, dword[st + offsetof(State, state_cap)]);
                jae(slow_emit, T_NEAR);
                // r9 already holds fast_regs (same pointer as fast_regs_w).
                mov(dword[r9 + arg1 * 4], arg2.cvt32());
                mov(r9, qword[st + offsetof(State, fast_shadow_w)]);
                mov(dword[r9 + arg1 * 4], arg2.cvt32());
                lea(arg0.cvt32(), ptr[rax + 1]);
                mov(dword[r10 + 0], arg0.cvt32()); // InlineStateBlock::count
                mov(r9, arg2);
                shl(r9, 32);
                or_(r9, arg1);
                mov(qword[r10 + rax * 8 + 48], r9); // InlineStateBlock::writes
                movzx(eax, r11b);
                mov(r9d, eax);
                shr(r9d, 6);
                mov(arg0, qword[r10 + r9 * 8 + 16]); // InlineStateBlock::flags
                bts(arg0, rax);
                mov(qword[r10 + r9 * 8 + 16], arg0);
                mov(eax, r11d);
                shr(eax, 8);
                and_(eax, 0xff);
                mov(r9d, eax);
                shr(r9d, 6);
                mov(arg0, qword[r10 + r9 * 8 + 16]); // InlineStateBlock::flags
                bts(arg0, rax);
                mov(qword[r10 + r9 * 8 + 16], arg0);
                test(r11d, 0x02000000);
                jz(no_break);
                mov(dword[r10 + 4], arg1.cvt32()); // InlineStateBlock::break_method
                mov(byte[r10 + 8], 1);             // InlineStateBlock::breaks
                L(no_break);
                test(r11d, 0x04000000);
                jnz(keep_coal);
                mov(r9, qword[st + offsetof(State, instance_coalesce_ready)]);
                mov(byte[r9], 0);
                L(keep_coal);
                cmp(byte[st + offsetof(State, fast_state_anywhere)], 0);
                jz(no_any);
                mov(byte[r10 + 9], 1); // InlineStateBlock::anywhere
                L(no_any);
                mov(r9, qword[st + offsetof(State, sink_pending)]);
                mov(byte[r9], 0);
                L(done_ok);
                mov(al, 1);
                ret();
                L(fallback_skip);
                mov(rax, qword[st + offsetof(State, fast_skip_mask)]);
                test(rax, rax);
                jz(slow_emit);
                cmp(arg1.cvt32(), dword[st + offsetof(State, fast_regs_limit)]);
                jae(slow_emit);
                cmp(byte[rax + arg1], 0);
                je(slow_emit);
                mov(r9, qword[st + offsetof(State, fast_regs)]);
                cmp(dword[r9 + arg1 * 4], arg2.cvt32());
                jne(slow_emit);
                mov(r10, qword[st + offsetof(State, fast_shadow)]);
                test(r10, r10);
                jz(done_ok);
                cmp(dword[r10 + arg1 * 4], arg2.cvt32());
                je(done_ok);
                L(slow_emit);
                sub(rsp, 40);
                mov(arg0, st);
                call(ptr[st + offsetof(State, emit)]);
                mov(rbp, qword[st + offsetof(State, params)]);
                add(rsp, 40);
                ret();
            }
            const auto fail_with = [&](Xbyak::Label& label, Word error) {
                L(label);
                if (trace_pc) {
                    if (error != OutsideCode && error != StepLimit) {
                        mov(eax, dword[st + offsetof(State, last_pc)]);
                    }
                    mov(dword[st + offsetof(State, fail_pc)], eax);
                }
                mov(eax, error);
                jmp(leave, T_NEAR);
            };
            L(fail_underflow_save_consumed);
            mov(dword[st + offsetof(State, consumed)], eax);
            fail_with(fail_underflow, FifoUnderflow);
            fail_with(fail_source, InvalidSource);
            fail_with(fail_destination, InvalidDestination);
            fail_with(fail_extended, UnsupportedExtended);
            fail_with(fail_merge, InvalidMerge);
            fail_with(fail_loop, InvalidLoop);
            fail_with(fail_dread, DataRamReadOutOfBounds);
            fail_with(fail_dwrite, DataRamWriteOutOfBounds);
            fail_with(fail_output, InvalidOutput);
            fail_with(fail_emit, UnsupportedEmit);
            fail_with(fail_outside, OutsideCode);
            fail_with(fail_steps, StepLimit);

            align(8);
            L(table);
            for (Word pc = 0; pc < count; ++pc) {
                putL(labels[pc]);
            }
        }

        // Loads MME register `reg` (as an operand of `lane`) into `dst`.
        void Get(const Xbyak::Reg32& dst, const Decoded& d, Word reg, Word lane) {
            if (reg < 24) {
                mov(dst, dword[st + RegOffset(reg)]);
                return;
            }
            switch (reg) {
            case 24: xor_(dst, dst); return;
            case 25: mov(dst, Word(std::int32_t(std::int16_t(d.imm[lane])))); return;
            case 26: mov(dst, Word(std::int32_t(std::int16_t(d.imm[1 - lane])))); return;
            case 27: mov(dst, (d.imm[0] << 16) | d.imm[1]); return;
            case 28: mov(dst, r12d); return;
            case 29: mov(dst, r13d); return;
            default: jmp(fail_source, T_NEAR); return;
            }
        }

        static bool IsFlow(Word op) {
            return op >= 23 && op <= 29;
        }

        // Where a loop can end (its back edge is checked only there) and which instructions can
        // run right after an END (only those check for the end of the macro).
        void Analyze(const std::vector<Decoded>& decoded) {
            const Word count = static_cast<Word>(decoded.size());
            loop_end.assign(count, false);
            after_end.assign(count, false);
            loop_owner_start.assign(count, ~0U);
            const auto mark = [&](std::vector<bool>& set, std::int64_t pc) {
                if (pc >= 0 && pc < count) set[static_cast<std::size_t>(pc)] = true;
            };
            for (Word pc = 0; pc < count; ++pc) {
                for (Word lane = 0; lane < 2; ++lane) {
                    const Decoded& d = decoded[pc];
                    if (d.op[lane] == 23 && d.imm[lane] >= 2 && pc + d.imm[lane] - 1 < count) {
                        const Word end_pc = pc + d.imm[lane] - 1;
                        loop_end[end_pc] = true;
                        if (loop_owner_start[end_pc] == ~0U) {
                            loop_owner_start[end_pc] = pc;
                        } else if (loop_owner_start[end_pc] != pc) {
                            loop_owner_start[end_pc] = ~1U;
                        }
                    }
                }
            }
            for (Word pc = 0; pc < count; ++pc) {
                const Decoded& d = decoded[pc];
                if (!d.end) continue;
                mark(after_end, std::int64_t{pc} + 1);
                for (Word lane = 0; lane < 2; ++lane) {
                    const Word imm = d.imm[lane];
                    switch (d.op[lane]) {
                    case 23: mark(after_end, std::int64_t{pc} + imm); break;
                    case 24: mark(after_end, std::int64_t{pc} + (imm & 0x7fff)); break;
                    case 25: case 26: case 27: case 28: case 29:
                        mark(after_end, std::int64_t{pc} + (std::int32_t(imm << 19) >> 19));
                        break;
                    default: break;
                    }
                }
            }
            // An END at a loop's last instruction can be followed by the loop's second one.
            for (Word pc = 0; pc < count; ++pc) {
                for (Word lane = 0; lane < 2; ++lane) {
                    const Decoded& d = decoded[pc];
                    if (d.op[lane] == 23 && d.imm[lane] >= 2) {
                        const Word end = pc + d.imm[lane] - 1;
                        if (end < count && decoded[end].end) mark(after_end, std::int64_t{pc} + 1);
                    }
                }
            }
            // Compute exact live-in register masks (bits 0..23) per PC via backward dataflow.
            std::vector<Word> read_mask(count, 0);
            std::vector<Word> kill_mask(count, 0);
            std::vector<std::vector<Word>> succs(count);
            const auto add_succ = [&](Word from, std::int64_t to) {
                if (to >= 0 && to < count) {
                    succs[from].push_back(static_cast<Word>(to));
                }
            };
            for (Word pc = 0; pc < count; ++pc) {
                const Decoded& d = decoded[pc];
                Word r = 0;
                Word k = 0;
                if (d.pred_mode && d.pred_reg < 24) {
                    r |= Word{1} << d.pred_reg;
                }
                const Word may_run = d.pred_mode ? (d.mask_true | d.mask_false) : 15U;
                const Word must_run = d.pred_mode ? (d.mask_true & d.mask_false) : 15U;
                for (Word lane = 0; lane < 2; ++lane) {
                    if (may_run & (1U << lane)) {
                        if (d.src_a[lane] < 24) r |= Word{1} << d.src_a[lane];
                        if (d.src_b[lane] < 24) r |= Word{1} << d.src_b[lane];
                    }
                    if ((must_run & (1U << lane)) && d.dst[lane] < 24) {
                        k |= Word{1} << d.dst[lane];
                    }
                }
                read_mask[pc] = r;
                kill_mask[pc] = k;
                add_succ(pc, std::int64_t{pc} + 1);
                for (Word lane = 0; lane < 2; ++lane) {
                    if (!(may_run & (1U << lane))) continue;
                    const Word imm = d.imm[lane];
                    switch (d.op[lane]) {
                    case 23:
                        if (imm >= 2) {
                            add_succ(pc, std::int64_t{pc} + imm);
                            const Word end = pc + imm - 1;
                            if (end < count) {
                                add_succ(end, std::int64_t{pc} + 1);
                            }
                        }
                        break;
                    case 24:
                        add_succ(pc, std::int64_t{pc} + (imm & 0x7fff));
                        break;
                    case 25: case 26: case 27: case 28: case 29: {
                        const auto offset = std::int32_t(imm << 19) >> 19;
                        if (offset != -4096) {
                            add_succ(pc, std::int64_t{pc} + offset);
                        }
                        break;
                    }
                    default:
                        break;
                    }
                }
            }
            live_in_regs = read_mask;
            bool changed = true;
            while (changed) {
                changed = false;
                for (Word i = count; i-- > 0;) {
                    Word live_out = 0;
                    for (const Word s : succs[i]) {
                        live_out |= live_in_regs[s];
                    }
                    const Word next_in = read_mask[i] | (live_out & ~kill_mask[i]);
                    if (next_in != live_in_regs[i]) {
                        live_in_regs[i] = next_in;
                        changed = true;
                    }
                }
            }
        }

        static bool UsesFifoReg(const Decoded& d, Word idx) noexcept {
            const Word src_code = 28 + idx;
            const Word out_code = 3 + idx;
            if (d.pred_mode && d.pred_reg == src_code) {
                return true;
            }
            return d.src_a[0] == src_code || d.src_b[0] == src_code ||
                   d.src_a[1] == src_code || d.src_b[1] == src_code ||
                   d.out_method[0] == out_code || d.out_emit[0] == out_code ||
                   d.out_method[1] == out_code || d.out_emit[1] == out_code;
        }

        void Instruction(Word pc, Word count, const Decoded& d) {
            // FIFO loads, in lane order. `rbp` caches `state->params`.
            if (d.load[0] && d.load[1]) {
                mov(eax, dword[st + offsetof(State, consumed)]);
                mov(ecx, dword[st + offsetof(State, params_size)]);
                cmp(eax, ecx);
                jae(fail_underflow, T_NEAR);
                mov(r12d, dword[rbp + rax * 4]);
                inc(eax);
                cmp(eax, ecx);
                jae(fail_underflow_save_consumed, T_NEAR);
                mov(r13d, dword[rbp + rax * 4]);
                inc(eax);
                mov(dword[st + offsetof(State, consumed)], eax);
            } else {
                for (Word i = 0; i < 2; ++i) {
                    const Xbyak::Reg32 load = i == 0 ? r12d : r13d;
                    if (!d.load[i]) {
                        if (UsesFifoReg(d, i)) {
                            xor_(load, load);
                        }
                        continue;
                    }
                    mov(eax, dword[st + offsetof(State, consumed)]);
                    cmp(eax, dword[st + offsetof(State, params_size)]);
                    jae(fail_underflow, T_NEAR);
                    mov(load, dword[rbp + rax * 4]);
                    inc(eax);
                    mov(dword[st + offsetof(State, consumed)], eax);
                }
            }
            if (!d.pred_mode) {
                Body(pc, count, d, 15, true);
                return;
            }
            Xbyak::Label when_false;
            Get(eax, d, d.pred_reg, 0);
            test(eax, eax);
            jz(when_false, T_NEAR);
            Body(pc, count, d, d.mask_true, false);
            L(when_false);
            Body(pc, count, d, d.mask_false, true);
        }

        void Body(Word pc, Word count, const Decoded& d, Word mask, bool fallthrough) {
            // An inactive lane's result reads as 0 when an output selects it.
            for (Word lane = 0; lane < 2; ++lane) {
                if (mask & (1U << lane)) continue;
                bool selected = false;
                for (Word out = 0; out < 2; ++out) {
                    if (!(mask & (4U << out))) continue;
                    selected |= d.out_method[out] == lane + 1 || d.out_emit[out] == lane + 1;
                }
                if (selected) {
                    xor_(lane == 0 ? r14d : r15d, lane == 0 ? r14d : r15d);
                }
            }
            const bool flow = ((mask & 1) && IsFlow(d.op[0])) || ((mask & 2) && IsFlow(d.op[1]));
            if (flow) {
                mov(dword[st + offsetof(State, next_pc)], pc + 1);
                mov(byte[st + offsetof(State, cancel_end)], 0);
            }
            // Lane 1's operands are read before lane 0 commits its destination (or calls out).
            const bool lane0_active = (mask & 1) != 0;
            const bool early_operands =
                (mask & 2) && lane0_active &&
                (d.op[0] == 22 || (d.dst[0] < 24 && (d.dst[0] == d.src_a[1] || d.dst[0] == d.src_b[1])));
            if (early_operands) {
                Get(eax, d, d.src_a[1], 1);
                mov(dword[st + offsetof(State, scratch_x)], eax);
                Get(eax, d, d.src_b[1], 1);
                mov(dword[st + offsetof(State, scratch_y)], eax);
            }
            for (Word lane = 0; lane < 2; ++lane) {
                if (!(mask & (1U << lane))) {
                    continue;
                }
                if (lane == 1 && early_operands) {
                    mov(ecx, dword[st + offsetof(State, scratch_x)]);
                    mov(edx, dword[st + offsetof(State, scratch_y)]);
                } else {
                    Get(ecx, d, d.src_a[lane], lane);
                    Get(edx, d, d.src_b[lane], lane);
                }
                Lane(pc, d, lane);
                // eax holds the lane's value.
                bool lane_selected = false;
                for (Word out = 0; out < 2; ++out) {
                    if (mask & (4U << out)) {
                        lane_selected |=
                            d.out_method[out] == lane + 1 || d.out_emit[out] == lane + 1;
                    }
                }
                if (lane_selected) {
                    mov(lane == 0 ? r14d : r15d, eax);
                }
                if (d.dst[lane] < 24) {
                    mov(dword[st + RegOffset(d.dst[lane])], eax);
                } else if (d.dst[lane] != 24) {
                    jmp(fail_destination, T_NEAR);
                }
            }
            static constexpr auto try_const_output = [](const Decoded& dec, Word sel,
                                                        Word& out) noexcept -> bool {
                switch (sel) {
                case 5: out = dec.imm[0]; return true;
                case 6: out = dec.imm[1]; return true;
                case 8: out = dec.imm[0] >> 12; return true;
                case 9: out = dec.imm[1] >> 12; return true;
                case 10: out = (dec.imm[0] << 16) | dec.imm[1]; return true;
                default: return false;
                }
            };
            bool known_method = false;
            Word cur_imm_method = 0;
            Word cur_imm_inc = 0;
            for (Word lane = 0; lane < 2; ++lane) {
                if (!(mask & (4U << lane))) {
                    continue;
                }
                if (d.out_method[lane]) {
                    Word imm_val = 0;
                    if (try_const_output(d, d.out_method[lane], imm_val)) {
                        known_method = true;
                        cur_imm_method = imm_val & 0xfff;
                        cur_imm_inc = (imm_val >> 12) & 15;
                        mov(dword[st + offsetof(State, increment)], cur_imm_inc);
                        if (!d.out_emit[lane]) {
                            mov(dword[st + offsetof(State, method)], cur_imm_method);
                        }
                    } else {
                        known_method = false;
                        Output(eax, d, d.out_method[lane]);
                        mov(ecx, eax);
                        and_(ecx, 0xfff);
                        mov(dword[st + offsetof(State, method)], ecx);
                        shr(eax, 12);
                        and_(eax, 15);
                        mov(dword[st + offsetof(State, increment)], eax);
                    }
                }
                if (d.out_emit[lane]) {
                    Output(eax, d, d.out_emit[lane]);
                    mov(arg2.cvt32(), eax);
                    if (known_method) {
                        mov(arg1.cvt32(), cur_imm_method);
                        call(emit_stub);
                        test(al, al);
                        jz(fail_emit, T_NEAR);
                        cur_imm_method += cur_imm_inc;
                        mov(dword[st + offsetof(State, method)], cur_imm_method);
                    } else {
                        mov(arg1.cvt32(), dword[st + offsetof(State, method)]);
                        call(emit_stub);
                        test(al, al);
                        jz(fail_emit, T_NEAR);
                        mov(eax, dword[st + offsetof(State, increment)]);
                        add(dword[st + offsetof(State, method)], eax);
                    }
                }
            }
            // An END in the previous instruction ends the macro after this one.
            if (after_end[pc]) {
                cmp(byte[st + offsetof(State, end_next)], 0);
                jne(success, T_NEAR);
            }
            if (flow) {
                cmp(byte[st + offsetof(State, stopped)], 0);
                jne(success, T_NEAR);
            }
            if (d.end) {
                if (flow) {
                    mov(al, byte[st + offsetof(State, cancel_end)]);
                    xor_(al, 1);
                    mov(byte[st + offsetof(State, end_next)], al);
                } else {
                    mov(byte[st + offsetof(State, end_next)], 1);
                }
            }
            if (loop_end[pc]) {
                Xbyak::Label no_loop;
                mov(eax, dword[st + offsetof(State, loop_count)]);
                test(eax, eax);
                jz(no_loop);
                cmp(dword[st + offsetof(State, loop_end)], pc);
                jne(no_loop);
                dec(dword[st + offsetof(State, loop_count)]);
                if (loop_owner_start[pc] < count && loop_owner_start[pc] + 1 < count) {
                    // Single-owner loop back-edge: direct jump avoids indirect table dispatch.
                    sub(dword[st + offsetof(State, steps)], 1);
                    jz(fail_steps, T_NEAR);
                    jmp(labels[loop_owner_start[pc] + 1], T_NEAR);
                } else {
                    mov(eax, dword[st + offsetof(State, loop_start)]);
                    inc(eax);
                    jmp(dispatch, T_NEAR);
                }
                L(no_loop);
            }
            if (flow) {
                // Collect constant branch target when all active flow ops target a single valid PC.
                std::int64_t unique_target = -2; // -2 = none, -1 = multiple/invalid
                for (Word lane = 0; lane < 2; ++lane) {
                    if (!(mask & (1U << lane)) || !IsFlow(d.op[lane])) {
                        continue;
                    }
                    const Word imm = d.imm[lane];
                    std::int64_t tgt = -1;
                    switch (d.op[lane]) {
                    case 23:
                        tgt = imm >= 2 ? (std::int64_t{pc} + imm) : -1;
                        break;
                    case 24:
                        tgt = std::int64_t{pc} + (imm & 0x7fff);
                        break;
                    case 25: case 26: case 27: case 28: case 29: {
                        const auto offset = std::int32_t(imm << 19) >> 19;
                        if (offset == -4096) {
                            continue; // sets stopped=1, never alters next_pc
                        }
                        tgt = std::int64_t{pc} + offset;
                        break;
                    }
                    default:
                        break;
                    }
                    if (tgt < 0 || tgt >= count) {
                        unique_target = -1;
                    } else if (unique_target == -2) {
                        unique_target = tgt;
                    } else if (unique_target != tgt) {
                        unique_target = -1;
                    }
                }
                mov(eax, dword[st + offsetof(State, next_pc)]);
                if (unique_target >= 0) {
                    const Word target_pc = static_cast<Word>(unique_target);
                    if (pc + 1 < count) {
                        Xbyak::Label taken;
                        cmp(eax, pc + 1);
                        jne(taken);
                        if (!fallthrough) {
                            jmp(labels[pc + 1], T_NEAR);
                        } else {
                            // Emit taken branch out-of-line? Even simpler: jump over it or
                            // jump directly to labels[pc + 1] if taken falls through.
                            Xbyak::Label fall;
                            jmp(fall);
                            L(taken);
                            if (target_pc <= pc) {
                                sub(dword[st + offsetof(State, steps)], 1);
                                jz(fail_steps, T_NEAR);
                            }
                            jmp(labels[target_pc], T_NEAR);
                            L(fall);
                        }
                        if (!fallthrough) {
                            L(taken);
                            if (target_pc <= pc) {
                                sub(dword[st + offsetof(State, steps)], 1);
                                jz(fail_steps, T_NEAR);
                            }
                            jmp(labels[target_pc], T_NEAR);
                        }
                    } else {
                        cmp(eax, target_pc);
                        jne(dispatch, T_NEAR);
                        if (target_pc <= pc) {
                            sub(dword[st + offsetof(State, steps)], 1);
                            jz(fail_steps, T_NEAR);
                        }
                        jmp(labels[target_pc], T_NEAR);
                    }
                } else if (pc + 1 < count) {
                    cmp(eax, pc + 1);
                    jne(dispatch, T_NEAR);
                    if (!fallthrough) {
                        jmp(labels[pc + 1], T_NEAR);
                    }
                } else {
                    jmp(dispatch, T_NEAR);
                }
            } else if (pc + 1 < count) {
                if (!fallthrough) {
                    jmp(labels[pc + 1], T_NEAR);
                }
            } else {
                if (trace_pc) {
                    mov(eax, count);
                }
                jmp(fail_outside, T_NEAR);
            }
        }

        void Output(const Xbyak::Reg32& dst, const Decoded& d, Word selector) {
            switch (selector) {
            case 1: mov(dst, r14d); return;
            case 2: mov(dst, r15d); return;
            case 3: mov(dst, r12d); return;
            case 4: mov(dst, r13d); return;
            case 5: mov(dst, d.imm[0]); return;
            case 6: mov(dst, d.imm[1]); return;
            case 8: mov(dst, d.imm[0] >> 12); return;
            case 9: mov(dst, d.imm[1] >> 12); return;
            case 10: mov(dst, (d.imm[0] << 16) | d.imm[1]); return;
            default: jmp(fail_output, T_NEAR); return;
            }
        }

        // ecx = x, edx = y; leaves the value in eax.
        void Compare(Word op) {
            cmp(ecx, edx);
            switch (op) {
            case 17: case 25: setl(al); break;
            case 18: case 26: setb(al); break;
            case 19: case 27: setle(al); break;
            case 20: case 28: setbe(al); break;
            default: sete(al); break;
            }
            movzx(eax, al);
        }

        void Lane(Word pc, const Decoded& d, Word lane) {
            const Word imm = d.imm[lane];
            const Word op = d.op[lane];
            switch (op) {
            case 0:
                mov(eax, ecx);
                add(eax, edx);
                setc(r8b);
                movzx(r8d, r8b);
                mov(dword[st + offsetof(State, carry)], r8d);
                return;
            case 1:
                lea(eax, ptr[rcx + rdx]);
                add(eax, dword[st + offsetof(State, carry)]);
                return;
            case 2:
                mov(eax, ecx);
                sub(eax, edx);
                setc(r8b);
                movzx(r8d, r8b);
                mov(dword[st + offsetof(State, carry)], r8d);
                return;
            case 3:
                mov(eax, ecx);
                sub(eax, edx);
                sub(eax, dword[st + offsetof(State, carry)]);
                return;
            case 4:
                movsxd(rax, ecx);
                movsxd(rdx, edx);
                imul(rax, rdx);
                mov(rcx, rax);
                shr(rcx, 32);
                mov(dword[st + offsetof(State, carry)], ecx);
                return;
            case 6:
                mov(eax, ecx);
                mov(edx, edx);
                imul(rax, rdx);
                mov(rcx, rax);
                shr(rcx, 32);
                mov(dword[st + offsetof(State, carry)], ecx);
                return;
            case 5:
                mov(eax, dword[st + offsetof(State, carry)]);
                return;
            case 7:
                cmp(ecx, 0x1000);
                jne(fail_extended, T_NEAR);
                xor_(eax, eax);
                return;
            case 8: {
                Xbyak::Label zero, done;
                test(ecx, ecx);
                jz(zero);
                bsr(eax, ecx);
                xor_(eax, 31);
                jmp(done);
                L(zero);
                mov(eax, 32);
                L(done);
                return;
            }
            case 9:
                mov(eax, ecx);
                mov(ecx, edx);
                and_(ecx, 31);
                shl(eax, cl);
                return;
            case 10:
                mov(eax, ecx);
                mov(ecx, edx);
                and_(ecx, 31);
                shr(eax, cl);
                return;
            case 11:
                mov(eax, ecx);
                mov(ecx, edx);
                and_(ecx, 31);
                sar(eax, cl);
                return;
            case 12: mov(eax, ecx); and_(eax, edx); return;
            case 13: mov(eax, ecx); and_(eax, edx); not_(eax); return;
            case 14: mov(eax, ecx); or_(eax, edx); return;
            case 15: mov(eax, ecx); xor_(eax, edx); return;
            case 16: {
                const Word dest = (imm >> 10) & 63, bit_count = (imm >> 5) & 31;
                const Word source = imm & 31;
                if (dest >= 32) {
                    jmp(fail_merge, T_NEAR);
                    return;
                }
                const Word bits_mask = (1U << bit_count) - 1;
                mov(eax, ecx);
                and_(eax, ~(bits_mask << dest));
                shr(edx, source);
                and_(edx, bits_mask);
                shl(edx, dest);
                or_(eax, edx);
                return;
            }
            case 17: case 18: case 19: case 20: case 21:
                Compare(op);
                neg(eax);
                return;
            case 22: {
                lea(eax, ptr[rcx + rdx]);
                and_(eax, 0xffff);
                mov(arg1.cvt32(), eax);
                Xbyak::Label slow_read, done_read;
                mov(rax, qword[st + offsetof(State, fast_read_mask)]);
                test(rax, rax);
                jz(slow_read);
                cmp(arg1.cvt32(), dword[st + offsetof(State, fast_regs_limit)]);
                jae(slow_read);
                cmp(byte[rax + arg1], 0);
                je(slow_read);
                mov(rax, qword[st + offsetof(State, fast_regs)]);
                mov(eax, dword[rax + arg1 * 4]);
                jmp(done_read);
                L(slow_read);
                mov(arg0, st);
                call(ptr[st + offsetof(State, read)]);
                L(done_read);
                return;
            }
            case 23: {
                if (imm < 2) {
                    jmp(fail_loop, T_NEAR);
                    return;
                }
                Xbyak::Label skip, done;
                cmp(dword[st + offsetof(State, loop_count)], 0);
                jne(fail_loop, T_NEAR);
                test(ecx, ecx);
                jz(skip);
                dec(ecx);
                mov(dword[st + offsetof(State, loop_count)], ecx);
                mov(dword[st + offsetof(State, loop_start)], pc);
                mov(dword[st + offsetof(State, loop_end)], pc + imm - 1);
                jmp(done);
                L(skip);
                mov(dword[st + offsetof(State, next_pc)], pc + imm);
                L(done);
                xor_(eax, eax);
                return;
            }
            case 24:
                mov(dword[st + offsetof(State, next_pc)], pc + (imm & 0x7fff));
                xor_(eax, eax);
                return;
            case 25: case 26: case 27: case 28: case 29: {
                Xbyak::Label not_taken;
                Compare(op);
                cmp(eax, (imm & 0x8000) ? 1 : 0);
                jne(not_taken);
                const auto offset = std::int32_t(imm << 19) >> 19;
                if (offset == -4096) {
                    mov(byte[st + offsetof(State, stopped)], 1);
                } else {
                    mov(dword[st + offsetof(State, next_pc)], Word(std::int32_t(pc) + offset));
                    mov(byte[st + offsetof(State, cancel_end)], (imm & 0x4000) ? 1 : 0);
                }
                L(not_taken);
                xor_(eax, eax);
                return;
            }
            case 30:
                cmp(ecx, 0xc00);
                jae(fail_dread, T_NEAR);
                mov(rax, qword[st + offsetof(State, dram)]);
                mov(eax, dword[rax + rcx * 4]);
                return;
            case 31:
                cmp(ecx, 0xc00);
                jae(fail_dwrite, T_NEAR);
                mov(rax, qword[st + offsetof(State, dram)]);
                mov(dword[rax + rcx * 4], edx);
                xor_(eax, eax);
                return;
            default:
                xor_(eax, eax);
                return;
            }
        }

        std::vector<Xbyak::Label> labels;
        std::vector<bool> loop_end, after_end;
        std::vector<Word> loop_owner_start;
        const bool trace_pc;
        Xbyak::Label table, dispatch, success, leave, emit_stub;
        Xbyak::Label fail_underflow_save_consumed, fail_underflow, fail_source, fail_destination,
            fail_extended, fail_merge, fail_loop, fail_dread, fail_dwrite, fail_output, fail_emit,
            fail_outside, fail_steps;
    };

    struct Compiled {
        std::unique_ptr<Program> program;
        std::uint64_t generation{};
    };
    std::array<Compiled, 2> programs;
};

} // namespace Tegra
