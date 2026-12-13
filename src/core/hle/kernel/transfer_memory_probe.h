// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <map>
#include <mutex>

#include "core/hle/kernel/k_memory_block.h"
#include "core/hle/kernel/svc_results.h"

namespace Kernel {

inline constexpr u64 TransferProbeProgram = 0x0100D71004694000;

class TransferMemoryHistory {
    using Clock = std::chrono::steady_clock;
    struct Entry {
        u64 calls{};
        u64 successes{};
        Result last_result{};
        Clock::time_point last_return{};
    };

public:
    void Reset() {
        std::scoped_lock lock{mutex};
        threads.clear();
    }

    u64 Record(u64 thread, Result result) {
        std::scoped_lock lock{mutex};
        auto& entry = threads[thread];
        entry.successes += result.IsSuccess();
        entry.last_result = result;
        entry.last_return = Clock::now();
        return ++entry.calls;
    }

    void LogPanic(u64 thread) {
        Entry entry{};
        {
            std::scoped_lock lock{mutex};
            if (const auto it = threads.find(thread); it != threads.end()) {
                entry = it->second;
            }
        }
        if (entry.calls == 0) {
            LOG_CRITICAL(Debug_Emulated, "TM3460 panic t={} CreateTransferMemory calls=0", thread);
            return;
        }
        const auto age = Clock::now() - entry.last_return;
        LOG_CRITICAL(Debug_Emulated,
                     "TM3460 panic t={} CreateTransferMemory calls={} successes={} "
                     "last={:#x} age_us={}",
                     thread, entry.calls, entry.successes, entry.last_result.raw,
                     std::chrono::duration_cast<std::chrono::microseconds>(age).count());
    }

private:
    std::mutex mutex;
    std::map<u64, Entry> threads;
};

struct TransferMemoryProbe {
    const char* stage = "range";
    u64 failed_va{};
    KMemoryInfo first{};
    KMemoryInfo block{};

    void LogFailure(u64 thread, u64 call, u64 address, u64 size, u32 permission) const {
        if (first.GetSize() == 0) {
            LOG_ERROR(Kernel_SVC,
                      "TM3460 CreateTransferMemory D401 t={} call={} addr={:#x} size={:#x} "
                      "owner={:#x} stage={} no block checked",
                      thread, call, address, size, permission, stage);
            return;
        }
        LOG_ERROR(Kernel_SVC,
                  "TM3460 CreateTransferMemory D401 t={} call={} addr={:#x} size={:#x} owner={:#x} "
                  "stage={} va={:#x} first=[{:#x},{:#x}) state/perm/attr={:#x}/{:#x}/{:#x} "
                  "block=[{:#x},{:#x}) state/perm/attr={:#x}/{:#x}/{:#x} ipc={} device={}",
                  thread, call, address, size, permission, stage, failed_va, first.GetAddress(),
                  first.GetEndAddress(), static_cast<u32>(first.m_state),
                  static_cast<u32>(first.m_permission), static_cast<u32>(first.m_attribute),
                  block.GetAddress(), block.GetEndAddress(), static_cast<u32>(block.m_state),
                  static_cast<u32>(block.m_permission), static_cast<u32>(block.m_attribute),
                  block.m_ipc_lock_count, block.m_device_use_count);
    }
};

} // namespace Kernel
