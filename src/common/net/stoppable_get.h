// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include "common/httplib.h"
#include "common/polyfill_thread.h"

namespace Common::Net {

/// Runs work on its own thread and returns its result, or nothing once stop is requested. The work
/// then goes on alone, into the program's exit too, so it may only use what it owns.
template <typename Work>
auto ResultUnlessStopped(Work work, const std::stop_token& stop)
    -> std::optional<decltype(work())> {
    struct State {
        std::mutex mutex;
        std::condition_variable changed;
        std::optional<decltype(work())> result;
    };
    const auto state = std::make_shared<State>();
    std::thread{[state, run = std::move(work)]() mutable {
        auto result = run();
        std::scoped_lock lock{state->mutex};
        state->result = std::move(result);
        state->changed.notify_all();
    }}.detach();

    const std::stop_callback wake{stop, [&state] {
                                      std::scoped_lock lock{state->mutex};
                                      state->changed.notify_all();
                                  }};
    std::unique_lock lock{state->mutex};
    state->changed.wait(lock, [&] { return state->result || stop.stop_requested(); });
    return stop.stop_requested() ? std::nullopt : std::move(state->result);
}

/// GETs url (scheme and host) + path, following redirects, and gives up once stop is requested.
/// configure sets up each client that is used, except for its socket options.
httplib::Result StoppableGet(std::string url, std::string path, const httplib::Headers& headers,
                             std::chrono::seconds connection_timeout,
                             const std::function<void(httplib::Client&)>& configure,
                             const std::stop_token& stop);

} // namespace Common::Net
