// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QAbstractButton>
#include <QPointer>

#include "lichii/spotlight/game_build_view.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {

/// The arrow at the end of the Play button, and the menu with the ways to play the game.
class PlayWays final : public QAbstractButton {
    Q_OBJECT

public:
    explicit PlayWays(QWidget* parent = nullptr);
    void SetView(const GameBuildView& next);
    void SetButtonHeight(int next_height);
    /// Opens the menu with its left edge at `anchor`'s.
    void Open(QWidget* anchor);
    QSize sizeHint() const override;

signals:
    void BuildRequested();
    /// Play now this way, without changing how the game starts next time.
    void PlayOnceRequested(Spotlight::PlayWay way);
    void WayChosen(Spotlight::PlayWay way);
    void StorageRequested();

protected:
    void paintEvent(QPaintEvent*) override;
    void enterEvent(QEnterEvent*) override;
    void leaveEvent(QEvent*) override;

private:
    QWidget* MakeMenu();

    GameBuildView view;
    int height = 44;
    QPointer<QWidget> open;
    HoverFade hover{this};
};

} // namespace Spotlight
