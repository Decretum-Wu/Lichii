// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <map>
#include <QDateTime>
#include <QDesktopServices>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QThread>
#include <QUrl>
#include <QtConcurrentRun>
#include <fmt/format.h>
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/core.h"
#include "core/hle/service/acc/nextendo_id_token.h"
#include "lichii/game/artwork_image.h"
#include "lichii/game/common.h"
#include "lichii/game/game_list.h"
#include "lichii/multiplayer/friend_link.h"
#include "lichii/multiplayer/friend_preferences.h"
#include "network/network.h"
#include "network/verify_user.h"
#include "qt_common/qt_common.h"

namespace FriendLink {
namespace {

void LogFailure(const char* phase, const char* category, int status) {
    QFile log{Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir) / "fake-online.log"};
    const auto mode = log.size() >= 64 * 1024 ? QIODevice::Truncate : QIODevice::Append;
    if (!log.open(QIODevice::WriteOnly | mode)) {
        LOG_WARNING(Frontend, "Could not write fake-online.log");
        return;
    }
    const auto time = QDateTime::currentDateTimeUtc().toString(Qt::ISODate).toStdString();
    log.write(QByteArray::fromStdString(
        std::string_view{phase} == "link"
            ? fmt::format("{} link: {}\n", time, category)
            : fmt::format("{} {}: {} (HTTP status: {})\n", time, phase, category, status)));
}

Common::UUID Profile() {
    return Service::Account::Nextendo::CurrentProfile(*QtCommon::system);
}

QString ProfileKey(const Common::UUID& profile) {
    return QString::fromStdString(profile.RawString());
}

void UpdateLobbyNames(const FriendPlay::Membership& membership) {
    if (const auto member = Network::GetRoomMember().lock()) {
        const auto labels = MemberLabels(membership.members);
        std::map<std::string, std::string> names;
        for (size_t i = 0; i < membership.members.size(); ++i)
            names.emplace(membership.members[i].nickname, labels.at(i).toStdString());
        member->SetLobbyNames(std::move(names));
    }
}

bool RoomAvailable() {
    const auto room = Network::GetRoom().lock();
    const auto member = Network::GetRoomMember().lock();
    return room && member && !member->IsConnected() &&
           room->GetState() != Network::Room::State::Open;
}

QString EndMessage(FriendPlay::EndReason reason) {
    using enum FriendPlay::EndReason;
    switch (reason) {
    case Disconnected:
        return {};
    case SignInFailed:
        return Controller::tr("Discord sign-in failed. Connect again to retry.");
    case SessionExpired:
        return Controller::tr("Your Discord sign-in expired. Connect again.");
    case ServiceUnavailable:
        return Controller::tr(
            "Can’t reach the lobby service. Check your connection and try again.");
    case FriendLeft:
        return Controller::tr("The host closed the lobby.");
    case FriendUnreachable:
        return Controller::tr("Lost connection to the lobby. Try joining again.");
    case VersionMismatch:
        return Controller::tr("Players need compatible versions of Lichii.");
    case Kicked:
        return Controller::tr("The host removed you from the lobby.");
    case Banned:
        return Controller::tr("The host banned you from this lobby.");
    case RelayBusy:
        return Controller::tr("The relay is busy. Try joining again in a minute.");
    }
    return {};
}

QString Refusal(const std::string& error) {
    if (error == "wrong_password")
        return Controller::tr("Incorrect password. Try again.");
    if (error == "invalid_password")
        return Controller::tr("Use a password of up to 64 bytes.");
    if (error == "incompatible")
        return Controller::tr("Check that your game version matches the host’s.");
    if (error == "busy")
        return Controller::tr("Leave your other lobby first.");
    if (error == "full")
        return Controller::tr("This lobby is full. Choose another lobby.");
    if (error == "nickname_taken")
        return Controller::tr("That nickname is taken. Choose another.");
    if (error == "unavailable")
        return Controller::tr("That lobby is no longer available.");
    if (error == "kicked")
        return EndMessage(FriendPlay::EndReason::Kicked);
    if (error == "banned")
        return EndMessage(FriendPlay::EndReason::Banned);
    if (error == "not_host")
        return Controller::tr("Only the host can do that.");
    if (error == "invalid_name")
        return Controller::tr("Choose another lobby name without contact details.");
    if (error == "invalid_nickname")
        return Controller::tr("Choose another nickname without contact details.");
    if (error == "invalid_display_name")
        return Controller::tr(
            "Choose a name without links, contact details or special formatting.");
    if (error == "invalid_game")
        return Controller::tr("Check the game title and version in your library.");
    if (error == "invalid_description")
        return Controller::tr("Shorten the description and remove links or contact details.");
    if (error == "slow_down")
        return Controller::tr("Please wait a moment before trying again.");
    if (error == "relay_busy")
        return EndMessage(FriendPlay::EndReason::RelayBusy);
    if (error == "capacity_reached")
        return Controller::tr("The lobby service is full. Try again later.");
    if (error == "service_unavailable")
        return EndMessage(FriendPlay::EndReason::ServiceUnavailable);
    return Controller::tr("The lobby service declined that request. Try again.");
}

bool AcceptChat(std::string_view message) {
    if (message.empty() || message.size() > Network::MaxMessageSize)
        return false;
    static const QRegularExpression blocked{
        QStringLiteral(
            R"([\p{C}\p{Zl}\p{Zp}@]|://|www\.|(?:\d{1,3}\.){3}\d{1,3}|\d{15,}|\b[a-z0-9-]+\.(?:com|net|org|io|gg|me|xyz|ru|info|dev|app|link|co|uk|nl)\b)"),
        QRegularExpression::CaseInsensitiveOption};
    const auto text = QString::fromUtf8(message.data(), message.size());
    return !text.contains(QChar::ReplacementCharacter) &&
           !blocked.match(text.normalized(QString::NormalizationForm_KC)).hasMatch();
}

std::optional<bool> JoinRoom(const FriendPlay::Launch& launch, const FriendPlay::Lobby& listing,
                             const std::string& nickname, FriendPlay::Session* session) {
    const auto room = Network::GetRoom().lock();
    const auto member = Network::GetRoomMember().lock();
    if (!room || !member || !RoomAvailable() || !launch.port || launch.room_password.size() != 32) {
        return std::nullopt;
    }
    if (launch.host) {
        Network::Room::MembershipPolicy policy{
            nickname,
            [session](u16 port, std::string_view nick) -> std::optional<std::string> {
                const auto peer = session->Peer(port);
                if (peer && !peer->host && peer->nickname == nick) {
                    return peer->member_id;
                }
                return std::nullopt;
            },
            AcceptChat};
        const Network::GameInfo game{
            listing.game_name,
            QString::fromStdString(listing.game.title_id).toULongLong(nullptr, 16),
            listing.game.version};
        if (!room->Create(listing.name, listing.description, "127.0.0.1", launch.port,
                          launch.room_password, listing.capacity, "", game,
                          std::make_unique<Network::VerifyUser::NullBackend>(), {},
                          std::move(policy))) {
            return std::nullopt;
        }
    }
    member->Join(nickname, "127.0.0.1", launch.port, 0, Network::NoPreferredIP,
                 launch.room_password);
    using State = Network::RoomMember::State;
    for (int i = 0; i < 500 && member->GetState() == State::Joining; ++i) {
        QThread::msleep(10);
    }
    return member->GetState() == State::Joined || member->GetState() == State::Moderator;
}

} // namespace

