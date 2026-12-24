// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace FriendPlay {

struct Game {
    std::string title_id; // 16 uppercase hexadecimal digits
    std::string version;
    bool operator==(const Game&) const = default;
};

// Room to open (host) or join (guest) on 127.0.0.1:port.
struct Launch {
    bool host{};
    std::string room_password;
    std::uint16_t port{};
};

enum class EndReason {
    Disconnected,       // Disconnect() was called
    SignInFailed,       // Denied, timed out, or refused
    ServiceUnavailable, // play.zortos.me can't be reached or refused a request
    FriendLeft,         // The party ended
    FriendUnreachable,  // Linked, but nothing from the friend arrived on any route
    VersionMismatch,    // "Both players need the same Lichii version"
};

// Called on library threads, one at a time. Queue them to the UI thread and return.
struct Events {
    std::function<void(const std::string& url)> open_browser;
    std::function<void()> connected;
    std::function<void(const Launch&)> launch;
    std::function<void(EndReason)> ended; // Always the last event, sent exactly once
};

class Transport;

struct Service {
    std::string host = "play.zortos.me";
    std::uint16_t port = 443;
    std::string ca_file;          // Tests only: trust this instead of the system roots
    std::uint16_t test_udp{};     // Tests only: STUN and TURN on 127.0.0.1
    std::string test_interface{}; // Tests only: address for the direct socket
    std::function<void(Transport&)> test_hook{}; // Tests only: runs about once a second
};

// One Discord sign-in and at most one party. Connect again by creating a new Session.
class Session {
public:
    // Starts signing in. allow_direct shares this player's IP address with the friend; relay-only
    // applies when either player passes false.
    Session(Game game, bool allow_direct, Events events, Service service = {});

    // No event runs after this returns. Blocks for a few seconds at most while a party is open, so
    // prefer Disconnect() and wait for ended.
    ~Session();

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // None of these block. Calls that don't fit the current state are ignored.
    void Play();       // After connected: let the player pick Invite to Game in Discord
    void Ready();      // After launch: the game is attached to the room
    void Disconnect(); // Any time

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace FriendPlay
