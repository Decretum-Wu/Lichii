// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include "friend_play/direct.h"

namespace FriendPlay {
using namespace std::chrono_literals;

bool IsGlobalIPv6(const Endpoint& endpoint) {
    return endpoint.port >= 1024 && IsGlobalUnicast(endpoint.ip);
}

const char* PathName(PathKind kind) {
    switch (kind) {
    case PathKind::Lan:
        return "lan";
    case PathKind::IPv6:
        return "v6";
    case PathKind::IPv4:
        return "v4";
    case PathKind::Mapped:
        return "mapped";
    case PathKind::Learned:
        return "learned";
    }
    return "none";
}

void DirectPaths::Update(const LocalNetwork& network, const std::optional<Endpoint>& primary,
                         const std::vector<Endpoint>& extras) {
    std::vector<Path> updated;
    auto add = [&](const Endpoint& peer, PathKind kind) {
        if (std::ranges::any_of(updated, [&](const Path& p) {
                return p.target.peer == peer || p.target.kind == kind;
            })) {
            return;
        }
        auto old =
            std::ranges::find_if(paths, [&](const Path& p) { return p.target.peer == peer; });
        if (old == paths.end()) {
            updated.push_back({{peer, kind, {}}});
        } else {
            old->target.kind = kind;
            updated.push_back(std::move(*old));
        }
    };
    if (primary && IsPublic(*primary)) {
        add(*primary, PathKind::IPv4);
    }
    for (const auto& peer : extras) {
        if (peer.port >= 1024 && network.Contains(peer.ip)) {
            add(peer, PathKind::Lan);
        } else if (!network.ipv6.empty() && IsGlobalIPv6(peer)) {
            add(peer, PathKind::IPv6);
        } else if (IsPublic(peer) && (!primary || primary->ip == peer.ip)) {
            add(peer, PathKind::Mapped);
        }
    }
    std::ranges::sort(updated, {}, [](const Path& path) { return path.target.kind; });
    for (auto& path : paths) {
        if (path.target.kind == PathKind::Learned) {
            updated.push_back(std::move(path));
        }
    }
    paths = std::move(updated);
}

bool DirectPaths::Listed(const Endpoint& from) const {
    return std::ranges::any_of(paths, [&](const Path& p) { return p.target.peer == from; });
}

void DirectPaths::Start(Time now) {
    until = now + 1500ms;
    for (auto& path : paths) {
        path.next = now;
    }
}

void DirectPaths::Stop() {
    until = {};
}

bool DirectPaths::Trying(Time now) const {
    return now < until;
}

const DirectPaths::Target* DirectPaths::Best(Time now) const {
    for (const auto& path : paths) {
        if (path.target.ping && now - path.confirmed < 1s) {
            return &path.target;
        }
    }
    return nullptr;
}

void DirectPaths::Challenge(Path& path, Time now, Time next, const Sender& send) {
    std::erase_if(path.pending, [&](const auto& item) { return now - item.second > 1s; });
    const auto challenge = RandomBytes(8);
    path.pending[GetBE(challenge)] = now;
    path.next = next;
    Bytes question{'?'};
    question.insert(question.end(), challenge.begin(), challenge.end());
    tried |= 1u << static_cast<unsigned>(path.target.kind);
    send(path.target.peer, question);
}

void DirectPaths::Tick(Time now, const Sender& send) {
    std::erase_if(paths, [&](const Path& p) {
        return p.target.kind == PathKind::Learned && now - p.received > 3s;
    });
    const auto* active = Best(now);
    for (auto& path : paths) {
        const auto& target = path.target;
        const bool selected = active == &target;
        if (now < path.next ||
            (!selected && (!Trying(now) || (active && active->kind < target.kind)))) {
            continue;
        }
        Challenge(path, now, now + (selected ? 250ms : 150ms), send);
    }
}

void DirectPaths::Authenticated(const Endpoint& from, View body, Time now, const Sender& send) {
    auto path = std::ranges::find_if(paths, [&](const Path& p) { return p.target.peer == from; });
    if (path == paths.end()) {
        if ((!IsPublic(from) && !IsGlobalIPv6(from)) ||
            std::ranges::count_if(
                paths, [](const Path& p) { return p.target.kind == PathKind::Learned; }) >= 2) {
            return;
        }
        paths.push_back({{from, PathKind::Learned, {}}});
        path = std::prev(paths.end());
    }
    path->received = now;
    if (body.size() != 9) {
        return;
    }
    if (body.front() == '?') {
        Bytes answer(body.begin(), body.end());
        answer.front() = '!';
        send(from, answer);
        if (!Trying(now) && !Best(now) && now >= path->next) {
            Challenge(*path, now, now + 10s, send);
        }
    } else if (body.front() == '!') {
        const auto token = GetBE(body.subspan(1));
        const auto sent = path->pending.find(token);
        if (sent != path->pending.end() && now - sent->second < 1s) {
            path->target.ping = static_cast<int>(
                std::chrono::round<std::chrono::milliseconds>(now - sent->second).count());
            path->confirmed = now;
            path->next = std::min(path->next, now + 250ms);
            path->pending.erase(sent);
        }
    }
}

std::string DirectPaths::Tried() const {
    std::string result;
    for (auto kind :
         {PathKind::Lan, PathKind::IPv6, PathKind::IPv4, PathKind::Mapped, PathKind::Learned}) {
        if (tried & (1u << static_cast<unsigned>(kind))) {
            if (!result.empty())
                result += ',';
            result += PathName(kind);
        }
    }
    return result.empty() ? "none" : result;
}

void DirectRetry::SetPlaying(bool running) {
    if (playing != running) {
        playing = running;
        recovery = 0;
    }
}

void DirectRetry::Lost(Time now) {
    next = now;
    recovery = 2;
}

void DirectRetry::Connected() {
    recovery = 0;
}

bool DirectRetry::Idle() const {
    return playing && started && !recovery;
}

DirectRetry::Action DirectRetry::Poll(Time now, bool synchronized) {
    if (Idle() || now < next) {
        return Action::Wait;
    }
    if (started && !playing && !reopened && synchronized && !recovery) {
        reopened = true;
        return Action::Reopen;
    }
    next = now + 10s;
    started = true;
    if (recovery)
        --recovery;
    return Action::Probe;
}

} // namespace FriendPlay
