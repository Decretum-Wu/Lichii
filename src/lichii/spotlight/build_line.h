// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QAbstractButton>
#include <QPointer>

#include "lichii/spotlight/game_build_view.h"

namespace Spotlight {

/// The line beside Play about a game that is built: that it is, or how far its update is. A click
/// opens what is kept and what is redone.
class BuildLine final : public QAbstractButton {
    Q_OBJECT

public:
    explicit BuildLine(QWidget* parent = nullptr);
    void SetView(const GameBuildView& next);
    void SetScale(qreal next);
    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

signals:
    void PauseRequested();
    void ContinueRequested();

protected:
    void paintEvent(QPaintEvent*) override;

private:
    class Details;
    void Open();

    GameBuildView view;
    qreal scale = 1.0;
    QPointer<Details> details;
};

} // namespace Spotlight
