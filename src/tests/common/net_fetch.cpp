// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <csignal>
#include <memory>
#include <optional>
#include <semaphore>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "common/httplib.h"
#include "common/net/net.h"
#include "common/net/stoppable_get.h"
#include "common/scope_exit.h"

using namespace std::chrono_literals;

TEST_CASE("A stop ends a request that gets no answer", "[common][net]") {
    std::binary_semaphore asked{0};
    std::binary_semaphore answer{0};
    httplib::Server server;
    server.Get("/", [&](const httplib::Request&, httplib::Response& response) {
        asked.release();
        (void)answer.try_acquire_for(30s);
        response.set_content("late", "text/plain");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::jthread listener{[&] { server.listen_after_bind(); }};
    SCOPE_EXIT {
        answer.release();
        server.stop();
    };

    Common::Net::RequestResult result{.body = "unset"};
    std::jthread request{[&](std::stop_token stop) {
        result = Common::Net::Fetch(fmt::format("http://127.0.0.1:{}", port), "/", stop);
    }};
    REQUIRE(asked.try_acquire_for(10s));

    const auto start = std::chrono::steady_clock::now();
    request.request_stop();
    request.join();
    // Without the stop it waits for the read timeout, 15 s.
    CHECK(std::chrono::steady_clock::now() - start < 5s);
    CHECK_FALSE(result.body.has_value());
}

TEST_CASE("A stop ends a request at any moment, also on another host", "[common][net]") {
    std::atomic<bool> hold{};
    httplib::Server target;
    target.Get("/a b", [&](const httplib::Request&, httplib::Response& response) {
        for (int i = 0; hold && i < 30'000; ++i) {
            std::this_thread::sleep_for(1ms);
        }
        response.set_content("target", "text/plain");
    });
    const int target_port = target.bind_to_any_port("127.0.0.1");
    REQUIRE(target_port > 0);
    httplib::Server server;
    server.Get("/", [&](const httplib::Request&, httplib::Response& response) {
        response.set_redirect(fmt::format("http://localhost:{}/a%20b", target_port));
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::jthread target_listener{[&] { target.listen_after_bind(); }};
    std::jthread listener{[&] { server.listen_after_bind(); }};
    SCOPE_EXIT {
        hold = false;
        server.stop();
        target.stop();
    };
    const auto url = fmt::format("http://127.0.0.1:{}", port);
    server.wait_until_ready();
    target.wait_until_ready();

    std::stop_source never;
    CHECK(Common::Net::Fetch(url, "/", never.get_token()).body == "target");

    hold = true;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; ++i) {
        std::jthread request{[&](std::stop_token stop) {
            CHECK_FALSE(Common::Net::Fetch(url, "/", stop).body.has_value());
        }};
        std::this_thread::sleep_for(i * 100us);
    }
    // A stop that gets lost waits for the read timeout, 15 s.
    CHECK(std::chrono::steady_clock::now() - start < 10s);
}

TEST_CASE("A stop ends the connecting and the TLS handshake", "[common][net]") {
    // Never accepts. Linux and Windows fill its queue differently, so either may happen: the
    // connection is not made, or it is and TLS gets no answer.
    const socket_t listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    REQUIRE(listener != INVALID_SOCKET);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(address);
    REQUIRE(bind(listener, reinterpret_cast<sockaddr*>(&address), size) == 0);
    REQUIRE(listen(listener, 1) == 0);
    REQUIRE(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    SCOPE_EXIT {
        httplib::detail::close_socket(listener);
    };
    const auto url = fmt::format("https://127.0.0.1:{}", ntohs(address.sin_port));

    for (int i = 0; i < 6; ++i) {
        std::optional<std::string> body{"unset"};
        std::jthread request{[&](std::stop_token stop) {
            body = Common::Net::Fetch(url, "/", stop).body;
        }};
        std::this_thread::sleep_for(200ms);
        const auto start = std::chrono::steady_clock::now();
        request.request_stop();
        request.join();
        // Without the stop either takes 15 s.
        CHECK(std::chrono::steady_clock::now() - start < 1s);
        CHECK_FALSE(body.has_value());
    }
}

TEST_CASE("A stop does not wait for a name lookup", "[common][net]") {
    struct Lookup {
        std::binary_semaphore started{0};
        std::binary_semaphore answer{0};
    };
    const auto lookup = std::make_shared<Lookup>();
    const auto look_up = [lookup] {
        lookup->started.release();
        return lookup->answer.try_acquire_for(30s);
    };

    std::optional<bool> result{false};
    std::jthread request{[&](std::stop_token stop) {
        result = Common::Net::ResultUnlessStopped(look_up, stop);
    }};
    REQUIRE(lookup->started.try_acquire_for(10s));
    const auto start = std::chrono::steady_clock::now();
    request.request_stop();
    request.join();
    CHECK(std::chrono::steady_clock::now() - start < 5s);
    CHECK_FALSE(result.has_value());
    lookup->answer.release();

    CHECK(Common::Net::ResultUnlessStopped([] { return true; }, {}) == true);
}

TEST_CASE("A stopped TLS request does not end the program", "[common][net]") {
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{EVP_RSA_gen(2048), EVP_PKEY_free};
    const std::unique_ptr<X509, decltype(&X509_free)> certificate{X509_new(), X509_free};
    REQUIRE(key);
    REQUIRE(certificate);
    X509_gmtime_adj(X509_getm_notBefore(certificate.get()), 0);
    X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 3600);
    X509_set_pubkey(certificate.get(), key.get());
    REQUIRE(X509_sign(certificate.get(), key.get(), EVP_sha256()) != 0);

    std::binary_semaphore asked{0};
    std::binary_semaphore answer{0};
    httplib::SSLServer server{[&](httplib::tls::ctx_t context) {
        auto* const ssl = static_cast<SSL_CTX*>(context);
        return SSL_CTX_use_certificate(ssl, certificate.get()) == 1 &&
               SSL_CTX_use_PrivateKey(ssl, key.get()) == 1;
    }};
    REQUIRE(server.is_valid());
    server.Get("/", [&](const httplib::Request&, httplib::Response&) {
        asked.release();
        (void)answer.try_acquire_for(30s);
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::jthread listener{[&] { server.listen_after_bind(); }};
#ifndef _WIN32
    // The server ignores it for the whole program, which Lichii does not.
    const auto previous = std::signal(SIGPIPE, SIG_DFL);
#endif
    SCOPE_EXIT {
#ifndef _WIN32
        std::signal(SIGPIPE, previous);
#endif
        answer.release();
        server.stop();
    };

    httplib::Error error{};
    std::jthread request{[&](std::stop_token stop) {
        const auto configure = [](httplib::Client& client) {
            client.enable_server_certificate_verification(false);
            client.set_read_timeout(15s);
        };
        error = Common::Net::StoppableGet(fmt::format("https://127.0.0.1:{}", port), "/", {},
                                          15s, configure, stop)
                    .error();
    }};
    REQUIRE(asked.try_acquire_for(10s));

    const auto start = std::chrono::steady_clock::now();
    request.request_stop();
    request.join();
    CHECK(std::chrono::steady_clock::now() - start < 5s);
    CHECK(error != httplib::Error::Success);
}
