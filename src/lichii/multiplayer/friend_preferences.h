// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QSettings>

namespace FriendLink {

inline bool DirectEnabled(const QSettings& settings, const QString& profile) {
    return settings.value(QStringLiteral("direct/") + profile, true).toBool();
}

inline void SetDirectEnabled(QSettings& settings, const QString& profile, bool enabled) {
    settings.setValue(QStringLiteral("direct/") + profile, enabled);
    settings.sync();
}

} // namespace FriendLink
