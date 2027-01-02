// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QTimer>
#include <QWidget>

class QLabel;

namespace Spotlight {

/// Says in the corner of the library that a game is built, and goes away by itself.
class BuildReady final : public QWidget {
    Q_OBJECT

public:
    explicit BuildReady(QWidget* parent);
    /// `built` is the share of the game's code in the build. The rest runs with emulation.
    void Show(const QString& game, double built);
    /// How much of the parent's bottom edge something else covers.
    void SetBottomMargin(int margin);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void paintEvent(QPaintEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    void enterEvent(QEnterEvent*) override;
    void leaveEvent(QEvent*) override;

private:
    void Place();

    QLabel* title;
    QLabel* text;
    QTimer timer;
    int bottom = 0;
};

} // namespace Spotlight
