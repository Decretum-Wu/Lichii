// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdlib>

#include "common/host_allocator.h"
#include "common/logging.h"

#if defined(_WIN32)
#include <mimalloc.h>
#elif defined(__linux__)
extern "C" const char* LichiiHostAllocatorName();
extern "C" int LichiiHostAllocatorVersion();
#endif

namespace Common {
namespace {
const char* DisableRedirectValue() {
    const char* const value = std::getenv("MIMALLOC_DISABLE_REDIRECT");
    return value != nullptr ? value : "";
}
} // Anonymous namespace

void HostAllocatorInit() {
#if defined(_WIN32)
    const int version = mi_version();
    void* const probe = std::malloc(16);
    const bool mimalloc = probe != nullptr && mi_is_in_heap_region(probe);
    std::free(probe);
    LOG_INFO(Common, "Host allocator: {} (mimalloc {}.{}.{}, MIMALLOC_DISABLE_REDIRECT='{}')",
             mimalloc ? "mimalloc" : "system", (version / 10000) % 100, (version / 100) % 100,
             version % 100, DisableRedirectValue());
#elif defined(__linux__)
    const int version = LichiiHostAllocatorVersion();
    LOG_INFO(Common, "Host allocator: {} (mimalloc {}.{}.{}, MIMALLOC_DISABLE_REDIRECT='{}')",
             LichiiHostAllocatorName(), (version / 10000) % 100, (version / 100) % 100,
             version % 100, DisableRedirectValue());
#else
    LOG_INFO(Common, "Host allocator: system");
#endif
}
} // namespace Common
