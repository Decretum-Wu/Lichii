// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QPixmap>

#include "lichii/spotlight/dialog.h"
#include "lichii/spotlight/game_build_view.h"

namespace Spotlight {

/// Asks once before a game is built: how long, how much space, and what stays as it is.
/// exec() returns Accepted to build.
class BuildChoiceDialog final : public Dialog {
    Q_OBJECT

public:
    BuildChoiceDialog(const BuildPlan& plan, const QPixmap& icon, QWidget* parent);
};

} // namespace Spotlight
