// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QTemporaryDir>
#include <QTest>
#include "lichii/multiplayer/friend_preferences.h"

class FriendPreferences final : public QObject {
    Q_OBJECT

private slots:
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
