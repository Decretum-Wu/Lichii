// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <vector>

#include "friend_play/local_network.h"
#include "friend_play/wire.h"

namespace FriendPlay {

enum class PathKind { Lan, IPv6, IPv4, Mapped, Learned };
const char* PathName(PathKind kind);
bool IsGlobalIPv6(const Endpoint& endpoint);

class DirectPaths {
public:
    using Time = std::chrono::steady_clock::time_point;
    using Sender = std::function<void(const Endpoint&, View)>;
    struct Target {
        Endpoint peer;
        PathKind kind;
        std::optional<int> ping;
    };

    void Update(const LocalNetwork& network, const std::optional<Endpoint>& primary,
                const std::vector<Endpoint>& extras);
    void Start(Time now);
    void Stop();
    void Tick(Time now, const Sender& send);
    void Authenticated(const Endpoint& from, View body, Time now, const Sender& send);
    const Target* Best(Time now) const;
    bool Listed(const Endpoint& from) const;
    std::string Tried() const;
    bool Trying(Time now) const;

private:
    struct Path {
        Target target;
        std::map<u64, Time> pending{};
        Time next{};
        Time confirmed{};
        Time received{};
    };
    void Challenge(Path& path, Time now, Time next, const Sender& send);
    std::vector<Path> paths;
    Time until{};
    unsigned tried{};
};

class DirectRetry {
public:
    using Time = DirectPaths::Time;
    enum class Action { Wait, Probe, Reopen };
    void SetPlaying(bool running);
    void Lost(Time now);
    void Connected();
    Action Poll(Time now, bool synchronized);
    bool Idle() const;

private:
    bool playing{};
    bool started{};
    bool reopened{};
    int recovery{};
    Time next{};
};

} // namespace FriendPlay
