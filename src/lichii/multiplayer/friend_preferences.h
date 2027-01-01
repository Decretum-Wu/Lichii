// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QRegularExpression>
#include <QSettings>
#include <QStringList>
#include "friend_play/session.h"

namespace FriendLink {

inline bool ValidDisplayName(const QString& name) {
    return FriendPlay::IsSafeDisplayName(name.toStdString());
}

inline QString RoomNickname(const QString& name) {
    static const QRegularExpression accents{QStringLiteral(R"(\p{M})")};
    static const QRegularExpression unsupported{QStringLiteral("[^a-zA-Z0-9._ -]")};
    const auto alias = name.normalized(QString::NormalizationForm_D)
                           .remove(accents)
                           .replace(unsupported, QStringLiteral(" "))
                           .simplified()
                           .left(20)
                           .trimmed();
    return alias.isEmpty() ? QStringLiteral("Player") : alias.leftJustified(4, u'_');
}

inline QStringList MemberLabels(const std::vector<FriendPlay::Member>& members) {
    QStringList names;
    for (const auto& member : members) {
        names.append(QString::fromStdString(member.display_name.empty() ? member.nickname
                                                                        : member.display_name));
    }
    QStringList labels;
    for (size_t i = 0; i < members.size(); ++i) {
        const auto& name = names.at(i);
        if (!labels.contains(name, Qt::CaseInsensitive)) {
            labels.append(name);
            continue;
        }
        const auto alias = QString::fromStdString(members[i].nickname);
        const auto base = RoomNickname(name);
        int number = alias == base ? 2 : alias.section(u' ', -1).toInt();
        if (number < 2 || number > FriendPlay::MaxPlayers) {
            number = 2;
        }
        QString label;
        do {
            label = QStringLiteral("%1 (%2)").arg(name, QString::number(number++));
        } while (names.contains(label, Qt::CaseInsensitive) ||
                 labels.contains(label, Qt::CaseInsensitive));
        labels.append(label);
    }
    return labels;
}

inline QString PlayerName(const QSettings& settings, const QString& profile,
                          const QString& discord_name) {
    if (discord_name.isEmpty()) {
        return settings.value(QStringLiteral("nickname/") + profile, QStringLiteral("Player"))
            .toString();
    }
    const auto saved = settings.value(QStringLiteral("display_name/") + profile).toString();
    return ValidDisplayName(saved) ? saved : discord_name;
}

inline void RememberName(QSettings& settings, const QString& profile, const QString& discord_name,
                         const QString& chosen) {
    if (discord_name.isEmpty()) {
        settings.setValue(QStringLiteral("nickname/") + profile, chosen);
    } else if (chosen == discord_name) {
        settings.remove(QStringLiteral("display_name/") + profile);
    } else {
        settings.setValue(QStringLiteral("display_name/") + profile, chosen);
    }
    settings.sync();
}

inline bool DirectEnabled(const QSettings& settings, const QString& profile) {
    return settings.value(QStringLiteral("direct/") + profile, true).toBool();
}

inline void SetDirectEnabled(QSettings& settings, const QString& profile, bool enabled) {
    settings.setValue(QStringLiteral("direct/") + profile, enabled);
    settings.sync();
}

} // namespace FriendLink
