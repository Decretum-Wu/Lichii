// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Synthetic allocation and shader-translation benchmark for comparing host allocators.
// Not part of a shipped build.

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef __linux__
#include <sys/resource.h>
#include <unistd.h>
#endif
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif
#ifdef ALLOC_BENCH_MIMALLOC
#include <mimalloc.h>
#endif

#include "common/common_types.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {

u64 Fnv1a(std::span<const u8> bytes, u64 hash) {
    for (const u8 byte : bytes) {
        hash = (hash ^ byte) * 1099511628211ULL;
    }
    return hash;
}

constexpr u64 PredicateTrue = 7ULL << 16;
constexpr u64 Exit = 0xE30000000007000FULL;
constexpr u64 Nop = 0x50B0000000070F00ULL;
constexpr u64 BranchR1 = 0xE20000000007010FULL;
constexpr u32 Cases = 0x100;
constexpr u32 CaseSize = 32;

/// Synthetic compute shader from shader_goto_statement_limit.cpp: a jump table over `cases`
/// cases, each three hand-written Maxwell instructions, `branches` of which branch back.
class Switches final : public Shader::Environment {
public:
    Switches(u32 branches_, u32 cases_) : branches{branches_}, cases{cases_} {
        stage = Shader::Stage::Compute;
        start_address = 0;
    }
    u64 ReadInstruction(u32 address) override {
        switch (address) {
        case 0x8:
            return 0x3820000000000000ULL | PredicateTrue | (u64{cases - 1} << 20) | (4ULL << 8) |
                   3;
        case 0x10:
            return 0x3848000000000000ULL | PredicateTrue | (2ULL << 20) | (3ULL << 8) | 2;
        case 0x18:
            return 0xEF90000000000000ULL | PredicateTrue | (4ULL << 48) | (2ULL << 8) | 1;
        case 0x28:
            return 0xE21000000007000FULL | (u64{Cases + 8} << 20);
        default:
            break;
        }
        if (address < Cases) {
            return Nop;
        }
        const bool is_branch{(address - Cases) / CaseSize < branches && address % CaseSize == 8};
        return is_branch ? BranchR1 : Exit;
    }
    u32 ReadCbufValue(u32, u32 offset) override {
        return Cases + offset / 4 * CaseSize;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    u32 branches;
    u32 cases;
};

/// Straight-line compute shader of mixed ALU instructions, written from the instruction encodings:
/// FADD, FFMA, IMNMX, SHL and LDC on registers R0..R11, then EXIT.
class Arithmetic final : public Shader::Environment {
public:
    explicit Arithmetic(u32 count_) : count{count_} {
        stage = Shader::Stage::Compute;
        start_address = 0;
    }
    u64 ReadInstruction(u32 address) override {
        const u32 group = address / 32;
        const u32 slot = (address % 32) / 8;
        if (slot == 0) {
            return Nop;
        }
        const u32 index = group * 3 + (slot - 1);
        if (index >= count) {
            return Exit;
        }
        if (index == 0) {
            // LDC.64 R2, c[0x0][0x110]: a storage buffer address.
            return 0xEF90000000000000ULL | (5ULL << 48) | (0x110ULL << 20) | (0xFFULL << 8) | 2;
        }
        const u32 dest = 4 + (index % 8);
        const u32 a = 4 + ((index + 7) % 8);
        const u32 b = 4 + ((index + 1) % 8);
        const u32 c = 4 + ((index + 2) % 8);
        const u64 pred = PredicateTrue;
        if (index % 4 == 3) {
            // STG.E [R2+offset], Rdest: a global store keeps the arithmetic live.
            return 0xEED8000000000000ULL | pred | dest | (2ULL << 8) |
                   (u64{(index * 4) & 0xfff} << 20) | (1ULL << 45) | (4ULL << 48);
        }
        switch (index % 6) {
        case 0: // FADD_reg Rdest, Ra, Rb
            return 0x5C58000000000000ULL | pred | (u64{a} << 8) | dest | (u64{b} << 20);
        case 1: // FFMA_reg Rdest, Ra, Rb, Rc
            return 0x5980000000000000ULL | pred | (u64{a} << 8) | dest | (u64{b} << 20) |
                   (u64{c} << 39);
        case 2: // IMNMX_imm Rdest, Ra, imm
            return 0x3820000000000000ULL | pred | (u64{a} << 8) | dest |
                   (u64{(index * 37 + 1) & 0x7ffff} << 20);
        case 3: // SHL_imm Rdest, Ra, imm
            return 0x3848000000000000ULL | pred | (u64{a} << 8) | dest |
                   (u64{index % 31} << 20);
        case 4: // FADD_imm Rdest, Ra, imm
            return 0x3858000000000000ULL | pred | (u64{a} << 8) | dest |
                   (u64{(index * 131 + 0x3f800000) & 0xfffff} << 20);
        default: // LDC Rdest, c[0x0][Ra]
            return 0xEF90000000000000ULL | pred | (4ULL << 48) | (u64{a} << 8) | dest;
        }
    }
    u32 ReadCbufValue(u32, u32 offset) override {
        return 0x3f800000U + offset;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {32, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    u32 count;
};

struct Pools {
    void ReleaseContents() {
        flow_block.ReleaseContents();
        block.ReleaseContents();
        inst.ReleaseContents();
    }
    Shader::ObjectPool<Shader::IR::Inst> inst{8192};
    Shader::ObjectPool<Shader::IR::Block> block{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_block{32};
};

struct ShaderSpec {
    std::string name;
    u32 branches{};
    u32 cases{};
    u32 instructions{};
    bool arithmetic{};
};

ShaderSpec ParseShader(std::string_view text) {
    ShaderSpec spec;
    spec.name = std::string{text};
    if (text.starts_with("sw:")) {
        std::string rest{text.substr(3)};
        const size_t colon = rest.find(':');
        if (colon != std::string::npos) {
            spec.branches = static_cast<u32>(std::strtoul(rest.substr(0, colon).c_str(), nullptr, 10));
            spec.cases = static_cast<u32>(std::strtoul(rest.substr(colon + 1).c_str(), nullptr, 10));
        }
        return spec;
    }
    if (text.starts_with("arith:")) {
        spec.arithmetic = true;
        spec.instructions = static_cast<u32>(std::strtoul(std::string{text.substr(6)}.c_str(), nullptr, 10));
        return spec;
    }
    std::fprintf(stderr, "unknown shader %.*s\n", int(text.size()), text.data());
    std::exit(2);
}

std::unique_ptr<Shader::Environment> MakeEnvironment(const ShaderSpec& spec) {
    if (spec.arithmetic) {
        return std::make_unique<Arithmetic>(spec.instructions);
    }
    return std::make_unique<Switches>(spec.branches, spec.cases);
}

std::vector<u32> Compile(Shader::Environment& env, Pools& pools) {
    Shader::Maxwell::Flow::CFG cfg{env, pools.flow_block, 0};
    Shader::HostTranslateInfo host_info{};
    Shader::IR::Program program =
        Shader::Maxwell::TranslateProgram(pools.inst, pools.block, env, cfg, host_info);
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    return Shader::Backend::SPIRV::EmitSPIRV(profile, program);
}

struct MemoryStatus {
    u64 rss_kb{};
    u64 hwm_kb{};
    u64 vm_size_kb{};
    u64 commit_kb{};
    u64 peak_commit_kb{};
};

MemoryStatus ReadMemoryStatus() {
    MemoryStatus status;
#ifdef __linux__
    std::FILE* const file = std::fopen("/proc/self/status", "r");
    if (file == nullptr) {
        return status;
    }
    char line[256];
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        unsigned long long value = 0;
        if (std::sscanf(line, "VmRSS: %llu kB", &value) == 1) {
            status.rss_kb = value;
        } else if (std::sscanf(line, "VmHWM: %llu kB", &value) == 1) {
            status.hwm_kb = value;
        } else if (std::sscanf(line, "VmSize: %llu kB", &value) == 1) {
            status.vm_size_kb = value;
        }
    }
    std::fclose(file);
#elif defined(_WIN32)
    PROCESS_MEMORY_COUNTERS_EX counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                             sizeof(counters)) != 0) {
        status.rss_kb = counters.WorkingSetSize / 1024;
        status.hwm_kb = counters.PeakWorkingSetSize / 1024;
        status.commit_kb = counters.PagefileUsage / 1024;
        status.peak_commit_kb = counters.PeakPagefileUsage / 1024;
    }
#endif
    return status;
}

int MimallocServesMalloc() {
#ifdef ALLOC_BENCH_MIMALLOC
    void* const p = std::malloc(16);
    const int result = mi_is_in_heap_region(p) ? 1 : 0;
    std::free(p);
    return result;
#else
    return 0;
#endif
}

int MimallocServesNew() {
#ifdef ALLOC_BENCH_MIMALLOC
    void* const p = ::operator new(16);
    const int result = mi_is_in_heap_region(p) ? 1 : 0;
    ::operator delete(p);
    return result;
#else
    return 0;
#endif
}

struct Usage {
    double user_ms{};
    double sys_ms{};
    u64 minor_faults{};
    u64 maxrss_kb{};
};

Usage ReadUsage() {
    Usage usage;
#ifdef __linux__
    struct rusage ru {};
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        usage.user_ms = ru.ru_utime.tv_sec * 1e3 + ru.ru_utime.tv_usec / 1e3;
        usage.sys_ms = ru.ru_stime.tv_sec * 1e3 + ru.ru_stime.tv_usec / 1e3;
        usage.minor_faults = static_cast<u64>(ru.ru_minflt);
        usage.maxrss_kb = static_cast<u64>(ru.ru_maxrss);
    }
#elif defined(_WIN32)
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user) != 0) {
        auto to_ms = [](const FILETIME& time) {
            ULARGE_INTEGER value{};
            value.LowPart = time.dwLowDateTime;
            value.HighPart = time.dwHighDateTime;
            return static_cast<double>(value.QuadPart) / 10000.0;
        };
        usage.user_ms = to_ms(user);
        usage.sys_ms = to_ms(kernel);
        usage.maxrss_kb = ReadMemoryStatus().hwm_kb;
    }