Controller::Controller(QWidget* window, GameList* library_, std::function<bool()> busy_,
                       std::function<bool(const QString&)> boot_)
    : QObject(window), library(library_), dialog(new LobbyDialog(window)), busy(std::move(busy_)),
      boot(std::move(boot_)),
      settings(QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) +
                   QStringLiteral("/lichii/friends.ini"),
               QSettings::IniFormat) {
    connect(dialog, &LobbyDialog::OpenRequested, this, [this] { Open(); });
    connect(dialog, &LobbyDialog::AvatarRequested, this,
            [this](const auto& lobby, const auto& member) {
                if (session && (state == State::Playing || state == State::Browsing) && Current()) {
                    session->FetchAvatar(lobby, member);
                }
            });
    connect(dialog, &LobbyDialog::ConnectRequested, this, &Controller::SignIn);
    connect(dialog, &LobbyDialog::SignOutRequested, this, &Controller::SignOut);
    connect(dialog, &LobbyDialog::RefreshRequested, this, &Controller::Refresh);
    connect(dialog, &LobbyDialog::Submit, this, &Controller::Submit);
    connect(dialog, &LobbyDialog::LeaveRequested, this, &Controller::Leave);
    connect(dialog, &LobbyDialog::StartRequested, this, &Controller::StartGame);
    connect(dialog, &LobbyDialog::DirectChanged, this, [this](bool enabled) {
        if (Current()) {
            SetDirectEnabled(settings, ProfileKey(owner), enabled);
        }
    });
    connect(dialog, &LobbyDialog::Moderate, this, [this](const std::string& id, bool ban) {
        if (state == State::Playing && Current()) {
            if (ban)
                session->Ban(id);
            else
                session->Kick(id);
        }
    });
    connect(dialog, &LobbyDialog::Report, this,
            [this](const std::string& id, const std::string& reason) {
                if (state == State::Playing && Current()) {
                    session->Report(id, reason);
                }
            });
    connect(dialog, &LobbyDialog::SendMessage, this, [this](const QString& message) {
        if (state != State::Playing || !Current())
            return;
        if (!AcceptChat(message.toStdString())) {
            dialog->ShowMessage(
                tr("Use a short message without links, mentions or contact details."));
            return;
        }
        if (auto member = Network::GetRoomMember().lock()) {
            member->SendChatMessage(message.toStdString());
            dialog->Chat(nickname, message);
        }
    });
    connect(library, &GameList::PopulatingCompleted, this, &Controller::UpdateLibrary);
    connect(&join, &QFutureWatcherBase::finished, this, &Controller::Joined);
    connect(&cleanup, &QFutureWatcherBase::finished, this, &Controller::Detached);
    connect(&timer, &QTimer::timeout, this, &Controller::Tick);
    refresh.setSingleShot(true);
    poll.setInterval(10000);
    connect(&poll, &QTimer::timeout, this, [this] {
        if (dialog->isVisible() && dialog->IsBrowsing())
            Refresh();
    });
    lost.setSingleShot(true);
    connect(&lost, &QTimer::timeout, this, [this] {
        if (state == State::Playing) {
            leave_reason = tr("Lost connection to the lobby. Try joining again.");
            Leave();
        }
    });
}

