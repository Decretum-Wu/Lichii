// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include <catch2/catch_test_macros.hpp>
#include <oaknut/oaknut.hpp>

#include "dynarmic/tests/A64/testenv.h"

using namespace Dynarmic;

namespace {

struct LongBlockEnv final : A64TestEnv {
    A64::Jit* jit{};
    u32 memory_reads{};

    u64 MemoryRead(u64, std::size_t) override {
        ++memory_reads;
        return 7;
    }

    void CallSVC(u32) override {
        jit->HaltExecution();
    }
};

}  // namespace

TEST_CASE("A64: a long block can branch to its page-table fallbacks", "[a64][long_block]") {
    constexpr u32 loads = 70'000;
    LongBlockEnv env;
    using namespace oaknut::util;
    oaknut::VectorCodeGenerator code{env.code_mem, nullptr};
    for (u32 i = 0; i < loads; ++i) {
        code.LDR(X1, X2, 0);
        code.ADD(X3, X3, X1);
    }
    code.SVC(0);
    const auto other_pc = env.code_mem.size() * sizeof(u32);
    for (u32 i = 0; i < loads; ++i) {
        code.LDR(X1, X2, 0);
        code.ADD(X3, X3, X1);
    }
    code.SVC(0);

    std::array<void*, 16> page_table{};
    A64::UserConfig::Counters counters{};
    A64::UserConfig config{};
    config.callbacks = &env;
    config.page_table = page_table.data();
    config.page_table_address_space_bits = 16;
    config.enable_cycle_counting = false;
    config.counters = &counters;
    const auto run = [&](A64::Jit& jit, u64 pc) {
        env.jit = &jit;
        env.memory_reads = 0;
        jit.SetPC(pc);
        jit.SetRegister(2, 0x1000);
        jit.SetRegister(3, 0);
        jit.Run();
        REQUIRE(env.memory_reads == loads);
        REQUIRE(jit.GetRegister(3) == u64{loads} * 7);
    };
    {
        A64::Jit jit{config};
        run(jit, 0);
        REQUIRE(counters.full_clears == 0);
    }

    config.code_cache_size = static_cast<u32>(counters.code_bytes) + (1280u << 10);
    counters = {};
    A64::Jit jit{config};
    run(jit, 0);
    REQUIRE(counters.full_clears == 0);
    run(jit, other_pc);
    REQUIRE(counters.full_clears == 1);
}