#endif
    return usage;
}

int RunShader(int argc, char** argv) {
    // alloc-bench shader <shader> <threads> <iterations> [idle_ms]
    if (argc < 5) {
        std::fprintf(stderr, "usage: alloc-bench shader <shader> <threads> <iterations> [idle_ms]\n");
        return 2;
    }
    const ShaderSpec spec = ParseShader(argv[2]);
    const u32 threads = static_cast<u32>(std::strtoul(argv[3], nullptr, 10));
    const u32 iterations = static_cast<u32>(std::strtoul(argv[4], nullptr, 10));
    const u32 idle_ms = argc > 5 ? static_cast<u32>(std::strtoul(argv[5], nullptr, 10)) : 0;

    std::vector<u64> thread_hashes(threads, 14695981039346656037ULL);
    std::vector<double> thread_ms(threads, 0.0);
    std::vector<size_t> thread_words(threads, 0);
    std::vector<double> thread_end_ms(threads, 0.0);
    std::atomic<bool> failed{};
    std::string error_text;
    std::mutex hold_mutex;
    std::condition_variable hold_ready;
    std::condition_variable hold_release;
    u32 held{};
    bool release{};

    const auto start = std::chrono::steady_clock::now();
    std::vector<std::jthread> workers;
    workers.reserve(threads);
    for (u32 t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] {
            {
                try {
                    Pools pools;
                    std::unique_ptr<Shader::Environment> env = MakeEnvironment(spec);
                    u64 hash = 14695981039346656037ULL;
                    const auto thread_start = std::chrono::steady_clock::now();
                    for (u32 i = 0; i < iterations; ++i) {
                        std::vector<u32> code = Compile(*env, pools);
                        pools.ReleaseContents();
                        const u64 h = Fnv1a(
                            std::span<const u8>{reinterpret_cast<const u8*>(code.data()),
                                                code.size() * sizeof(u32)},
                            14695981039346656037ULL);
                        hash = Fnv1a(std::span<const u8>{reinterpret_cast<const u8*>(&h), sizeof(h)},
                                     hash);
                        thread_words[t] = code.size();
                    }
                    const auto thread_end = std::chrono::steady_clock::now();
                    thread_ms[t] =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(thread_end - thread_start)
                            .count() / 1e6;
                    thread_end_ms[t] =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(thread_end - start)
                            .count() / 1e6;
                    thread_hashes[t] = hash;
                } catch (const std::exception& e) {
                    if (!failed.exchange(true)) {
                        error_text = e.what();
                    }
                }
            }
            // Keep the threads alive until the main thread has read memory, so a thread exit does
            // not return the allocator's memory before it is measured.
            {
                std::unique_lock lock{hold_mutex};
                ++held;
                hold_ready.notify_one();
                hold_release.wait(lock, [&] { return release; });
            }
        });
    }
    double total_ms = 0.0;
    {
        std::unique_lock lock{hold_mutex};
        hold_ready.wait(lock, [&] { return held == threads; });
    }
    for (u32 t = 0; t < threads; ++t) {
        total_ms = std::max(total_ms, thread_end_ms[t]);
    }
    if (failed) {
        {
            std::scoped_lock lock{hold_mutex};
            release = true;
            hold_release.notify_all();
        }
        for (auto& worker : workers) {
            worker.join();
        }
        std::printf("{\"error\":\"%s\"}\n", error_text.c_str());
        return 1;
    }
    u64 combined = 14695981039346656037ULL;
    for (u32 t = 0; t < threads; ++t) {
        combined = Fnv1a(std::span<const u8>{reinterpret_cast<const u8*>(&thread_hashes[t]),
                                             sizeof(thread_hashes[t])},
                         combined);
    }
    const Usage usage = ReadUsage();
    const MemoryStatus mem = ReadMemoryStatus();
    std::printf(
        "{\"mode\":\"shader\",\"shader\":\"%s\",\"threads\":%u,\"iterations\":%u,"
        "\"total_ms\":%.3f,\"user_ms\":%.3f,\"sys_ms\":%.3f,\"minflt\":%llu,"
        "\"maxrss_kb\":%llu,\"rss_kb\":%llu,\"vm_size_kb\":%llu,\"commit_kb\":%llu,"
        "\"peak_commit_kb\":%llu,\"spirv_words\":%zu,\"mimalloc_region\":%d,"
        "\"mimalloc_new_region\":%d,\"hash\":\"%016llx\",\"thread_ms\":[",
        spec.name.c_str(), threads, iterations, total_ms, usage.user_ms, usage.sys_ms,
        static_cast<unsigned long long>(usage.minor_faults),
        static_cast<unsigned long long>(usage.maxrss_kb),
        static_cast<unsigned long long>(mem.rss_kb),
        static_cast<unsigned long long>(mem.vm_size_kb),
        static_cast<unsigned long long>(mem.commit_kb),
        static_cast<unsigned long long>(mem.peak_commit_kb), thread_words.empty() ? 0 : thread_words[0],
        MimallocServesMalloc(), MimallocServesNew(),
        static_cast<unsigned long long>(combined));
    for (u32 t = 0; t < threads; ++t) {
        std::printf("%s%.3f", t == 0 ? "" : ",", thread_ms[t]);
    }
    std::printf("]");

    if (idle_ms > 0) {
        std::printf(",\"rss_timeline\":[");
        const auto idle_start = std::chrono::steady_clock::now();
        bool first = true;
        u32 elapsed = 0;
        while (elapsed <= idle_ms) {
            const auto now = std::chrono::steady_clock::now();
            elapsed = static_cast<u32>(
                std::chrono::duration_cast<std::chrono::milliseconds>(now - idle_start).count());
            const MemoryStatus idle_mem = ReadMemoryStatus();
            std::printf("%s[%u,%llu]", first ? "" : ",", elapsed,
                        static_cast<unsigned long long>(idle_mem.rss_kb));
            first = false;
            if (elapsed >= idle_ms) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
        std::printf("]");
    }
    std::printf("}\n");
    {
        std::scoped_lock lock{hold_mutex};
        release = true;
        hold_release.notify_all();
    }
    for (auto& worker : workers) {
        worker.join();
    }
    return 0;
}

