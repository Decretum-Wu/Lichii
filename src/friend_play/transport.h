// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "friend_play/session.h"
#include "friend_play/wire.h"

struct ssl_ctx_st;

namespace FriendPlay {

struct Grant {
    std::string party_id;
    std::string admission;
    std::string bearer;
    u16 room_port{};
    bool relay_only{};
};

struct Link {
    std::string room_password;
    std::string send_key;
    std::string receive_key;
    std::optional<Endpoint> direct;
    std::optional<Endpoint> turn;
    std::vector<Endpoint> candidates{};
    std::optional<Endpoint> published{};
    std::optional<std::chrono::steady_clock::time_point> probe_at{};
    bool supports_candidates{};
    bool synchronized{};
    bool source_mismatch{};
};

struct TurnAccess {
    std::string username;
    std::string credential;
    std::vector<u16> ports;
    int seconds{};
};

// Addresses to publish on the next link request. No value means there is nothing to say; an empty
// Endpoint withdraws the address.
struct Offers {
    std::optional<std::optional<Endpoint>> direct;
    std::optional<std::optional<Endpoint>> turn;
    std::optional<Endpoint> local{};
    std::optional<Endpoint> ipv6{};
    std::optional<Endpoint> mapped{};
};

struct Stats {
    Route route{};
    std::optional<int> ping_ms;
    u64 sent{};
    u64 direct{};
    u64 turn{};
    u64 websocket{};
    u64 unreadable{};
    int connections{};
};

// Carries the game's room traffic between this PC and the friend on its own thread. Picks direct
// UDP, then TURN, then the server's WebSocket, and moves between them while the game runs.
class Transport {
public:
    struct Hooks {
        std::function<void(const Launch&)> launch;
        std::function<void(EndReason)> failed;
        std::function<bool(u16)> reserve;
        std::function<void(std::string)> diagnostic{};
    };

    // trusted supplies the certificate roots that already verified the API connection.
    Transport(Grant grant, Service service, ssl_ctx_st* trusted, Hooks hooks);
    ~Transport();
    static u16 RoomPort();
    void Stop();

    void SetLink(Link link);
    void SetGameRunning(bool running);
    void Refused(bool direct,
                 bool turn); // The server turned down these offers; wait before retrying
    Offers GetOffers();
    bool WantsTurn();
    void SetTurn(std::optional<TurnAccess> access);
    void Attached();
    bool SawUnreadable(); // Frames arrived, but none could be read
    Stats GetStats();
    void BlockDirect(bool block); // Tests only

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace FriendPlay
