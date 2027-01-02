// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>

#include <QAbstractButton>
#include <QPixmap>
#include <QPointer>

#include "lichii/spotlight/game_build_view.h"

namespace Spotlight {

/// The button in the top bar for what Lichii builds in the background, whichever game is open. It
/// hides while there is nothing. A click lists the games.
class BuildBackground final : public QAbstractButton {
    Q_OBJECT

public:
    using IconOf = std::function<QPixmap(u64 id)>;

    explicit BuildBackground(QWidget* parent = nullptr);
    void SetIcons(IconOf icon_of);
    /// An empty list hides the button.
    void SetWork(const BuildWorkList& next);
    void SetButtonHeight(int next_height, int font_px = 0);
    /// Shows only the ring, for a bar without room for the words.
    void SetRingOnly(bool on);
    /// The width with the words.
    int FullWidth() const;
    QSize sizeHint() const override;
    bool HasWork() const {
        return !work.games.empty();
    }

signals:
    void PauseRequested();
    void ContinueRequested();
    /// The button came, went or needs another width.
    void Resized();

protected:
    void paintEvent(QPaintEvent*) override;

private:
    class List;
    void Open();

    BuildWorkList work;
    IconOf icon_of;
    QPointer<List> list;
    double fraction = 0;
    int height = 40;
    int full_width = 0;
    bool ring_only = false;
};

} // namespace Spotlight