Controller::~Controller() {
    Close();
}

void Controller::Close() {
    timer.stop();
    poll.stop();
    refresh.stop();
    listing_pending = false;
    state = State::SignedOut;
    discord_name.clear();
    nickname.clear();
    Detach();
    cleanup.waitForFinished();
    detaching = false;
    attached = false;
    session.reset();
}

bool Controller::Current() const {
    return session && owner.IsValid() && Profile() == owner && state != State::SigningOut;
}

bool Controller::OwnsRoom() const {
    return attached || state == State::Joining || state == State::Playing ||
           state == State::Leaving;
}

bool Controller::Starting() const {
    return starting;
}

bool Controller::Matches(u64 id, const std::string& version) const {
    return state == State::Playing && Current() &&
           selected.game.title_id == fmt::format("{:016X}", id) && selected.game.version == version;
}

void Controller::Show() {
    if (!dialog->isVisible()) {
        dialog->ShowWithControllerFocus();
    }
    dialog->raise();
    dialog->activateWindow();
}

void Controller::Open(bool create) {
    if (state == State::SignedOut || state == State::SigningIn) {
        create_requested = create;
    } else if (state == State::Browsing) {
        UpdateLibrary();
        if (create && !listing_pending)
            dialog->Create();
        else if (create)
            create_requested = true;
        else
            dialog->Browse();
    }
    Show();
}

