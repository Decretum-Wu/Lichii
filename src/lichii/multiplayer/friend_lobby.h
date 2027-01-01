// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QElapsedTimer>
#include <QIcon>
#include <QMap>
#include <QStringList>
#include "friend_play/session.h"
#include "lichii/spotlight/dialog.h"

class QCheckBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QTimer;
class QPushButton;
class QSpinBox;
class QStackedWidget;
class QTreeWidget;
class QTreeWidgetItem;

namespace FriendLink {

class GamePicker;
class GameField;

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
    void SetPlayer(const QString& name, bool display_names, bool direct);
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
    void Chat(const std::string& from, const QString& text);
    QWidget* CreatePresence(bool in_game);
    void SetAvatar(const std::string& lobby, const std::string& member,
                   const std::vector<std::uint8_t>& png);

signals:
    void PresenceChanged(const QString& lobby, const QString& game, const QIcon& art, int capacity);
    void OpenRequested();
    void AvatarRequested(const std::string& lobby, const std::string& member);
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
    void reject() override;
    void ReturnToForm();
    const LibraryGame* FormGame() const;
    void UpdateMode();
    void UpdatePrivacy();
    void SubmitForm();
    void ConfirmRemoval(const std::string& id, const QString& name, bool ban);
    void ReportPlayer(const std::string& id, const QString& name);
    void LeaveRoom();
    void ClearRoom();
    void Review(QTreeWidgetItem* row);
    void UpdatePictures();
    bool eventFilter(QObject* watched, QEvent* event) override;
    struct Picture {
        QElapsedTimer age;
        QPixmap image;
    };
    using PictureKey = std::pair<std::string, std::string>;
    QMap<PictureKey, Picture> pictures;
    QTimer* picture_timer;
    QTimer* copy_timer;
    const LibraryGame* Match(const FriendPlay::Game& game) const;
    std::vector<LibraryGame> games;
    std::vector<FriendPlay::Lobby> listings;
    QString list_error;
    std::optional<FriendPlay::Lobby> target;
    FriendPlay::Membership membership;
    QStringList member_labels;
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
    QLabel* profile;
    QLabel* profile_icon;
    GamePicker* picker;
    GameField* game_field;
    int selected_game{-1};
    QLabel* game_info;
    QLineEdit* nickname;
    bool display_names{};
    QLineEdit* room_name;
    QLineEdit* description;
    QSpinBox* capacity;
    QLineEdit* password;
    QCheckBox* direct;
    QLabel* privacy;
    QPushButton* submit;
    QPushButton* back;
    QLabel* mode;
    QLabel* player_count;
    QTreeWidget* members;
    QListWidget* history;
    QLineEdit* message;
    QPushButton* copy_invite;
    QPushButton* invite;
    QPushButton* start;
};

} // namespace FriendLink
