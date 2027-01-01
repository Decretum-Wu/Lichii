// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QFutureWatcher>
#include <QSettings>
#include <QTimer>
#include "common/uuid.h"
#include "lichii/multiplayer/friend_lobby.h"
#include "network/room_member.h"

class GameList;

namespace FriendLink {

class Controller final : public QObject {
    Q_OBJECT

public:
    Controller(QWidget* window, GameList* library, std::function<bool()> busy,
               std::function<bool(const QString&)> boot);
    ~Controller() override;
    void Open(bool create = false);
    QWidget* CreatePresence(bool in_game) {
        return dialog->CreatePresence(in_game);
    }
    void Leave();
    bool OwnsRoom() const;
    bool Starting() const;
    bool Matches(u64 id, const std::string& version) const;
    void GameStopped();
    void Close();

signals:
    void ReservingRoom();

private:
    enum class State { SignedOut, SigningIn, Browsing, Joining, Playing, Leaving, SigningOut };

    void UpdateLibrary();
    void SignIn();
    void SignOut();
    void Refresh();
    void Submit(const LibraryGame& game, const FriendPlay::Player& player,
                const FriendPlay::Room& listing, const std::string& lobby_id);
    FriendPlay::Events Events();
    void Attach(const FriendPlay::Launch& launch);
    void Joined();
    void Detach();
    void Finish(bool signed_out, const QString& text);
    void Detached();
    void Tick();
    void Show();
    void StartGame();
    bool Current() const;

    GameList* library;
    LobbyDialog* dialog;
    std::function<bool()> busy;
    std::function<bool(const QString&)> boot;
    QSettings settings;
    State state{State::SignedOut};
    Common::UUID owner{};
    std::unique_ptr<FriendPlay::Session> session;
    FriendPlay::Membership membership;
    LibraryGame selected;
    QString discord_name;
    std::string nickname;
    QFutureWatcher<std::optional<bool>> join;
    QFutureWatcher<void> cleanup;
    Network::RoomMember::CallbackHandle<Network::ChatEntry> chat;
    QTimer refresh;
    QTimer poll;
    QTimer timer;
    QTimer lost;
    bool create_requested{};
    bool listing_pending{};
    bool attached{};
    bool detaching{};
    bool notify{};
    bool starting{};
    bool playing{};
    QString leave_reason;
};

} // namespace FriendLink
