// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <span>

#include "common/common_types.h"

namespace Recompiler {

/// Answers an access to a protected page from built code, outside the signal and on the thread and
/// stack that made it. True: the page is open now, and the access is made again.
using FaultHandler = std::function<bool(u64 address, bool write)>;

/// Sends the faults of a range of built code to a handler until it is destroyed.
class FaultRange {
public:
    FaultRange(std::span<const u8> code, FaultHandler handler);
    ~FaultRange();
    FaultRange(const FaultRange&) = delete;
    FaultRange& operator=(const FaultRange&) = delete;

private:
    size_t slot;
};

} // namespace Recompiler
