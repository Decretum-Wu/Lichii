// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <vector>
#ifndef _WIN32
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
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

/// How often waiting for a connection looks for a stop, and a stop is repeated.
constexpr std::chrono::milliseconds stop_interval{10};

/// A socket, or another handle of one, that is closed with this object.
class OwnedSocket {
public:
    explicit OwnedSocket(socket_t socket_ = INVALID_SOCKET) : socket{socket_} {}
    ~OwnedSocket() {
        if (socket == INVALID_SOCKET) {
            return;
        }
#ifdef _WIN32
        closesocket(socket);
#else
        close(socket);
#endif
    }
    OwnedSocket(OwnedSocket&& other) noexcept
        : socket{std::exchange(other.socket, INVALID_SOCKET)} {}
    OwnedSocket& operator=(OwnedSocket&& other) noexcept {
        std::swap(socket, other.socket);
        return *this;
    }

    static OwnedSocket Duplicate(socket_t other) {
#ifdef _WIN32
        WSAPROTOCOL_INFOW info{};
        if (WSADuplicateSocketW(other, GetCurrentProcessId(), &info) != 0) {
            return OwnedSocket{};
        }
        return OwnedSocket{WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO,
                                      &info, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT)};
#else
        return OwnedSocket{fcntl(other, F_DUPFD_CLOEXEC, 0)};
#endif
    }

    bool IsValid() const {
        return socket != INVALID_SOCKET;
    }

    bool SetNonBlocking() const {
#ifdef _WIN32
        u_long enabled = 1;
        return ioctlsocket(socket, FIONBIO, &enabled) == 0;
#else
        return fcntl(socket, F_SETFL, O_NONBLOCK) == 0;
#endif
    }

    /// Ends the connection for every handle of the socket, and any wait on it.
    void Interrupt() const {
#ifdef _WIN32
        // Windows goes on waiting for a socket that is shut down.
        shutdown(socket, SD_BOTH);
        CancelIoEx(reinterpret_cast<HANDLE>(socket), nullptr);
#else
        shutdown(socket, SHUT_RDWR);
#endif
    }

    socket_t socket;
};

struct Address {
    std::string text;
    sockaddr_storage storage{};
    socklen_t size{};
};

std::vector<Address> FindAddresses(const std::string& host, int port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found{};
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &found) != 0) {
        return {};
    }
    std::vector<Address> addresses;
    for (const addrinfo* entry = found; entry; entry = entry->ai_next) {
        Address address;
        address.size = static_cast<socklen_t>(entry->ai_addrlen);
        std::memcpy(&address.storage, entry->ai_addr, entry->ai_addrlen);
        std::array<char, NI_MAXHOST> text{};
        if (getnameinfo(entry->ai_addr, address.size, text.data(),
                        static_cast<socklen_t>(text.size()), nullptr, 0, NI_NUMERICHOST) == 0) {
            address.text = text.data();
            addresses.push_back(std::move(address));
        }
    }
    freeaddrinfo(found);
    return addresses;
}

/// Tries a connection of its own. A stop can't end the one httplib makes on every system, so
/// httplib only gets to connect to a server that has just answered.
bool Answers(const Address& address, std::chrono::seconds timeout, const std::stop_token& stop) {
    const OwnedSocket connection{::socket(address.storage.ss_family, SOCK_STREAM, IPPROTO_TCP)};
    if (!connection.IsValid() || !connection.SetNonBlocking()) {
        return false;
    }
    if (connect(connection.socket, reinterpret_cast<const sockaddr*>(&address.storage),
                address.size) == 0) {
        return true;
    }
#ifdef _WIN32
    if (WSAGetLastError() != WSAEWOULDBLOCK) {
        return false;
    }
#else
    if (errno != EINPROGRESS) {
        return false;
    }
#endif
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline) {
        pollfd state{.fd = connection.socket, .events = POLLOUT, .revents = 0};
#ifdef _WIN32
        const int ready = WSAPoll(&state, 1, static_cast<int>(stop_interval.count()));
#else
        const int ready = poll(&state, 1, static_cast<int>(stop_interval.count()));
#endif
        if (ready > 0) {
            int error{};
            socklen_t size = sizeof(error);
            return getsockopt(connection.socket, SOL_SOCKET, SO_ERROR,
                              reinterpret_cast<char*>(&error), &size) == 0 &&
                   error == 0;
        }
    }
    return false;
}

httplib::Result SendUnlessStopped(httplib::Client& client, const httplib::Request& request,
                                  const std::stop_token& stop) {
    std::mutex mutex;
    std::condition_variable changed;
    bool sent = false;
    OwnedSocket connection;
    // httplib's own stop waits for its lock, which it holds while it connects and through the TLS
    // handshake, so this keeps a handle of the socket. A handle of our own can't become another
    // connection's when httplib closes its one.
    client.set_socket_options([&](socket_t socket) {
        httplib::default_socket_options(socket);
        std::scoped_lock lock{mutex};
        connection = OwnedSocket::Duplicate(socket);
    });
    // Repeated until the request is over, as the socket may not be there or connected yet.
    std::jthread stopper{[&] {
        std::unique_lock lock{mutex};
        changed.wait(lock, [&] { return sent || stop.stop_requested(); });
        while (!sent) {
            if (connection.IsValid()) {
                connection.Interrupt();
            }
            changed.wait_for(lock, stop_interval, [&] { return sent; });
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
                             std::chrono::seconds connection_timeout,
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
        client.set_connection_timeout(connection_timeout);
        configure(client);
        // The target of a redirect is already encoded.
        client.set_path_encode(i == 0);
        request.path = path;
        if (!stop.stop_possible()) {
            client.set_follow_location(true);
            return client.send(request);
        }

        // A dead name server takes 20 s on Linux, and nothing can end the lookup.
        const auto addresses = ResultUnlessStopped(
            [host = client.host(), port = client.port()] { return FindAddresses(host, port); },
            stop);
        httplib::Result result{nullptr, httplib::Error::Connection};
        if (addresses) {
            for (const auto& address : *addresses) {
                if (!Answers(address, connection_timeout, stop)) {
                    if (stop.stop_requested()) {
                        break;
                    }
                    continue;
                }
                client.set_hostname_addr_map({{client.host(), address.text}});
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
