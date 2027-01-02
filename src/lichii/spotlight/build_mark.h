// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <map>

#include <QObject>

#include "lichii/spotlight/game_build_view.h"

class QPainter;
class QRect;

namespace Spotlight {

/// Which games are built for this PC, for the tiles of the library.
class BuildMarks final : public QObject {
    Q_OBJECT

public:
    static BuildMarks& Instance();
    void Set(u64 program_id, BuildMark mark);
    BuildMark Of(u64 program_id) const;

signals:
    void Changed();

private:
    std::map<u64, BuildMark> marks;
};

inline constexpr int BuildMarkSize = 24;

void PaintBuildMark(QPainter& painter, const QRect& rect, const BuildMark& mark);
/// What the mark means, for the tile's tooltip.
QString BuildMarkToolTip(const BuildMark& mark);

} // namespace Spotlight
