// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <QCheckBox>
#include <QDesktopServices>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <fmt/format.h>
#include "common/uuid.h"
#include "lichii/multiplayer/friend_link.h"
#include "lichii/multiplayer/friend_preferences.h"

namespace FriendLink {

inline constexpr u64 TitleId = 0x0100152000022000ULL;
inline constexpr std::string_view Version = "4.0.1";

inline bool Supported(u64 id, const std::string& version) {
    return id == TitleId && version == Version;
}

class PartyBar final : public QWidget {
public:
    PartyBar(QWidget* parent, std::function<Common::UUID()> profile_,
             std::function<bool(const QString&)> eligible_,
             std::function<bool(const QString&)> boot_, std::function<void()> stop_)
        : QWidget(parent), profile(std::move(profile_)), eligible(std::move(eligible_)),
          boot(std::move(boot_)), stop(std::move(stop_)) {
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(24, 8, 24, 8);
        layout->setSpacing(4);
        auto* row = new QHBoxLayout;
        layout->addLayout(row);
        auto* heading = new QVBoxLayout;
        heading->setSpacing(2);
        heading->addWidget(new QLabel(QStringLiteral("<b>Fake Online P2P</b>"), this));
        heading->addWidget(new QLabel(QStringLiteral("Mario Kart 8 Deluxe"), this));
        row->addLayout(heading, 1);
        row->addWidget(direct);
        row->addWidget(sign_in);
        row->addWidget(play);
        row->addWidget(cancel);
        auto* info = new QHBoxLayout;
        info->addWidget(status, 1);
        info->addWidget(privacy);
        layout->addLayout(info);
        play->setEnabled(false);
        cancel->hide();
        RefreshProfile();
        connect(direct, &QCheckBox::toggled, this, [this](bool enabled) {
            if (!RefreshProfile() && displayed.IsValid()) {
                SetDirectEnabled(settings, QString::fromStdString(displayed.RawString()), enabled);
                UpdateNotice();
            }
        });
        connect(sign_in, &QPushButton::clicked, this, &PartyBar::ConnectDiscord);
        connect(play, &QPushButton::clicked, this, [this] {
            if (!Current() || !eligible(game)) {
                Disconnect(tr("Game or profile changed."));
                return;
            }
            play->setEnabled(false);
            status->setText(tr("In Discord, choose Invite to Game."));
            session->Play();
        });
        connect(cancel, &QPushButton::clicked, this, [this] { Disconnect(tr("Disconnected.")); });
        auto* timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this] {
            if (owner && !Current()) {
                Disconnect(tr("Profile changed. Connect again."));
            }
            room_lost = owner && !pending && RoomLost() ? room_lost + 1 : 0;
            if (room_lost == 20) {
                Disconnect(tr("Lost connection to your friend."));
            }
            RefreshProfile();
        });
        timer->start(250);
    }

    ~PartyBar() override {
        session.reset();
        Leave();
    }

    bool Launching() const {
        return pending.has_value();
    }

    bool Join(u64 id, const std::string& version) {
        return Current() && pending && Supported(id, version) && Attach(*pending);
    }

    void GameStopped() {
        if (attached) {
            Leave();
            Disconnect(tr("Game stopped."));
        }
    }

