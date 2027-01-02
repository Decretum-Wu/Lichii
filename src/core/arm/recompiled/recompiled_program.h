// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"
#include "recompiler/guest_state.h"

namespace Kernel {
class KProcess;
}

namespace Recompiler {
class FaultRange;
class Image;
} // namespace Recompiler

namespace Core {

/// A game's code built for this PC, shared by the process's cores. Dynarmic runs everything else: it
/// finds an instruction of its own where a built function starts and hands over there.
class RecompiledProgram {
public:
    /// SVC with a number no system call has
    static constexpr u32 EnterSvc = 0xFEC0;
    static constexpr u32 EnterInstruction = 0xD4000001 | (EnterSvc << 5);

    explicit RecompiledProgram(Kernel::KProcess& process);
    ~RecompiledProgram();

    /// Whether this start was asked to use built code.
    static bool Wanted();

    void AddModule(std::string_view name, u64 base, std::vector<u8> image, u64 text_offset, u64 text_size);
    /// Loads the modules' code, and builds first what isn't on disk.
    void Prepare();

    bool Starts(u64 address) const {
        const u64 index = (address - code_begin) / 4;
        return index < table.size() && (table[index] != table[0] || resumes[index] != 0);
    }
    /// Runs until the guest is somewhere built code can't go on, makes a system call, or is asked to halt.
    void Run(Recompiler::GuestState& state) const;
    /// The program's code changed: what was built from the old code isn't used any more.
    void Invalidate(u64 address, u64 size);

    /// LICHII_RECOMPILE_STATS=1 logs every ten seconds where built code stops and what that costs.
    bool Counts() const {
        return stops.get() != nullptr;
    }
    void CountBuilt(u64 ticks);
    void CountEmulated(u64 stopped_at, u64 emulated_ticks);

private:
    struct Stop {
        std::atomic<u32> times;
        std::atomic<u64> emulated_ticks; ///< Until built code went on
    };
    struct Module {
        std::string name;
        u64 base{};
        std::vector<u8> image;
        u64 text_offset{};
        u64 text_size{};
        std::unique_ptr<Recompiler::Image> code;
        std::unique_ptr<Recompiler::FaultRange> faults;
    };

    /// Emulation goes on with zeros where a game reads what it never mapped. So does built code: the
    /// page gets memory of its own until the game maps it.
    bool OpenNothing(u64 address, bool write) const;

    Kernel::KProcess& process;
    std::vector<Module> modules;
    std::vector<Recompiler::Code> table; ///< By instruction from code_begin. The first says "none"
    std::vector<u32> resumes;            ///< By instruction: where in `resumed` the function is, or 0
    std::vector<Recompiler::Code> resumed;
    u64 code_begin{};
    u64 memory{};
    std::unique_ptr<Stop[]> stops; ///< Like `table`. The first is for everything outside the modules
    std::atomic<u64> built_total{};
    std::atomic<u64> emulated_total{};
    std::atomic<u64> next_report{};
};

} // namespace Core
