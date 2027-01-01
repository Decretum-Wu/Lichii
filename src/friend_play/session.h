// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace FriendPlay {

struct Game {
    std::string title_id; // 16 uppercase hexadecimal digits
    std::string version;
    bool operator==(const Game&) const = default;
};

inline constexpr int MaxPlayers = 8;

enum class Route { None, Direct, Turn, WebSocket };

struct Member {
    std::string member_id;
    std::string nickname;
    bool host{};
    Route route{};
    std::optional<int> ping_ms;
    std::string display_name{};
    bool operator==(const Member&) const = default;
};

struct Lobby {
    std::string lobby_id;
    std::string name;
    std::string description;
    std::string host;
    std::string game_name;
    Game game;
    int capacity{};
    int count{};
    bool has_password{};
    bool relay_only{};
    std::string protocol;
    std::string host_display_name{};
    std::string host_member_id{};
    bool operator==(const Lobby&) const = default;
};

struct Membership {
    Lobby lobby;
    std::string member_id;
    std::vector<Member> members;
    bool operator==(const Membership&) const = default;
};

struct Player {
    std::string nickname;
    Game game;
    std::string password;
    bool allow_direct{};
    std::string display_name{};
};

struct Room {
    std::string name;
    std::string description;
    std::string game_name;
    int capacity{};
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
    Kicked,
    Banned,
    RelayBusy,
    SessionExpired,
};

// Called on library threads, one at a time. Queue them to the UI thread and return.
struct Events {
    std::function<void(const std::string& url)> open_browser;
    std::function<void(const std::string& display_name)> connected;
    std::function<void(const std::vector<Lobby>&)> listed;
    std::function<void(const Lobby&)> invite;
    std::function<void(const Membership&)> updated;
    std::function<void(const Launch&)> launch;
    std::function<void(const std::string& operation, const std::string& error)> refused;
    std::function<void(EndReason)> left;
    std::function<void()> reported;
    std::function<void(EndReason)> ended; // Always the last event, sent exactly once
    std::function<void(const char* phase, const char* category, int http_status)> diagnostic{};
    std::function<void(const std::string& lobby_id, const std::string& member_id,
                       const std::vector<std::uint8_t>& png)>
        avatar{};
};

bool CheckLobbyService();
[[nodiscard]] bool IsSafeDisplayName(std::string_view name);

class Transport;

struct Service {
    std::string host = "play.zortos.me";
    std::uint16_t port = 443;
    std::string ca_file;          // Tests only: trust this instead of the system roots
    std::uint16_t test_udp{};     // Tests only: STUN and TURN on 127.0.0.1
    std::string test_interface{}; // Tests only: address for the direct socket
    std::function<void(Transport&)> test_hook{}; // Tests only: runs about once a second
    bool test_skip_mapping{};
};

// One Discord sign-in, at most one active lobby at a time.
class Session {
public:
    explicit Session(Events events, Service service = {});

    // No event runs after this returns. Blocks for a few seconds at most while a party is open, so
    // prefer Disconnect() and wait for ended.
    ~Session();

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // None of these block. Calls that don't fit the current state are ignored.
    void List();
    void FetchAvatar(std::string lobby_id, std::string member_id);
    void SetGameRunning(bool running);
    void Create(Room room, Player player);
    void Join(std::string lobby_id, Player player);
    void Leave();
    void Kick(std::string member_id);
    void Ban(std::string member_id);
    void Report(std::string member_id, std::string reason);
    std::optional<Member> Peer(std::uint16_t port) const;
    void Ready();      // After launch: the local ENet member has joined
    void Disconnect(); // Any time

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace FriendPlay
