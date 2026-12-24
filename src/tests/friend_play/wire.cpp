// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "friend_play/wire.h"

using namespace FriendPlay;

namespace {

Key Filled(u8 value) {
    Key key;
    key.fill(value);
    return key;
}

} // namespace

TEST_CASE("FriendPlay: frames open once, in any order, from the right side only", "[friend_play]") {
    Channel host{Filled(1), Filled(2)};
    Channel guest{Filled(2), Filled(1)};
    const Bytes text{'D', 1, 2, 3};
    const auto first = host.Seal(text);
    const auto second = host.Seal(text);

    REQUIRE(first != second);
    REQUIRE(guest.Open(second).data == text);
    REQUIRE(guest.Open(first).data == text);
    REQUIRE(guest.Open(first).status == Channel::Status::Replayed);
    REQUIRE(guest.Open(second).status == Channel::Status::Replayed);
    REQUIRE(host.Open(first).status == Channel::Status::Unreadable);

    for (std::size_t i = 0; i < first.size(); ++i) {
        auto changed = first;
        changed[i] ^= 1;
        REQUIRE(guest.Open(changed).status == Channel::Status::Unreadable);
    }
    REQUIRE(guest.Open(View{first}.first(Channel::Overhead)).status == Channel::Status::Unreadable);
}

TEST_CASE("FriendPlay: a frame older than the replay window stays rejected", "[friend_play]") {
    Channel host{Filled(1), Filled(2)};
    Channel guest{Filled(2), Filled(1)};
    const auto late = host.Seal(Bytes{'x'});
    const auto opened = host.Seal(Bytes{'x'});
    REQUIRE(guest.Open(opened).status == Channel::Status::Ok);
    for (int i = 0; i < 1024; ++i) {
        REQUIRE(guest.Open(host.Seal(Bytes{'x'})).status == Channel::Status::Ok);
    }
    REQUIRE(guest.Open(late).status == Channel::Status::Replayed);
    REQUIRE(guest.Open(opened).status == Channel::Status::Replayed);
}

TEST_CASE("FriendPlay: every frame has its own nonce and each direction its own key",
          "[friend_play]") {
    Channel host{Filled(1), Filled(2)};
    for (u64 i = 1; i <= 5000; ++i) {
        REQUIRE(GetBE(View{host.Seal(Bytes{'x'})}.first(8)) == i);
    }
    REQUIRE_THROWS(Channel{Filled(1), Filled(1)});
}

TEST_CASE("FriendPlay: both players finish the handshake whichever packets are lost",
          "[friend_play]") {
    constexpr int Lossy = 12;
    for (u32 lost = 0; lost < 1U << Lossy; ++lost) {
        for (const int late : {0, 1, 4}) { // Rounds before the second player starts asking
            std::array<Handshake, 2> players;
            int sent{};
            const auto send = [&](std::size_t to, const std::optional<Bytes>& body) {
                const bool arrives = body && (sent >= Lossy || !(lost >> sent & 1));
                sent += body.has_value();
                return arrives ? players[to].Receive(*body) : std::nullopt;
            };
            int round{};
            while (!players[0].Complete() || !players[1].Complete()) {
                REQUIRE(round < late + Lossy + 2);
                for (const std::size_t from : {0, 1}) {
                    if (from == 0 || round >= late) {
                        const auto answer = send(1 - from, players[from].Ask());
                        REQUIRE_FALSE(send(from, answer));
                    }
                }
                ++round;
            }
            REQUIRE_FALSE(players[0].Ask());
            REQUIRE_FALSE(players[1].Ask());
        }
    }
}

TEST_CASE("FriendPlay: game traffic alone doesn't confirm that the friend reads us",
          "[friend_play]") {
    Handshake player;
    REQUIRE_FALSE(player.Receive(Bytes{'D', 0, 0, 0, 1, 0, 9}));
    REQUIRE(player.Heard());
    REQUIRE_FALSE(player.Complete());
    REQUIRE(player.Ask());
}

TEST_CASE("FriendPlay: only public addresses are exchanged", "[friend_play]") {
    for (const char* ip :
         {"127.0.0.1", "10.0.0.1", "192.168.0.1", "172.31.0.1", "100.64.0.1", "169.254.0.1",
          "0.0.0.0", "224.0.0.1", "255.255.255.255", "198.18.0.1", "::1", "localhost", ""}) {
        REQUIRE_FALSE(IsPublic({ip, 5000}));
    }
    REQUIRE_FALSE(IsPublic({"1.1.1.1", 443}));
    REQUIRE(IsPublic({"1.1.1.1", 1024}));
    REQUIRE(IsPublic({"172.32.0.1", 65535}));
}

TEST_CASE("FriendPlay: STUN messages round trip and reject damage", "[friend_play]") {
    const Endpoint address{"11.0.0.1", 40000};
    const auto id = Stun::NewId();
    const Bytes key{1, 2, 3};
    const auto raw = Stun::Encode(
        Stun::Allocate, id,
        {{Stun::MappedAddress, Stun::EncodeAddress(address)}, {Stun::Payload, {1, 2, 3, 4, 5}}},
        key);
    auto message = Stun::Decode(raw, key);
    REQUIRE(message);
    REQUIRE(message->id == id);
    REQUIRE(message->fields[Stun::Payload] == Bytes{1, 2, 3, 4, 5});
    REQUIRE(Stun::DecodeAddress(message->fields[Stun::MappedAddress]) == address);
    REQUIRE_FALSE(Stun::Decode(raw, Bytes{1, 2, 4}));
    REQUIRE_FALSE(Stun::Decode(Stun::Encode(Stun::Bind, id, {}), key));
    for (std::size_t size = 0; size < raw.size(); ++size) {
        REQUIRE_FALSE(Stun::Decode(View{raw}.first(size), key));
    }
    // XOR-MAPPED-ADDRESS from RFC 5769, section 2.2
    REQUIRE(Stun::EncodeAddress({"192.0.2.1", 32853}) ==
            Bytes{0, 1, 0xa1, 0x47, 0xe1, 0x12, 0xa6, 0x43});
}
