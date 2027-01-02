// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <vector>

#include <QPixmap>

#include "lichii/spotlight/dialog.h"
#include "lichii/spotlight/game_build_view.h"

class QLabel;
class QVBoxLayout;

namespace Spotlight {

/// The builds on this PC with the space each takes. Remove asks in the row itself.
class BuildStorageDialog final : public Dialog {
    Q_OBJECT

public:
    using IconOf = std::function<QPixmap(u64 id)>;

    BuildStorageDialog(std::vector<StoredBuild> builds, IconOf icon_of, QWidget* parent);

signals:
    void RemoveRequested(quint64 id);

private:
    void Fill(const QString& focus = {});
    QWidget* MakeRow(const StoredBuild& build);

    std::vector<StoredBuild> builds;
    IconOf icon_of;
    std::optional<u64> asking;
    QLabel* summary;
    QWidget* list = nullptr;
    QVBoxLayout* column;
};

} // namespace Spotlight
