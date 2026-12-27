// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <memory>
#include <span>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/ssl/ssl_backend.h"

TEST_CASE("SSL returns the configured host name before a handshake", "[core][ssl]") {
    std::unique_ptr<Service::SSL::SSLConnectionBackend> backend;
    REQUIRE(Service::SSL::CreateSSLConnectionBackend(&backend).IsSuccess());
    REQUIRE(backend->SetHostName("first.invalid").IsSuccess());
    REQUIRE(backend->SetHostName("example.invalid").IsSuccess());

    std::array<u8, 32> data;
    data.fill(0xa5);
    u32 size{};
    REQUIRE(backend->GetHostName(data, &size).IsSuccess());
    CHECK(size == 15);
    CHECK(std::string_view{reinterpret_cast<const char*>(data.data()), 15} == "example.invalid");
    CHECK(data[15] == 0);
    CHECK(data[16] == 0xa5);

    data.fill(0xa5);
    size = 0;
    REQUIRE(backend->GetHostName(std::span{data}.first(4), &size).IsSuccess());
    CHECK(size == 15);
    CHECK(std::string_view{reinterpret_cast<const char*>(data.data()), 3} == "exa");
    CHECK(data[3] == 0);
    CHECK(data[4] == 0xa5);

    size = 0;
    REQUIRE(backend->GetHostName({}, &size).IsSuccess());
    CHECK(size == 15);
}
