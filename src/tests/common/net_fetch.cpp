// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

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
#include "common/net/stoppable_send.h"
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
        httplib::Client client{fmt::format("https://127.0.0.1:{}", port)};
        client.enable_server_certificate_verification(false);
        client.set_read_timeout(15s);
        httplib::Request get;
        get.method = "GET";
        get.path = "/";
        error = Common::Net::StoppableSend(client, std::move(get), stop).error();
    }};
    REQUIRE(asked.try_acquire_for(10s));

    const auto start = std::chrono::steady_clock::now();
    request.request_stop();
    request.join();
    CHECK(std::chrono::steady_clock::now() - start < 5s);
    CHECK(error != httplib::Error::Success);
}
