// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <vector>
#ifndef _WIN32
#include <csignal>
#endif

#include "common/net/stoppable_get.h"
#include "common/scope_exit.h"

namespace Common::Net {

namespace {

#ifndef _WIN32
/// Keeps a SIGPIPE of this thread, and of those it starts, from ending the program.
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

std::vector<std::string> FindAddresses(const std::string& host) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found{};
    if (getaddrinfo(host.c_str(), nullptr, &hints, &found) != 0) {
        return {};
    }
    std::vector<std::string> addresses;
    for (const addrinfo* entry = found; entry; entry = entry->ai_next) {
        std::array<char, NI_MAXHOST> text{};
        if (getnameinfo(entry->ai_addr, static_cast<socklen_t>(entry->ai_addrlen), text.data(),
                        static_cast<socklen_t>(text.size()), nullptr, 0, NI_NUMERICHOST) == 0) {
            addresses.emplace_back(text.data());
        }
    }
    freeaddrinfo(found);
    return addresses;
}

httplib::Result SendUnlessStopped(httplib::Client& client, const httplib::Request& request,
                                  const std::stop_token& stop) {
    std::mutex mutex;
    std::condition_variable changed;
    bool sent = false;
    // httplib forgets a stop that comes before the request has its connection, so it is repeated
    // until the request is over.
    std::jthread stopper{[&] {
        std::unique_lock lock{mutex};
        changed.wait(lock, [&] { return sent || stop.stop_requested(); });
        while (!sent) {
            lock.unlock();
            client.stop();
            lock.lock();
            changed.wait_for(lock, std::chrono::milliseconds{10}, [&] { return sent; });
        }
    }};
    SCOPE_EXIT {
        std::scoped_lock lock{mutex};
        sent = true;
        changed.notify_all();
    };
    const std::stop_callback wake{stop, [&] {
                                      std::scoped_lock lock{mutex};
                                      changed.notify_all();
                                  }};
    return client.send(request);
}

/// Points url and path at the target of a redirect. False when it is none that can be followed.
bool FollowRedirect(const httplib::Response& response, std::string& url, std::string& path) {
    constexpr std::array redirects{301, 302, 303, 307, 308};
    if (std::ranges::find(redirects, response.status) == redirects.end()) {
        return false;
    }
    std::string location = response.get_header_value("Location");
    location.resize((std::min)(location.find('#'), location.size()));
    if (location.starts_with('/') && !location.starts_with("//")) {
        path = std::move(location);
        return true;
    }
    if (!location.starts_with("https://") && !location.starts_with("http://")) {
        return false;
    }
    const auto host_end = location.find_first_of("/?", location.find("://") + 3);
    url = location.substr(0, host_end);
    path = host_end == std::string::npos ? "" : location.substr(host_end);
    if (!path.starts_with('/')) {
        path.insert(0, 1, '/');
    }
    return true;
}

} // namespace

httplib::Result StoppableGet(std::string url, std::string path, const httplib::Headers& headers,
                             const std::function<void(httplib::Client&)>& configure,
                             const std::stop_token& stop) {
#ifndef _WIN32
    // A stop closes the socket, and TLS then still writes its goodbye to it.
    const HoldBrokenPipe hold_broken_pipe;
#endif
    httplib::Request request;
    request.method = "GET";
    request.headers = headers;

    // httplib would follow a redirect to another host with a client that a stop can't reach.
    constexpr int max_requests = 10;
    for (int i = 0; i < max_requests; ++i) {
        httplib::Client client{url};
        configure(client);
        // The target of a redirect is already encoded.
        client.set_path_encode(i == 0);
        request.path = path;
        if (!stop.stop_possible()) {
            client.set_follow_location(true);
            return client.send(request);
        }

        // httplib would hold the client's lock for as long as a dead name server takes, 20 s on
        // Linux, and a stop needs that lock.
        const auto addresses =
            ResultUnlessStopped([host = client.host()] { return FindAddresses(host); }, stop);
        httplib::Result result{nullptr, httplib::Error::Connection};
        if (addresses) {
            for (const auto& address : *addresses) {
                client.set_hostname_addr_map({{client.host(), address}});
                result = SendUnlessStopped(client, request, stop);
                if (stop.stop_requested() ||
                    (result.error() != httplib::Error::Connection &&
                     result.error() != httplib::Error::ConnectionTimeout)) {
                    break;
                }
            }
        }
        if (stop.stop_requested()) {
            return httplib::Result{nullptr, httplib::Error::Canceled};
        }
        if (!result || !FollowRedirect(*result, url, path)) {
            return result;
        }
    }
    return httplib::Result{nullptr, httplib::Error::ExceedRedirectCount};
}

} // namespace Common::Net