void Controller::UpdateLibrary() {
    if (state != State::Browsing)
        return;
    QStandardItemModel model;
    Lichii::CopyLibraryGames(model, *library->GetModel());
    std::vector<LibraryGame> games;
    for (int i = 0; i < model.rowCount(); ++i) {
        const auto* item = model.item(i);
        const auto id = item->data(GameListItemPath::ProgramIdRole).toULongLong();
        const auto version = item->data(GameListItemPath::VersionRole).toString();
        const auto path = item->data(GameListItemPath::FullPathRole).toString();
        auto name = item->data(GameListItemPath::OriginalTitleRole).toString().simplified();
        if (!id || version.isEmpty() || path.isEmpty())
            continue;
        if (name.isEmpty()) {
            name = tr("Game %1").arg(id & 0xFFFFFFFF, 8, 16, QLatin1Char('0'));
        }
        games.push_back(
            {{fmt::format("{:016X}", id), version.toStdString()},
             name,
             path,
             item->data(GameListItemPath::HasIconRole).toBool()
                 ? ArtworkImage::Icon(item->data(Qt::DecorationRole).value<QPixmap>(), 44, 8)
                 : QIcon{}});
    }
    std::ranges::sort(games, [](const auto& a, const auto& b) {
        return a.title.localeAwareCompare(b.title) < 0;
    });
    dialog->SetLibrary(std::move(games));
}

void Controller::SignIn() {
    if (state != State::SignedOut)
        return;
    owner = Profile();
    if (!owner.IsValid()) {
        dialog->ShowMessage(tr("Choose a local profile before connecting Discord."));
        return;
    }
    state = State::SigningIn;
    dialog->SignIn(true);
    session = std::make_unique<FriendPlay::Session>(Events());
    session->SetGameRunning(playing);
    timer.start(250);
}

void Controller::SignOut() {
    if (!session || state == State::SigningOut)
        return;
    state = State::SigningOut;
    poll.stop();
    dialog->SignIn(true, tr("Disconnecting…"));
    session->Disconnect();
}

void Controller::Refresh() {
    if (state == State::Browsing && !listing_pending && !refresh.isActive() && Current()) {
        listing_pending = true;
        dialog->SetRefreshing(true);
        session->List();
        refresh.start(1100);
        poll.start();
    }
}

void Controller::Submit(const LibraryGame& game, const FriendPlay::Player& player,
                        const FriendPlay::Room& listing, const std::string& lobby_id) {
    if (state != State::Browsing || !Current() || listing_pending)
        return;
    if (busy() || !RoomAvailable()) {
        dialog->ShowMessage(tr("Stop the game and leave any other room first."));
        return;
    }
    if (library->IsPopulating()) {
        dialog->ShowMessage(tr("Wait for the library scan to finish, then try again."));
        return;
    }
    if (!QFileInfo::exists(game.path)) {
        dialog->ShowMessage(tr("Game file not found. Rescan your library."));
        return;
    }
    selected = game;
    state = State::Joining;
    emit ReservingRoom();
    dialog->SetBusy(true);
    if (lobby_id.empty()) {
        dialog->ShowMessage(tr("Creating lobby…"));
        session->Create(listing, player);
    } else {
        dialog->ShowMessage(tr("Joining lobby…"));
        session->Join(lobby_id, player);
    }
}

