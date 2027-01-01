// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QTemporaryDir>
#include <QTest>
#include "lichii/multiplayer/friend_games.h"
#include "lichii/multiplayer/friend_preferences.h"

class FriendPreferences final : public QObject {
    Q_OBJECT

private slots:
    void DisplayNameFollowsDiscordUntilEdited() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath(QStringLiteral("friends.ini"));
        const auto first = QStringLiteral("first");
        const auto second = QStringLiteral("second");
        const auto original = QStringLiteral("雪 🏁");
        const auto renamed = QStringLiteral("Harper");
        const auto custom = QStringLiteral("Racer 🌙");
        {
            QSettings settings(path, QSettings::IniFormat);
            QCOMPARE(FriendLink::PlayerName(settings, first, original), original);
            FriendLink::RememberName(settings, first, original, original);
            QCOMPARE(FriendLink::PlayerName(settings, first, renamed), renamed);
            FriendLink::RememberName(settings, first, renamed, custom);
        }
        QSettings settings(path, QSettings::IniFormat);
        QCOMPARE(FriendLink::PlayerName(settings, first, renamed), custom);
        QCOMPARE(FriendLink::PlayerName(settings, second, renamed), renamed);
        FriendLink::RememberName(settings, first, renamed, renamed);
        QCOMPARE(FriendLink::PlayerName(settings, first, original), original);
        FriendLink::RememberName(settings, first, {}, QStringLiteral("Legacy"));
        QCOMPARE(FriendLink::PlayerName(settings, first, {}), QStringLiteral("Legacy"));
        QCOMPARE(FriendLink::PlayerName(settings, first, original), original);
    }

    void UnicodeNamesUsePlainRoomAliases() {
        const auto emoji = QStringLiteral("🏁");
        QVERIFY(FriendLink::ValidDisplayName(emoji.repeated(32)));
        QVERIFY(!FriendLink::ValidDisplayName(emoji.repeated(33)));
        QVERIFY(FriendLink::ValidDisplayName(QStringLiteral("Zoë 👩‍🚀")));
        QVERIFY(!FriendLink::ValidDisplayName(QStringLiteral("<b>Name</b>")));
        QVERIFY(!FriendLink::ValidDisplayName(QStringLiteral("One\nTwo")));
        QVERIFY(!FriendLink::ValidDisplayName(QStringLiteral("One\u2028Two")));
        QVERIFY(!FriendLink::ValidDisplayName(QStringLiteral("One\u202eTwo")));
        QVERIFY(!FriendLink::ValidDisplayName(QStringLiteral(" ")));
        QCOMPARE(FriendLink::RoomNickname(QStringLiteral("Player 1")), QStringLiteral("Player 1"));
        QCOMPARE(FriendLink::RoomNickname(QStringLiteral("雪 🏁")), QStringLiteral("Player"));
        QCOMPARE(FriendLink::RoomNickname(QStringLiteral("Zoë 👩‍🚀")),
                 QStringLiteral("Zoe_"));
        QCOMPARE(FriendLink::RoomNickname(QStringLiteral("A")), QStringLiteral("A___"));
        QCOMPARE(FriendLink::RoomNickname(QStringLiteral("R").repeated(32)).size(), 20);
    }

    void DuplicateNamesKeepServerNumbersWithoutExposingAliases() {
        using namespace FriendPlay;
        std::vector<Member> players{
            {"a", "Zoe_", true, Route::None, {}, "Zoë 🏁"},
            {"b", "Zoe_ 2", false, Route::Direct, {}, "Zoë 🏁"},
            {"c", "Zoe_ 5", false, Route::Turn, {}, "Zoë 🏁"},
            {"d", "Racer 2", false, Route::Direct, {}, "Racer 2"},
        };
        auto labels = FriendLink::MemberLabels(players);
        QCOMPARE(labels[0], QStringLiteral("Zoë 🏁"));
        QCOMPARE(labels[1], QStringLiteral("Zoë 🏁 (2)"));
        QCOMPARE(labels[2], QStringLiteral("Zoë 🏁 (5)"));
        QCOMPARE(labels[3], QStringLiteral("Racer 2"));
        players.push_back({"e", "Two_", false, Route::Turn, {}, "Zoë 🏁 (2)"});
        players.push_back({"f", "Other", false, Route::Direct, {}, "Zoë 🏁"});
        labels = FriendLink::MemberLabels(players);
        QCOMPARE(labels[1], QStringLiteral("Zoë 🏁 (3)"));
        QCOMPARE(labels[4], QStringLiteral("Zoë 🏁 (2)"));
        QCOMPARE(labels[5], QStringLiteral("Zoë 🏁 (4)"));
    }

    void GameModeUsesConsoleLimitsAndAllowsUnknownGames() {
        const auto kart = FriendLink::GameMode({"0100152000022000", "4.0.1"});
        QVERIFY(kart.tested);
        QVERIFY(FriendLink::GameMode({"0100152000022000", "1.4.0"}).tested);
        QVERIFY(FriendLink::GameMode({"0400C3F00006E000", "1.9.0"}).tested);
        QVERIFY(!FriendLink::GameMode({"0400C3F00006E000", "1.0"}).tested);
        const auto smash = FriendLink::GameMode({"01006A800016E000", "1.0.0"});
        QVERIFY(smash.tested);
        QCOMPARE(smash.consoles, 4);
        QCOMPARE(kart.consoles, 8);
        QVERIFY(kart.instructions.contains(QStringLiteral("Wireless Play")));
        QCOMPARE(FriendLink::GameMode({"010015100B514000", "1.0"}).consoles, 0);
        const auto unknown = FriendLink::GameMode({"010000000000FFFF", "1.0"});
        QVERIFY(!unknown.tested);
        QCOMPARE(unknown.consoles, FriendPlay::MaxPlayers);
    }

    void DirectDefaultsOnAndRemembersEachProfile() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath(QStringLiteral("friends.ini"));
        const auto first = QStringLiteral("first");
        const auto second = QStringLiteral("second");
        {
            QSettings settings(path, QSettings::IniFormat);
            QVERIFY(FriendLink::DirectEnabled(settings, first));
            FriendLink::SetDirectEnabled(settings, first, false);
            QVERIFY(FriendLink::DirectEnabled(settings, second));
        }
        QSettings saved(path, QSettings::IniFormat);
        QVERIFY(!FriendLink::DirectEnabled(saved, first));
        FriendLink::SetDirectEnabled(saved, second, false);
        FriendLink::SetDirectEnabled(saved, first, true);
        QVERIFY(FriendLink::DirectEnabled(saved, first));
        QVERIFY(!FriendLink::DirectEnabled(saved, second));
    }
};

QTEST_GUILESS_MAIN(FriendPreferences)
#include "qt_friend_preferences.moc"