int RunAllocFail() {
    int failures = 0;
    const u64 headroom_kb = 128 * 1024;
    u64 limit_kb = 0;
#ifdef __linux__
    const MemoryStatus before = ReadMemoryStatus();
    limit_kb = before.vm_size_kb + headroom_kb;
    struct rlimit limit {limit_kb * 1024, limit_kb * 1024};
    if (setrlimit(RLIMIT_AS, &limit) != 0) {
        std::printf("{\"error\":\"setrlimit failed\"}\n");
        return 1;
    }
#elif defined(_WIN32)
    const MemoryStatus before = ReadMemoryStatus();
    limit_kb = before.commit_kb + headroom_kb;
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) {
        std::printf("{\"error\":\"CreateJobObject failed\"}\n");
        return 1;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_JOB_MEMORY;
    info.JobMemoryLimit = static_cast<SIZE_T>(limit_kb) * 1024;
    if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info)) == 0 ||
        AssignProcessToJobObject(job, GetCurrentProcess()) == 0) {
        const DWORD error = GetLastError();
        CloseHandle(job);
        std::printf("{\"error\":\"job memory limit failed (error %lu)\"}\n",
                    static_cast<unsigned long>(error));
        return 1;
    }
#else
    std::printf("{\"error\":\"allocfail is Linux and Windows only\"}\n");
    return 1;
