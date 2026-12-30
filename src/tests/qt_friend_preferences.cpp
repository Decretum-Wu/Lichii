// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QTemporaryDir>
#include <QTest>
#include "lichii/multiplayer/friend_games.h"
#include "lichii/multiplayer/friend_preferences.h"

class FriendPreferences final : public QObject {
    Q_OBJECT

private slots:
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
