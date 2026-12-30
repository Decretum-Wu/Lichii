// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QIcon>
#include "friend_play/session.h"
#include "lichii/spotlight/dialog.h"

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSpinBox;
class QStackedWidget;
class QTreeWidget;

namespace FriendLink {

struct LibraryGame {
    FriendPlay::Game game;
    QString title;
    QString path;
    QIcon icon;
};

class LobbyDialog final : public Spotlight::Dialog {
    Q_OBJECT

public:
    explicit LobbyDialog(QWidget* parent);
    void SetLibrary(std::vector<LibraryGame> library);
    void SetPlayer(const QString& name, bool direct);
    void SignIn(bool waiting, const QString& message = {});
    bool IsBrowsing() const;
    void SetRefreshing(bool refreshing);
    void Browse();
    void List(const std::vector<FriendPlay::Lobby>& lobbies, const QString& error = {});
    void Create();
    void Join(const FriendPlay::Lobby& lobby);
    void UpdateRoom(const FriendPlay::Membership& room);
    void SetPlaying(bool playing);
    void ShowMessage(const QString& message);
    void SetBusy(bool busy);
    void Chat(const QString& from, const QString& text);

signals:
    void ConnectRequested();
    void SignOutRequested();
    void RefreshRequested();
    void DirectChanged(bool enabled);
    void Submit(const LibraryGame& game, const FriendPlay::Player& player,
                const FriendPlay::Room& room, const std::string& lobby_id);
    void StartRequested();
    void LeaveRequested();
    void SendMessage(const QString& text);
    void Moderate(const std::string& member_id, bool ban);
    void Report(const std::string& member_id, const std::string& reason);

private:
    void Page(QWidget* page, const QString& title, const QString& subtitle, QStringView icon);
    void Filter();
    void UpdateSelection();
    QString Unavailable(const FriendPlay::Lobby& lobby) const;
    void UpdateMode();
    void UpdatePrivacy();
    void SubmitForm();
    void ConfirmRemoval(bool ban);
    void ReportPlayer();
    void UpdateActions();
    const LibraryGame* Match(const FriendPlay::Game& game) const;
    std::vector<LibraryGame> games;
    std::vector<FriendPlay::Lobby> listings;
    QString list_error;
    std::optional<FriendPlay::Lobby> target;
    FriendPlay::Membership membership;
    QStackedWidget* stack;
    QWidget* login;
    QWidget* browser;
    QWidget* form;
    QWidget* room;
    QLabel* status;
    QPushButton* connect_button;
    QPushButton* cancel_login;
    QPushButton* refresh;
    QPushButton* create;
    bool allow_direct{true};
    bool submitting{};
    QLineEdit* search;
    QTreeWidget* rooms;
    QLabel* empty;
    QLabel* details;
    QPushButton* join;
    QComboBox* game_picker;
    QLabel* game_info;
    QLineEdit* nickname;
    QLineEdit* room_name;
    QLineEdit* description;
    QSpinBox* capacity;
    QLineEdit* password;
    QCheckBox* direct;
    QLabel* privacy;
    QPushButton* submit;
    QPushButton* back;
    QLabel* mode;
    QTreeWidget* members;
    QPlainTextEdit* history;
    QLineEdit* message;
    QPushButton* kick;
    QPushButton* ban;
    QPushButton* report;
    QPushButton* invite;
    QPushButton* start;
};

} // namespace FriendLink
