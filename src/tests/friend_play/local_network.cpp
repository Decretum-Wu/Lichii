// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string_view>
#include <catch2/catch_test_macros.hpp>

#include "friend_play/local_network.h"

namespace {

using FriendPlay::LocalNetwork;

TEST_CASE("FriendPlay: LAN peers exclude the router and reserved hosts", "[friend_play]") {
    const LocalNetwork lan{"192.168.12.69", "192.168.12.65", 0xffffffc0, {}};
    REQUIRE(lan.Contains("192.168.12.66"));
    REQUIRE(lan.Contains("192.168.12.126"));
    for (const auto* ip : {"192.168.12.63", "192.168.12.64", "192.168.12.65", "192.168.12.69",
                           "192.168.12.127", "192.168.12.128", "192.168.13.66"}) {
        CAPTURE(ip);
        REQUIRE_FALSE(lan.Contains(ip));
    }
}

TEST_CASE("FriendPlay: LAN membership uses the full host-order mask", "[friend_play]") {
    const LocalNetwork lan{"172.31.34.22", {}, 0xfffff000, {}};
    REQUIRE(lan.Contains("172.31.32.1"));
    REQUIRE(lan.Contains("172.31.34.0"));
    REQUIRE(lan.Contains("172.31.34.255"));
    REQUIRE(lan.Contains("172.31.47.254"));
    REQUIRE_FALSE(lan.Contains("172.31.32.0"));
    REQUIRE_FALSE(lan.Contains("172.31.47.255"));
    REQUIRE_FALSE(lan.Contains("172.31.48.1"));
}

TEST_CASE("FriendPlay: only RFC1918 hosts qualify for LAN play", "[friend_play]") {
    LocalNetwork lan{"10.0.0.1", {}, 0xff000000, {}};
    REQUIRE(lan.Contains("10.255.255.254"));
    lan.local = "172.16.0.1";
    REQUIRE(lan.Contains("172.31.255.254"));
    REQUIRE_FALSE(lan.Contains("172.15.255.254"));
    REQUIRE_FALSE(lan.Contains("172.32.0.1"));
    lan.local = "172.32.0.1";
    REQUIRE_FALSE(lan.Contains("172.16.0.1"));
    for (const auto* ip : {"127.0.0.1", "169.254.1.1", "100.64.1.1", "192.0.2.1", "224.0.0.1"}) {
        CAPTURE(ip);
        lan.local = ip;
        lan.local.back() = '2';
        REQUIRE_FALSE(lan.Contains(ip));
    }
}

TEST_CASE("FriendPlay: missing or invalid subnet data fails closed", "[friend_play]") {
    REQUIRE_FALSE(LocalNetwork{}.Contains("10.0.0.2"));
    LocalNetwork lan{"10.0.0.1", {}, 0, {}};
    for (const auto mask : {0u, 0x00ffffffu, 0xff00ff00u, 0xfffffffeu, 0xffffffffu}) {
        CAPTURE(mask);
        lan.mask = mask;
        REQUIRE_FALSE(lan.Contains("10.0.0.2"));
    }
    lan.mask = 0xffffff00;
    for (const auto* ip : {"", "bad", "10.0.0.0", "10.0.0.255"}) {
        CAPTURE(ip);
        lan.local = ip;
        REQUIRE_FALSE(lan.Contains("10.0.0.2"));
    }
}

TEST_CASE("FriendPlay: peer IPv4 literals must be canonical and complete", "[friend_play]") {
    using namespace std::string_view_literals;
    const LocalNetwork lan{"10.0.0.1", {}, 0xff000000, {}};
    for (const auto ip : {""sv, "10"sv, "10.2"sv, "10.0.2"sv, "10.0.0.256"sv, "10.0.0.02"sv,
                          "10.0.0.+2"sv, "10.0.0.2 "sv, " 10.0.0.2"sv, "10.0.0.2:9"sv,
                          "10.0.0.2\0"sv, "10.0.0.2\0x"sv, "::ffff:10.0.0.2"sv}) {
        CAPTURE(ip);
        REQUIRE_FALSE(lan.Contains(ip));
    }
    REQUIRE(lan.Contains("10.0.0.2!"sv.substr(0, 8)));
}

} // namespace
