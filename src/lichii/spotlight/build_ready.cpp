// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/build_ready.h"

#include <algorithm>
#include <chrono>

#include <QEvent>
#include <QHBoxLayout>
#include <QPainter>
#include <QVBoxLayout>

#include "lichii/spotlight/build_parts.h"
#include "lichii/spotlight/theme.h"

namespace Spotlight {

using namespace BuildParts;
using namespace std::chrono_literals;

namespace {
constexpr int Width = 420;
constexpr int Margin = 32;
constexpr auto Shown = 8s;
} // namespace

BuildReady::BuildReady(QWidget* parent)
    : QWidget(parent), title(Text({}, Font(15, 600), Color::Text(), true)),
      text(Text({}, Font(14, 400), Color::TextSoft(), true)) {
    setObjectName(QStringLiteral("buildReady"));
    auto* row = new QHBoxLayout(this);
    row->setContentsMargins(18, 18, 18, 18);
    row->setSpacing(16);
    row->addWidget(Picture(u"desktop", 22, Color::Success()), 0, Qt::AlignTop);
    auto* words = new QVBoxLayout;
    words->setSpacing(3);
    words->addWidget(title);
    words->addWidget(text);
    row->addLayout(words, 1);
    timer.setSingleShot(true);
    connect(&timer, &QTimer::timeout, this, &QWidget::hide);
    parent->installEventFilter(this);
    hide();
}

void BuildReady::Show(const QString& game, double built) {
    title->setText(tr("%1 is built for this PC").arg(game));
    text->setText(built < 0.99 ? tr("Play now starts it directly, with the same save. %1 is built, "
                                    "the rest runs with emulation, which is normal for some games.")
                                     .arg(Percent(built))
                               : tr("Play now starts it directly, with the same save."));
    Place();
    show();
    raise();
    if (isVisible()) {
        timer.start(Shown);
    }
}

void BuildReady::showEvent(QShowEvent* event) {
    // After a game, when the library shows again.
    Place();
    timer.start(Shown);
    QWidget::showEvent(event);
}

void BuildReady::SetBottomMargin(int margin) {
    bottom = margin;
    Place();
}

void BuildReady::Place() {
    setFixedWidth(std::min(Width, parentWidget()->width() - 2 * Margin));
    layout()->invalidate();
    resize(width(), layout()->totalHeightForWidth(width()));
    move(parentWidget()->width() - width() - Margin,
         parentWidget()->height() - height() - Margin - bottom);
}

bool BuildReady::eventFilter(QObject* watched, QEvent* event) {
    if (event->type() == QEvent::Resize && isVisible()) {
        Place();
    }
    return QWidget::eventFilter(watched, event);
}

void BuildReady::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Color::Stroke());
    painter.setBrush(Color::Dialog());
    painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), Radius::Panel,
                            Radius::Panel);
}

void BuildReady::mousePressEvent(QMouseEvent*) {
    hide();
}

void BuildReady::enterEvent(QEnterEvent*) {
    timer.stop();
}

void BuildReady::leaveEvent(QEvent*) {
    timer.start(Shown);
}

} // namespace Spotlight
