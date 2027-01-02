// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QWidget>

#include "lichii/spotlight/game_build_view.h"

class QBoxLayout;
class QLabel;

namespace Spotlight {

class PillButton;

namespace BuildParts {
class PartLine;
class Ring;
} // namespace BuildParts

/// A message about a build on the game's page.
class BuildNotice final : public QWidget {
    Q_OBJECT

public:
    explicit BuildNotice(QWidget* parent = nullptr);
    void SetMessage(const BuildMessage& next);
    /// A narrow card for a handheld or a TV, with the buttons below the words.
    void SetHandheld(bool on, qreal scale);

signals:
    void ActionRequested();
    void Dismissed();

protected:
    void paintEvent(QPaintEvent*) override;

private:
    bool handheld = false;
    qreal scale = 1.0;
    QBoxLayout* row;
    QLabel* icon;
    QLabel* title;
    QLabel* text;
    PillButton* dismiss;
    PillButton* action;
};

/// The panel on a game's page while Lichii builds it: how far it is, and Pause and Cancel.
class BuildStrip final : public QWidget {
    Q_OBJECT

public:
    explicit BuildStrip(QWidget* parent = nullptr);
    void SetProgress(const BuildProgress& next);
    /// A narrow card for a handheld or a TV, with the parts below each other.
    void SetHandheld(bool on, qreal scale);

signals:
    void PauseRequested();
    void ContinueRequested();
    void CancelRequested();

protected:
    void paintEvent(QPaintEvent*) override;

private:
    BuildProgress progress;
    bool handheld = false;
    qreal scale = 1.0;
    QBoxLayout* column;
    QBoxLayout* heading;
    QBoxLayout* words;
    QBoxLayout* parts;
    BuildParts::Ring* ring;
    QLabel* title;
    QLabel* text;
    QLabel* time;
    PillButton* cancel;
    PillButton* pause;
    BuildParts::PartLine* code;
    BuildParts::PartLine* shaders;
};

} // namespace Spotlight
