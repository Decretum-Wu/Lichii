// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <utility>
#include <QThread>
#include "common/logging.h"
#include "friend_play/session.h"
#include "network/network.h"
#include "network/verify_user.h"

namespace FriendLink {

inline bool attached{};

inline bool RoomLost() {
    const auto member = Network::GetRoomMember().lock();
    return attached && (!member || !member->IsConnected());
}

inline void Leave() {
    if (!std::exchange(attached, false)) {
        return;
    }
    if (auto member = Network::GetRoomMember().lock()) {
        if (member->IsConnected())
            member->Leave();
    }
    if (auto room = Network::GetRoom().lock();
        room && room->GetState() == Network::Room::State::Open) {
        room->Destroy();
    }
}

inline bool Attach(const FriendPlay::Launch& launch) {
    const auto& [host, password, port] = launch;
    const auto room = Network::GetRoom().lock();
    const auto member = Network::GetRoomMember().lock();
    if (!room || !member || member->IsConnected() ||
        room->GetState() == Network::Room::State::Open || port == 0 || password.size() != 32) {
        return false;
    }
    if (host && !room->Create("Friends", "", "127.0.0.1", port, password, 2, "", {},
                              std::make_unique<Network::VerifyUser::NullBackend>())) {
        return false;
    }
    attached = true;
    member->Join(host ? "PlayerOne" : "PlayerTwo", "127.0.0.1", port, 0, Network::NoPreferredIP,
                 password);
    using State = Network::RoomMember::State;
    for (int i = 0; i < 300 && member->GetState() == State::Joining; ++i) {
        QThread::msleep(10);
    }
    if (member->GetState() != State::Joined && member->GetState() != State::Moderator) {
        Leave();
        return false;
    }
    LOG_INFO(Frontend, "Friend link ready");
    return true;
}

} // namespace FriendLink