#endif
    static void* volatile sink = nullptr;
    // 1. operator new of a block larger than the remaining headroom throws bad_alloc.
    bool big_new_bad_alloc = false;
    try {
        u8* const p = new u8[256ULL << 20];
        p[0] = 1;
        p[(256ULL << 20) - 1] = 1;
        sink = p;
        delete[] p;
    } catch (const std::bad_alloc&) {
        big_new_bad_alloc = true;
    }
    failures += big_new_bad_alloc ? 0 : 1;
    // 2. malloc returns null instead of aborting.
    void* const big_malloc = std::malloc(256ULL << 20);
    sink = big_malloc;
    const bool big_malloc_null = big_malloc == nullptr;
    if (big_malloc != nullptr) {
        std::free(big_malloc);
        ++failures;
    }
    // 3. nothrow new returns null.
    void* const big_nothrow = ::operator new(256ULL << 20, std::nothrow);
    sink = big_nothrow;
    const bool big_nothrow_null = big_nothrow == nullptr;
    if (big_nothrow != nullptr) {
        ::operator delete(big_nothrow);
        ++failures;
    }
    // 4. A vector larger than the headroom throws bad_alloc.
    bool vector_bad_alloc = false;
    try {
        std::vector<u8> huge(256ULL << 20, 1);
        sink = huge.data();
        failures += 1;
    } catch (const std::bad_alloc&) {
        vector_bad_alloc = true;
    }
    // 5. Exhaust the remaining headroom with 1 MiB blocks; the failure arrives as bad_alloc.
    std::vector<u8*> chunks;
    bool chunk_bad_alloc = false;
    try {
        while (true) {
            u8* const chunk = new u8[1ULL << 20];
            for (size_t offset = 0; offset < (1ULL << 20); offset += 4096) {
                chunk[offset] = 1;
            }
            chunks.push_back(chunk);
        }
    } catch (const std::bad_alloc&) {
        chunk_bad_alloc = true;
    }
    const size_t chunks_before_oom = chunks.size();
    for (u8* const chunk : chunks) {
        delete[] chunk;
    }
    chunks.clear();
    chunks.shrink_to_fit();
    // 6. After the failure and freeing, allocations work again.
    bool recovered = false;
    try {
        std::vector<u8> again(1ULL << 20, 7);
        recovered = again.size() == (1ULL << 20);
    } catch (const std::bad_alloc&) {
        recovered = false;
    }
    failures += recovered ? 0 : 1;
