// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>

#include <QLabel>
#include <QPixmap>

#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/game_build_view.h"

class QDialog;

/// The pieces the screens for game builds share.
namespace Spotlight::BuildParts {

QLabel* Text(const QString& text, const QFont& font, const QColor& color, bool wrap = false);
QLabel* Picture(QStringView name, int size, const QColor& color);
QWidget* Line();
/// How much larger than on a desktop text is in Big Picture, which draws for the couch.
qreal TextScale(BigPictureFormFactor factor, qreal tv_scale);

/// "1.6 GB", "312 GB"
QString Size(u64 bytes);
/// "42%", rounded down so that only a finished build says 100%.
QString Percent(double fraction);
/// "About 9 min left"
QString TimeLeft(u64 seconds);

/// Shows `content` below `anchor`, as wide as the content is, and deletes it once it closes. In
/// Big Picture it is a window in the middle, which a controller reaches.
QWidget* OpenBelow(QWidget* content, QWidget* anchor, int gap, std::function<void()> closed = {});
/// Call it after the content's height changed.
void FitBelow(QWidget* content);
/// Return and Enter click the button that has the focus.
void ClickOnReturn(QDialog* dialog);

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

/// The same without the number, to go beside text.
void PaintSmallRing(QPainter& painter, const QRectF& rect, double fraction);

/// A game's own icon, or a picture of a screen for a game without one.
class GameIcon final : public QWidget {
public:
    GameIcon(const QPixmap& icon, int side, qreal radius, QWidget* parent = nullptr);

protected:
    void paintEvent(QPaintEvent*) override;

private:
    QPixmap icon;
    qreal radius;
};

/// One part of a build: its name, how far it is, a bar and a line about it.
class PartLine final : public QWidget {
public:
    PartLine(const QString& icon, const QString& name, const QString& about,
             QWidget* parent = nullptr);
    void SetPart(const BuildPart& next);
    /// For a handheld or a TV: larger, and without the line about it.
    void SetHandheld(bool on, qreal scale);

private:
    class Bar;
    QString icon_name;
    Bar* bar;
    QLabel* icon;
    QLabel* name;
    QLabel* about;
    QLabel* state;
};

} // namespace Spotlight::BuildParts
