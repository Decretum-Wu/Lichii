// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace Common {

/// Logs which host allocator the process uses (mimalloc or the system allocator).
void HostAllocatorInit();

} // namespace Common
