// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "friend_play/direct.h"

namespace {
using namespace FriendPlay;
using namespace std::chrono_literals;

TEST_CASE("FriendPlay: direct attempts stop during play except for bounded recovery",
          "[friend_play]") {
    using Action = DirectRetry::Action;
    DirectRetry retry;
    auto now = DirectRetry::Time{} + 1h;
    REQUIRE(retry.Poll(now, true) == Action::Probe);
    REQUIRE(retry.Poll(now + 9999ms, true) == Action::Wait);
    REQUIRE(retry.Poll(now + 10s, true) == Action::Reopen);
    REQUIRE(retry.Poll(now + 13s, true) == Action::Probe);
    REQUIRE(retry.Poll(now + 23s, true) == Action::Probe);
    retry.SetPlaying(true);
    CHECK(retry.Poll(now + 1h, true) == Action::Wait);
    now += 1h;
    retry.Lost(now);
    CHECK(retry.Poll(now, true) == Action::Probe);
    CHECK(retry.Poll(now + 9999ms, true) == Action::Wait);
    CHECK(retry.Poll(now + 10s, true) == Action::Probe);
    CHECK(retry.Poll(now + 1h, true) == Action::Wait);
    retry.Lost(now + 2h);
    CHECK(retry.Poll(now + 2h, true) == Action::Probe);
    retry.Connected();
    CHECK(retry.Poll(now + 3h, true) == Action::Wait);
    retry.SetPlaying(false);
    CHECK(retry.Poll(now + 3h, true) == Action::Probe);
}

TEST_CASE("FriendPlay: returning a challenge proves only its actual destination", "[friend_play]") {
    const auto now = DirectPaths::Time{} + 1h;
    const Endpoint advertised{"11.77.0.2", 4000};
    const Endpoint reflected{"11.77.0.2", 61001};
    DirectPaths paths;
    paths.Update({}, advertised, {});
    paths.Start(now);
    Bytes question;
    paths.Tick(now, [&](const Endpoint& to, View data) {
        REQUIRE(to == advertised);
        question.assign(data.begin(), data.end());
    });
    REQUIRE(question.size() == 9);
    question[0] = '!';
    const auto discard = [](const Endpoint&, View) {};
    paths.Authenticated(reflected, question, now + 5ms, discard);
    REQUIRE_FALSE(paths.Best(now + 5ms));
    paths.Tick(now + 10ms, [&](const Endpoint& to, View data) {
        REQUIRE(to == reflected);
        question.assign(data.begin(), data.end());
    });
    question[0] = '!';
    paths.Authenticated(reflected, question, now + 20ms, discard);
    paths.Update({}, advertised, {});
    REQUIRE(paths.Best(now + 20ms));
    REQUIRE(paths.Best(now + 20ms)->kind == PathKind::Learned);
    paths.Authenticated(reflected, question, now + 900ms, discard);
    REQUIRE_FALSE(paths.Best(now + 1100ms));
}

TEST_CASE("FriendPlay: only eligible direct paths are probed, local first", "[friend_play]") {
    DirectPaths paths;
    const LocalNetwork network{"192.168.3.8", "192.168.3.1", 0xffffff00, "2606:1234::1"};
    const Endpoint primary{"11.77.0.2", 4000};
    const Endpoint other{"11.77.0.2", 4001};
    const Endpoint local{"192.168.3.9", 5000};
    const Endpoint global{"2606:1234::2", 6000};
    paths.Update(network, primary,
                 {{"127.0.0.1", 4444},
                  {"192.168.3.255", 4000},
                  {"192.168.4.2", 4000},
                  {"192.168.3.8", 4000},
                  {"192.168.3.1", 4000},
                  {"fe80::4", 6000},
                  {"2606:1234::2", 443},
                  {"11.77.0.3", 5000},
                  other,
                  global,
                  local});
    const auto now = DirectPaths::Time{} + 1h;
    paths.Start(now);
    std::vector<Endpoint> sent;
    paths.Tick(now, [&](const Endpoint& to, View) { sent.push_back(to); });
    const std::vector<Endpoint> wanted{local, global, primary, other};
    REQUIRE(sent == wanted);
    paths.Tick(now + 2s, [&](const Endpoint&, View) { FAIL("Unbounded retry"); });
    CHECK_FALSE(IsGlobalIPv6({"::ffff:11.77.0.2", 4444}));
    CHECK_FALSE(IsGlobalIPv6({"2001:db8::1", 4444}));
    CHECK_FALSE(IsGlobalIPv6({"ff02::1", 4444}));
}

TEST_CASE("FriendPlay: only authenticated fresh packets can invite a return check",
          "[friend_play]") {
    Key a{}, b{};
    a.fill(1);
    b.fill(2);
    Channel host{a, b}, guest{b, a};
    const Endpoint actual{"11.77.0.2", 61001};
    const Endpoint replayed{"11.77.0.2", 61002};
    const auto now = DirectPaths::Time{} + 1h;
    DirectPaths paths;
    const Bytes request{'?', 0, 0, 0, 0, 0, 0, 0, 1};
    const auto frame = guest.Seal(request);
    std::vector<Bytes> replies;
    auto receive = [&](const Endpoint& from, View data) {
        const auto [status, body] = host.Open(data);
        if (status == Channel::Status::Ok) {
            paths.Authenticated(from, body, now, [&](const Endpoint& to, View message) {
                REQUIRE(to == actual);
                replies.emplace_back(message.begin(), message.end());
            });
        }
        return status;
    };
    CHECK(receive(replayed, request) == Channel::Status::Unreadable);
    REQUIRE_FALSE(paths.Listed(replayed));
    REQUIRE(receive(actual, frame) == Channel::Status::Ok);
    REQUIRE(replies.size() == 2);
    CHECK(replies[0].front() == '!');
    CHECK(replies[1].front() == '?');
    REQUIRE_FALSE(paths.Best(now));
    REQUIRE(receive(replayed, frame) == Channel::Status::Replayed);
    REQUIRE_FALSE(paths.Listed(replayed));
    replies[1].front() = '!';
    REQUIRE(receive(actual, guest.Seal(replies[1])) == Channel::Status::Ok);
    REQUIRE(paths.Best(now));
    CHECK(paths.Best(now)->peer == actual);
}

TEST_CASE("FriendPlay: starting a game cancels the lobby probe window", "[friend_play]") {
    const auto now = DirectPaths::Time{} + 1h;
    DirectPaths paths;
    paths.Update({}, Endpoint{"11.77.0.2", 4000}, {});
    paths.Start(now);
    paths.Stop();
    paths.Tick(now + 50ms, [](const Endpoint&, View) { FAIL("Unexpected direct probe"); });
    DirectRetry retry;
    retry.SetPlaying(true);
    CHECK(retry.Poll(now, false) == DirectRetry::Action::Probe);
    CHECK(retry.Poll(now + 10s, false) == DirectRetry::Action::Wait);
    retry.SetPlaying(false);
    CHECK(retry.Poll(now + 10s, false) == DirectRetry::Action::Probe);
    CHECK(retry.Poll(now + 10001ms, false) == DirectRetry::Action::Wait);
}
} // namespace