private:
    void UpdateNotice() {
        privacy->setText(direct->isChecked()
                             ? tr("Direct on: your friend can see your IP.")
                             : tr("Direct off: the relay hides your IP from your friend."));
    }

    bool RefreshProfile() {
        const auto current = profile();
        if (current == displayed && !privacy->text().isEmpty()) {
            return false;
        }
        displayed = current;
        const QSignalBlocker blocker(direct);
        direct->setChecked(DirectEnabled(settings, QString::fromStdString(current.RawString())));
        direct->setEnabled(current.IsValid() && !session);
        UpdateNotice();
        return true;
    }

    bool Current() const {
        return session && owner && *owner == profile();
    }

    void ConnectDiscord() {
        if (session) {
            return;
        }
        game = settings.value(QStringLiteral("game")).toString();
        if (!QFileInfo::exists(game)) {
            game = QFileDialog::getOpenFileName(this, tr("Select Mario Kart 8 Deluxe"), {},
                                                tr("Switch games (*.xci *.nsp *.XCI *.NSP)"));
            if (game.isEmpty()) {
                return;
            }
        }
        if (RefreshProfile()) {
            status->setText(tr("Profile changed. Check Direct before connecting."));
            return;
        }
        if (!displayed.IsValid() || !eligible(game)) {
            settings.remove(QStringLiteral("game"));
            status->setText(tr("Requires Mario Kart 8 Deluxe 4.0.1 and a local profile."));
            return;
        }
        settings.setValue(QStringLiteral("game"), game);
        owner = displayed;
        direct->setEnabled(false);
        sign_in->setEnabled(false);
        cancel->show();
        status->setText(tr("Waiting for browser consent…"));
        const FriendPlay::Game selected{fmt::format("{:016X}", TitleId), std::string{Version}};
        session = std::make_unique<FriendPlay::Session>(selected, direct->isChecked(), Events());
    }

    FriendPlay::Events Events() {
        return {
            .open_browser =
                [this](const std::string& url) {
                    QMetaObject::invokeMethod(
                        this,
                        [this, url] {
                            if (!Current()) {
                                return;
                            }
                            const QUrl target(QString::fromStdString(url), QUrl::StrictMode);
                            if (!target.isValid() || target.scheme() != u"https" ||
                                target.authority() != u"discord.com" ||
                                target.path() != u"/oauth2/authorize" ||
                                !QDesktopServices::openUrl(target)) {
                                Disconnect(tr("Unable to open Discord."));
                            }
                        },
                        Qt::QueuedConnection);
                },
            .connected =
                [this] {
                    QMetaObject::invokeMethod(
                        this,
                        [this] {
                            if (Current()) {
                                status->setText(tr("Discord connected"));
                                play->setEnabled(true);
                            }
                        },
                        Qt::QueuedConnection);
                },
            .launch =
                [this](const FriendPlay::Launch& request) {
                    QMetaObject::invokeMethod(
                        this, [this, request] { Launch(request); }, Qt::QueuedConnection);
                },
            .ended =
                [this](FriendPlay::EndReason reason) {
                    QMetaObject::invokeMethod(
                        this, [this, reason] { Ended(reason); }, Qt::QueuedConnection);
                },
        };
    }

    void Launch(const FriendPlay::Launch& request) {
        if (!Current() || attached || pending || !eligible(game)) {
            Disconnect(tr("Invitation unavailable or game version changed."));
            return;
        }
        play->setEnabled(false);
        pending = request;
        const bool running = boot(game);
        pending.reset();
        if (!running || !attached || !Current()) {
            Disconnect(tr("Unable to start friend play."));
            return;
        }
        session->Ready();
    }

    void Disconnect(const QString& reason) {
        if (!owner) {
            return;
        }
        owner.reset();
        status->setText(reason);
        cancel->hide();
        play->setEnabled(false);
        if (session) {
            session->Disconnect();
        }
        if (attached) {
            Leave();
            stop();
        }
    }

    void Ended(FriendPlay::EndReason reason) {
        session.reset();
        Disconnect(Message(reason));
        direct->setEnabled(displayed.IsValid());
        sign_in->setEnabled(true);
    }

    static QString Message(FriendPlay::EndReason reason) {
        using enum FriendPlay::EndReason;
        switch (reason) {
        case VersionMismatch:
            return tr("Both players need the same Lichii version");
        case SignInFailed:
            return tr("Discord sign-in failed.");
        case ServiceUnavailable:
            return tr("Friend service unavailable.");
        case FriendUnreachable:
            return tr("Could not reach your friend.");
        case FriendLeft:
            return tr("Your friend left.");
        case Disconnected:
            return tr("Disconnected.");
        }
        return tr("Friend session ended.");
    }

    std::function<Common::UUID()> profile;
    std::function<bool(const QString&)> eligible;
    std::function<bool(const QString&)> boot;
    std::function<void()> stop;
    QSettings settings{QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) +
                           QStringLiteral("/lichii/friends.ini"),
                       QSettings::IniFormat};
    Common::UUID displayed{};
    std::optional<Common::UUID> owner;
    std::optional<FriendPlay::Launch> pending;
    std::unique_ptr<FriendPlay::Session> session;
    QString game;
    int room_lost{};
    QLabel* privacy = new QLabel(this);
    QLabel* status = new QLabel(tr("Requires version 4.0.1"), this);
    QCheckBox* direct = new QCheckBox(tr("Direct (shares IP)"), this);
    QPushButton* sign_in = new QPushButton(tr("Connect Discord"), this);
    QPushButton* play = new QPushButton(tr("Play with friends"), this);
    QPushButton* cancel = new QPushButton(tr("Disconnect"), this);
};

} // namespace FriendLink
