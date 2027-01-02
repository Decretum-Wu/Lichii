// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <ucontext.h>
#endif

#include "common/assert.h"
#include "common/logging.h"
#include "recompiler/fault.h"

namespace Recompiler {
namespace {

struct Range {
    std::atomic<u64> begin{};
    std::atomic<u64> end{};
    FaultHandler handler;
};

std::array<Range, 32> ranges;
std::mutex mutex;

const Range* FindRange(u64 pc) {
    for (const Range& range : ranges) {
        if (pc >= range.begin.load(std::memory_order_acquire) && pc < range.end.load(std::memory_order_acquire)) {
            return &range;
        }
    }
    return nullptr;
}

extern "C" __attribute__((sysv_abi, used)) void LichiiRecompilerFault(u64 address, u64 write, u64 pc) {
    const Range* range = FindRange(pc);
    if (!range || !range->handler(address, write != 0)) {
        LOG_CRITICAL(Core_ARM, "Built code at {:#x} {} {:#x}, which can't be opened", pc,
                     write ? "writes to" : "reads from", address);
        ASSERT_MSG(false, "an access of built code can't go on");
    }
}

/// Entered from the faulting instruction with its address, the kind of access and the accessed
/// address pushed. Keeps every register the built code can hold something in, then goes back to it.
extern "C" __attribute__((naked, used)) void LichiiRecompilerFaultEntry() {
    asm volatile(R"(
        pushfq
        pushq %rax
        pushq %rbx
        pushq %rcx
        pushq %rdx
        pushq %rsi
        pushq %rdi
        pushq %rbp
        pushq %r8
        pushq %r9
        pushq %r10
        pushq %r11
        pushq %r12
        pushq %r13
        pushq %r14
        pushq %r15
        movq 128(%rsp), %rdi
        movq 136(%rsp), %rsi
        movq 144(%rsp), %rdx
        movq %rsp, %rbp
        subq $576, %rsp
        andq $-64, %rsp
        vmovaps %ymm0, 0(%rsp)
        vmovaps %ymm1, 32(%rsp)
        vmovaps %ymm2, 64(%rsp)
        vmovaps %ymm3, 96(%rsp)
        vmovaps %ymm4, 128(%rsp)
        vmovaps %ymm5, 160(%rsp)
        vmovaps %ymm6, 192(%rsp)
        vmovaps %ymm7, 224(%rsp)
        vmovaps %ymm8, 256(%rsp)
        vmovaps %ymm9, 288(%rsp)
        vmovaps %ymm10, 320(%rsp)
        vmovaps %ymm11, 352(%rsp)
        vmovaps %ymm12, 384(%rsp)
        vmovaps %ymm13, 416(%rsp)
        vmovaps %ymm14, 448(%rsp)
        vmovaps %ymm15, 480(%rsp)
        stmxcsr 512(%rsp)
        movl $0x1F80, 516(%rsp)
        ldmxcsr 516(%rsp)
        vzeroupper
        cld
        callq LichiiRecompilerFault
        ldmxcsr 512(%rsp)
        vmovaps 0(%rsp), %ymm0
        vmovaps 32(%rsp), %ymm1
        vmovaps 64(%rsp), %ymm2
        vmovaps 96(%rsp), %ymm3
        vmovaps 128(%rsp), %ymm4
        vmovaps 160(%rsp), %ymm5
        vmovaps 192(%rsp), %ymm6
        vmovaps 224(%rsp), %ymm7
        vmovaps 256(%rsp), %ymm8
        vmovaps 288(%rsp), %ymm9
        vmovaps 320(%rsp), %ymm10
        vmovaps 352(%rsp), %ymm11
        vmovaps 384(%rsp), %ymm12
        vmovaps 416(%rsp), %ymm13
        vmovaps 448(%rsp), %ymm14
        vmovaps 480(%rsp), %ymm15
        movq %rbp, %rsp
        popq %r15
        popq %r14
        popq %r13
        popq %r12
        popq %r11
        popq %r10
        popq %r9
        popq %r8
        popq %rbp
        popq %rdi
        popq %rsi
        popq %rdx
        popq %rcx
        popq %rbx
        popq %rax
        popfq
        leaq 16(%rsp), %rsp
        retq
    )");
}

void Redirect(u64& pc, u64& sp, u64 address, bool write) {
    const std::array<u64, 3> pushed{address, write, pc};
    sp -= sizeof(pushed);
    std::memcpy(reinterpret_cast<void*>(sp), pushed.data(), sizeof(pushed));
    pc = reinterpret_cast<u64>(&LichiiRecompilerFaultEntry);
}

#ifdef _WIN32
LONG WINAPI OnFault(EXCEPTION_POINTERS* info) {
    const auto& record = *info->ExceptionRecord;
    auto& context = *info->ContextRecord;
    if (record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record.ExceptionInformation[0] > 1 ||
        !FindRange(context.Rip)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    Redirect(context.Rip, context.Rsp, record.ExceptionInformation[1], record.ExceptionInformation[0] == 1);
    return EXCEPTION_CONTINUE_EXECUTION;
}

void Install() {
    AddVectoredExceptionHandler(1, OnFault);
}
#else
struct sigaction previous;

void OnFault(int signal, siginfo_t* info, void* raw) {
    auto& registers = static_cast<ucontext_t*>(raw)->uc_mcontext.gregs;
    if (FindRange(static_cast<u64>(registers[REG_RIP])) && info->si_code > 0) {
        u64 pc = static_cast<u64>(registers[REG_RIP]);
        u64 sp = static_cast<u64>(registers[REG_RSP]);
        Redirect(pc, sp, reinterpret_cast<u64>(info->si_addr), (registers[REG_ERR] & 2) != 0);
        registers[REG_RIP] = static_cast<greg_t>(pc);
        registers[REG_RSP] = static_cast<greg_t>(sp);
        return;
    }
    if (previous.sa_flags & SA_SIGINFO) {
        previous.sa_sigaction(signal, info, raw);
    } else if (previous.sa_handler == SIG_DFL) {
        sigaction(signal, &previous, nullptr); // The access is made again and ends the process
    } else if (previous.sa_handler != SIG_IGN) {
        previous.sa_handler(signal);
    }
}

void Install() {
    struct sigaction action{};
    action.sa_sigaction = OnFault;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, &previous);
}
#endif

} // Anonymous namespace

FaultRange::FaultRange(std::span<const u8> code, FaultHandler handler) {
    std::scoped_lock lock{mutex};
    static std::once_flag installed;
    std::call_once(installed, Install);
    for (slot = 0; slot < ranges.size() && ranges[slot].end.load() != 0; ++slot) {
    }
    ASSERT_MSG(slot < ranges.size(), "too many ranges of built code");
    ranges[slot].handler = std::move(handler);
    ranges[slot].begin.store(reinterpret_cast<u64>(code.data()), std::memory_order_release);
    ranges[slot].end.store(reinterpret_cast<u64>(code.data() + code.size()), std::memory_order_release);
}

FaultRange::~FaultRange() {
    std::scoped_lock lock{mutex};
    ranges[slot].end.store(0, std::memory_order_release);
    ranges[slot].begin.store(0, std::memory_order_release);
    ranges[slot].handler = {};
}

} // namespace Recompiler
