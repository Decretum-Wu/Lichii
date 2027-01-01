// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <mutex>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "core/hle/kernel/svc_types.h"
#include "core/hle/result.h"

namespace Kernel {

class KProcess;

/// A process's last memory requests and its first write through a null pointer. A game that gets
/// no memory often goes on with the null pointer and ends itself soon after.
class Nx2MemoryTrace {
public:
    enum class Request : u32 {
        SetHeapSize,
        MapPhysicalMemory,
        UnmapPhysicalMemory,
    };

    static constexpr size_t RequestsKept = 32;
    static constexpr u64 NullPageSize = 0x1000;

    void AddRequest(Request request, u64 address, u64 size, Result result);

    /// Counts a write to the null page. True for the process's first one.
    [[nodiscard]] bool CountNullWrite();

    /// Keeps what the first null write's thread did. It runs inside the JIT, so it takes no kernel
    /// lock.
    void KeepNullWrite(KProcess& process, u64 address, size_t size,
                       const Svc::ThreadContext& context);

    /// The kept write, the requests before it and what the alias region holds now. Empty without a
    /// null write. Takes kernel locks: for a thread in an SVC.
    [[nodiscard]] std::string Describe(KProcess& process) const;

private:
    struct Entry {
        Request request;
        u64 address;
        u64 size;
        u32 result;
    };

    struct NullWrite {
        u64 address{};
        size_t size{};
        Svc::ThreadContext context{};
        std::vector<u64> frames;
        std::vector<Entry> requests;
        u64 requests_made{};
    };

    std::vector<Entry> LastRequests() const;

    mutable std::mutex mutex;
    std::array<Entry, RequestsKept> requests{};
    u64 requests_made{};
    u64 null_writes{};
    NullWrite null_write{};
};

} // namespace Kernel