FriendPlay::Events Controller::Events() {
    return {
        .open_browser =
            [this](const std::string& url) {
                QMetaObject::invokeMethod(
                    this,
                    [this, url] {
                        if (!Current() || state != State::SigningIn)
                            return;
                        const QUrl target(QString::fromStdString(url), QUrl::StrictMode);
                        if (!target.isValid() || target.scheme() != u"https" ||
                            target.authority() != u"discord.com" ||
                            target.path() != u"/oauth2/authorize" ||
                            !QDesktopServices::openUrl(target)) {
                            LogFailure("sign-in", "browser_unavailable", 0);
                            leave_reason = tr("Couldn’t open Discord. Check your default browser.");
                            SignOut();
                        }
                    },
                    Qt::QueuedConnection);
            },
        .connected =
            [this](const std::string& name) {
                QMetaObject::invokeMethod(
                    this,
                    [this, name] {
                        if (!Current() || state != State::SigningIn)
                            return;
                        state = State::Browsing;
                        const auto key = ProfileKey(owner);
                        discord_name = QString::fromStdString(name);
                        dialog->SetRefreshing(false);
                        dialog->SetPlayer(PlayerName(settings, key, discord_name),
                                          !discord_name.isEmpty(), DirectEnabled(settings, key));
                        Open(std::exchange(create_requested, false));
                    },
                    Qt::QueuedConnection);
            },
        .listed =
            [this](const std::vector<FriendPlay::Lobby>& lobbies) {
                QMetaObject::invokeMethod(
                    this,
                    [this, lobbies] {
                        if (state != State::Browsing || !Current())
                            return;
                        listing_pending = false;
                        dialog->List(lobbies);
                        dialog->SetRefreshing(false);
                        if (std::exchange(create_requested, false))
                            dialog->Create();
                    },
                    Qt::QueuedConnection);
            },
        .invite =
            [this](const FriendPlay::Lobby& lobby) {
                QMetaObject::invokeMethod(
                    this,
                    [this, lobby] {
                        if (state != State::Browsing || !Current() || busy() ||
                            !dialog->IsBrowsing())
                            return;
                        UpdateLibrary();
                        dialog->Join(lobby);
                        Show();
                    },
                    Qt::QueuedConnection);
            },
        .updated =
            [this](const FriendPlay::Membership& value) {
                QMetaObject::invokeMethod(
                    this,
                    [this, value] {
                        if (state != State::Joining && state != State::Playing)
                            return;
                        membership = value;
                        if (state == State::Playing) {
                            UpdateLobbyNames(value);
                            dialog->UpdateRoom(value);
                        }
                    },
                    Qt::QueuedConnection);
            },
        .launch =
            [this](const FriendPlay::Launch& launch) {
                QMetaObject::invokeMethod(
                    this, [this, launch] { Attach(launch); }, Qt::QueuedConnection);
            },
        .refused =
            [this](const std::string& operation, const std::string& error) {
                QMetaObject::invokeMethod(
                    this,
                    [this, operation, error] {
                        if (!Current())
                            return;
                        if (operation == "list") {
                            listing_pending = false;
                            dialog->List({}, error == "slow_down"
                                                 ? tr("Too many requests. Refresh in a moment.")
                                                 : tr("Couldn’t load lobbies. Try Refresh."));
                            dialog->SetRefreshing(false);
                            if (std::exchange(create_requested, false))
                                dialog->Create();
                            return;
                        }
                        if (operation == "join" || operation == "create") {
                            if (state == State::Leaving) {
                                Finish(false, {});
                                return;
                            }
                            state = State::Browsing;
                            dialog->SetBusy(false);
                        }
                        dialog->ShowMessage(Refusal(error));
                    },
                    Qt::QueuedConnection);
            },
        .left =
            [this](FriendPlay::EndReason reason) {
                QMetaObject::invokeMethod(
                    this,
                    [this, reason] {
                        if (Current())
                            Finish(false, EndMessage(reason));
                    },
                    Qt::QueuedConnection);
            },
        .reported =
            [this] {
                QMetaObject::invokeMethod(
                    this,
                    [this] {
                        if (state == State::Playing)
                            dialog->ShowMessage(tr("Report sent. It includes the accounts and "
                                                   "reason, not chat messages."));
                    },
                    Qt::QueuedConnection);
            },
        .ended =
            [this](FriendPlay::EndReason reason) {
                QMetaObject::invokeMethod(
                    this,
                    [this, reason] {
                        if (!session)
                            return;
                        Finish(true, EndMessage(reason));
                    },
                    Qt::QueuedConnection);
            },
        .diagnostic = LogFailure,
        .avatar =
            [this](const auto& lobby, const auto& member, const auto& png) {
                QMetaObject::invokeMethod(
                    this,
                    [this, lobby, member, png] {
                        if (Current() && (state == State::Playing || state == State::Browsing)) {
                            dialog->SetAvatar(lobby, member, png);
                        }
                    },
                    Qt::QueuedConnection);
            },
    };
}

void Controller::Attach(const FriendPlay::Launch& launch) {
    if (state != State::Joining || !Current())
        return;
    const auto self =
        std::ranges::find(membership.members, membership.member_id, &FriendPlay::Member::member_id);
    if (self == membership.members.end() || membership.lobby.game != selected.game ||
        !RoomAvailable() || busy()) {
        leave_reason = tr("Couldn’t open the room. Check your game and try again.");
        Leave();
        return;
    }
    nickname = self->nickname;
    if (discord_name.isEmpty() || !self->display_name.empty()) {
        RememberName(
            settings, ProfileKey(owner), discord_name,
            QString::fromStdString(discord_name.isEmpty() ? nickname : self->display_name));
    }
    attached = true;
    join.setFuture(QtConcurrent::run(JoinRoom, launch, membership.lobby, nickname, session.get()));
}

