// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#ifndef _WIN32
#include <csignal>
#endif

#include "common/httplib.h"
#include "common/polyfill_thread.h"

namespace Common::Net {

#ifndef _WIN32
/// Keeps a SIGPIPE of this thread from ending the program, and drops it.
class HoldBrokenPipe {
public:
    HoldBrokenPipe() {
        sigemptyset(&pipe);
        sigaddset(&pipe, SIGPIPE);
        already_pending = IsPending();
        pthread_sigmask(SIG_BLOCK, &pipe, &previous);
    }
    ~HoldBrokenPipe() {
        if (!already_pending && IsPending()) {
            int signal{};
            sigwait(&pipe, &signal);
        }
        pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    }
    HoldBrokenPipe(const HoldBrokenPipe&) = delete;
    HoldBrokenPipe& operator=(const HoldBrokenPipe&) = delete;

private:
    static bool IsPending() {
        sigset_t pending;
        sigpending(&pending);
        return sigismember(&pending, SIGPIPE) == 1;
    }

    sigset_t pipe;
    sigset_t previous;
    bool already_pending;
};
#endif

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

inline bool HasAddress(const std::string& host) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addresses{};
    if (getaddrinfo(host.c_str(), nullptr, &hints, &addresses) != 0) {
        return false;
    }
    freeaddrinfo(addresses);
    return true;
}

/// Sends a request and gives up on it when stop is requested. httplib holds the client's lock
/// while it connects, so a stop waits for the connection timeout at most. It would also hold it
/// for as long as a dead name server takes, 20 s on Linux, so the host is looked up here first.
inline httplib::Result StoppableSend(httplib::Client& client, httplib::Request request,
                                     const std::stop_token& stop) {
#ifndef _WIN32
    // The stop closes the socket, and TLS then still writes its goodbye to it.
    const HoldBrokenPipe hold_broken_pipe;
#endif
    request.download_progress = [&stop](std::size_t, std::size_t) {
        return !stop.stop_requested();
    };
    const std::stop_callback close{stop, [&client] { client.stop(); }};
    if (stop.stop_possible()) {
        const auto found =
            ResultUnlessStopped([host = client.host()] { return HasAddress(host); }, stop);
        if (!found) {
            return httplib::Result{nullptr, httplib::Error::Canceled};
        }
        if (!*found) {
            return httplib::Result{nullptr, httplib::Error::Connection};
        }
    }
    return client.send(request);
}

} // namespace Common::Net
