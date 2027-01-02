// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QLabel>

#include "lichii/spotlight/game_build_view.h"

/// The pieces the screens for game builds share.
namespace Spotlight::BuildParts {

QLabel* Text(const QString& text, const QFont& font, const QColor& color, bool wrap = false);
QLabel* Picture(QStringView name, int size, const QColor& color);
QWidget* Line();

/// "1.6 GB", "312 GB"
QString Size(u64 bytes);
/// "42%", rounded down so that only a finished build says 100%.
QString Percent(double fraction);
/// "About 9 min left"
QString TimeLeft(u64 seconds);

/// How far a build is, as a ring around the number.
class Ring final : public QWidget {
public:
    explicit Ring(int diameter, QWidget* parent = nullptr);
    void SetFraction(double next);

protected:
    void paintEvent(QPaintEvent*) override;

private:
    double fraction = 0;
};

/// One part of a build: its name, how far it is, a bar and a line about it.
class PartLine final : public QWidget {
public:
    PartLine(const QString& icon, const QString& name, const QString& about,
             QWidget* parent = nullptr);
    void SetPart(const BuildPart& next);

private:
    class Bar;
    Bar* bar;
    QLabel* state;
};

} // namespace Spotlight::BuildParts
