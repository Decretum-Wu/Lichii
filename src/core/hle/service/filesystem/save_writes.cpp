// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <utility>

#include "core/hle/service/filesystem/save_writes.h"

namespace Service::FileSystem {
namespace {
std::mutex g_mutex;
std::condition_variable_any g_all_done;
size_t g_changing{};
bool g_closed{};
} // namespace

SaveWrites::~SaveWrites() {
    Done();
}

bool SaveWrites::Begin() {
    std::scoped_lock lock{g_mutex};
    if (changing) {
        return true;
    }
    if (g_closed) {
        return false;
    }
    changing = true;
    ++g_changing;
    return true;
}

void SaveWrites::Done() {
    std::scoped_lock lock{g_mutex};
    if (std::exchange(changing, false) && --g_changing == 0) {
        g_all_done.notify_all();
    }
}

bool SaveWrites::CloseWhenDone(std::chrono::milliseconds timeout, std::stop_token stop) {
    std::unique_lock lock{g_mutex};
    const bool done = g_all_done.wait_for(lock, stop, timeout, [] { return g_changing == 0; });
    if (stop.stop_requested()) {
        return false;
    }
    g_closed = true;
    return done;
}

void SaveWrites::Reopen() {
    std::scoped_lock lock{g_mutex};
    g_closed = false;
}

} // namespace Service::FileSystem