void Controller::Joined() {
    if (!attached || state != State::Joining || !Current())
        return;
    if (!join.result().value_or(false)) {
        leave_reason = tr("Couldn’t reach the room. Try joining again.");
        Leave();
        return;
    }
    state = State::Playing;
    UpdateLobbyNames(membership);
    if (auto member = Network::GetRoomMember().lock()) {
        chat = member->BindOnChatMessageReceived([this](const Network::ChatEntry& entry) {
            QMetaObject::invokeMethod(
                this,
                [this, entry] {
                    if (state == State::Playing && AcceptChat(entry.message)) {
                        dialog->Chat(entry.nickname, QString::fromStdString(entry.message));
                    }
                },
                Qt::QueuedConnection);
        });
    }
    session->Ready();
    LOG_INFO(Frontend, "Lobby link ready");
    dialog->UpdateRoom(membership);
    Show();
}

void Controller::Detach() {
    lost.stop();
    if (!attached || detaching)
        return;
    detaching = true;
    cleanup.setFuture(QtConcurrent::run([entry = join.future(), handle = std::exchange(chat, {})] {
        if (!entry.result().has_value())
            return;
        if (auto member = Network::GetRoomMember().lock()) {
            if (handle)
                member->Unbind(handle);
            member->Leave();
        }
        if (const auto room = Network::GetRoom().lock();
            room && room->GetState() == Network::Room::State::Open) {
            room->Destroy();
        }
    }));
    playing = false;
    membership = {};
}

void Controller::Leave() {
    if (state != State::Joining && state != State::Playing)
        return;
    state = State::Leaving;
    dialog->ShowMessage(tr("Leaving lobby…"));
    session->Leave();
}

void Controller::Finish(bool signed_out, const QString& text) {
    notify = OwnsRoom();
    state = signed_out ? State::SigningOut : State::Leaving;
    if (leave_reason.isEmpty())
        leave_reason = text;
    if (attached)
        dialog->ShowMessage(tr("Leaving lobby…"));
    Detach();
    if (!detaching)
        Detached();
}

void Controller::Detached() {
    if (!session)
        return;
    detaching = false;
    attached = false;
    if (state == State::SigningOut) {
        Close();
        dialog->SignIn(false, std::exchange(leave_reason, {}));
        if (notify)
            Show();
        return;
    }
    state = State::Browsing;
    UpdateLibrary();
    dialog->Browse();
    dialog->ShowMessage(std::exchange(leave_reason, {}));
    Show();
}

void Controller::Tick() {
    if (state == State::SigningOut || detaching)
        return;
    if (!Current()) {
        leave_reason = tr("Local profile changed. Connect Discord again.");
        SignOut();
        return;
    }
    if (state == State::Playing && !lost.isActive()) {
        const auto member = Network::GetRoomMember().lock();
        if (!member || !member->IsConnected())
            lost.start(5000);
    }
}

void Controller::StartGame() {
    if (state != State::Playing || !Current())
        return;
    if (playing) {
        dialog->hide();
        return;
    }
    if (busy() || library->IsPopulating()) {
        dialog->ShowMessage(tr("Wait for the game to stop or the library scan to finish."));
        return;
    }
    dialog->hide();
    starting = true;
    const bool started = boot(selected.path);
    starting = false;
    if (state != State::Playing)
        return;
    if (!started) {
        dialog->ShowMessage(
            tr("Couldn’t start the game. Check the file, version and local profile."));
        Show();
        return;
    }
    playing = true;
    session->SetGameRunning(true);
    dialog->SetPlaying(true);
}

void Controller::GameStopped() {
    if (session) {
        session->SetGameRunning(false);
    }
    if (playing && state == State::Playing) {
        playing = false;
        dialog->SetPlaying(false);
        Show();
    }
}

} // namespace FriendLink