#ifdef _WIN32
    CloseHandle(job);
#endif
    const Usage usage = ReadUsage();
    std::printf(
        "{\"mode\":\"allocfail\",\"big_new_bad_alloc\":%d,\"big_malloc_null\":%d,"
        "\"big_nothrow_null\":%d,\"vector_bad_alloc\":%d,\"chunk_bad_alloc\":%d,"
        "\"chunks_before_oom\":%zu,\"recovered\":%d,\"failures\":%d,\"limit_kb\":%llu,"
        "\"mimalloc_region\":%d,\"mimalloc_new_region\":%d,\"maxrss_kb\":%llu}\n",
        big_new_bad_alloc ? 1 : 0, big_malloc_null ? 1 : 0, big_nothrow_null ? 1 : 0,
        vector_bad_alloc ? 1 : 0, chunk_bad_alloc ? 1 : 0, chunks_before_oom, recovered ? 1 : 0,
        failures, static_cast<unsigned long long>(limit_kb), MimallocServesMalloc(),
        MimallocServesNew(), static_cast<unsigned long long>(usage.maxrss_kb));
    return failures == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
#ifdef ALLOC_BENCH_MIMALLOC
    (void)mi_version();
#endif
    if (argc < 2) {
        std::fprintf(stderr,
                     "usage: alloc-bench shader <shader> <threads> <iterations> [idle_ms]\n"
                     "       alloc-bench allocfail\n");
        return 2;
    }
    if (std::strcmp(argv[1], "shader") == 0) {
        return RunShader(argc, argv);
    }
    if (std::strcmp(argv[1], "allocfail") == 0) {
        return RunAllocFail();
    }
    std::fprintf(stderr, "unknown mode %s\n", argv[1]);
    return 2;
}
