// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/build_line.h"

#include <cmath>

#include <QHBoxLayout>
#include <QPainter>
#include <QVBoxLayout>

#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/build_mark.h"
#include "lichii/spotlight/build_parts.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {

using namespace BuildParts;

class BuildLine::Details final : public QWidget {
public:
    explicit Details(BuildLine* line)
        : title(Text({}, Font(16, 600), Color::Text(), true)),
          code(new PartLine(QStringLiteral("cpu"), tr("Game code"),
                            tr("Only what the update changed is built again"))),
          shaders(new PartLine(QStringLiteral("stack"), tr("Shaders"),
                               tr("Only the new ones are prepared"))),
          pause(new PillButton({}, {}, PillButton::Kind::Control, 36)) {
        setFixedWidth(520);

        auto* column = new QVBoxLayout(this);
        const int margin = IsBigPictureActive() ? 0 : 20;
        column->setContentsMargins(margin, margin, margin, margin);
        column->setSpacing(18);
        auto* words = new QVBoxLayout;
        words->setSpacing(3);
        words->addWidget(title);
        words->addWidget(Text(tr("You can play now. What didn’t change is used right away, the "
                                 "rest runs with emulation until it’s ready."),
                              Font(14, 400), Color::TextSoft(), true));
        column->addLayout(words);
        column->addWidget(code);
        column->addWidget(shaders);
        column->addWidget(Line());
        auto* foot = new QHBoxLayout;
        foot->setSpacing(10);
        foot->addWidget(Text(tr("Your saves, settings and mods stay"), Font(13, 400),
                             Color::TextSecondary(), true),
                        1);
        foot->addWidget(pause);
        column->addLayout(foot);
        connect(pause, &QAbstractButton::clicked, line, [line] {
            if (line->view.update && line->view.update->paused) {
                emit line->ContinueRequested();
            } else {
                emit line->PauseRequested();
            }
        });
    }

    void Set(const BuildUpdate& update) {
        title->setText(update.title);
        code->SetPart(update.code);
        shaders->setVisible(update.shaders.has_value());
        if (update.shaders) {
            shaders->SetPart(*update.shaders);
        }
        pause->setText(update.paused ? tr("Continue") : tr("Pause"));
        pause->SetIcon(update.paused ? QStringLiteral("play") : QStringLiteral("pause"));
        FitBelow(this);
    }

private:
    QLabel* title;
    PartLine* code;
    PartLine* shaders;
    PillButton* pause;
};

BuildLine::BuildLine(QWidget* parent) : QAbstractButton(parent) {
    setFont(Font(13, 600));
    setAttribute(Qt::WA_Hover);
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    connect(this, &QAbstractButton::clicked, this, &BuildLine::Open);
    hide();
}

void BuildLine::SetView(const GameBuildView& next) {
    view = next;
    const auto& progress = view.update;
    // Only the update has something to open.
    setFocusPolicy(progress ? Qt::StrongFocus : Qt::NoFocus);
    setCursor(progress ? Qt::PointingHandCursor : Qt::ArrowCursor);
    if (!progress) {
        if (details) {
            details->window()->close();
        }
        setText(view.way == PlayWay::Build ? tr("Built for this PC") : QString{});
    } else {
        const double total = progress->code.kept + progress->code.made + progress->code.left;
        const int kept =
            total > 0 ? static_cast<int>(std::floor(progress->code.kept / total * 100 + 1e-9)) : 0;
        QString text = kept >= 100 ? tr("Code all kept, shaders being prepared")
                                   : tr("%1% kept, %2% being redone").arg(kept).arg(100 - kept);
        if (progress->paused) {
            text = tr("%1 · paused").arg(text);
        } else if (progress->seconds_left) {
            text = QStringLiteral("%1 · %2").arg(text, TimeLeft(*progress->seconds_left));
        }
        setText(text);
        if (details) {
            details->Set(*progress);
        }
    }
    setAccessibleName(text());
    updateGeometry();
    update();
}

void BuildLine::SetScale(qreal next) {
    scale = next;
    setFont(Font(qRound(13 * scale), 600));
    updateGeometry();
}

QSize BuildLine::sizeHint() const {
    return {fontMetrics().horizontalAdvance(text()) + qRound((view.update ? 72 : 54) * scale),
            qRound(34 * scale)};
}

QSize BuildLine::minimumSizeHint() const {
    return {qRound(44 * scale), qRound(34 * scale)};
}

void BuildLine::Open() {
    if (!view.update || details) {
        return;
    }
    details = new Details(this);
    details->Set(*view.update);
    OpenBelow(details, this, 13);
}

void BuildLine::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(HasKeyboardFocus(this) ? QPen(Color::Accent(), 2) : QPen(Qt::NoPen));
    painter.setBrush(view.update && underMouse() ? Color::ControlHover() : Color::Control());
    const qreal radius = Radius::Pill(height());
    painter.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), radius, radius);
    const qreal ratio = devicePixelRatioF();
    const int left = qRound(14 * scale);
    const int side = qRound(16 * scale);
    if (view.update) {
        PaintSmallRing(painter, QRectF(left, (height() - side) / 2.0, side, side),
                       view.update->fraction);
        const int caret = qRound(12 * scale);
        painter.drawPixmap(width() - 2 * caret, (height() - caret) / 2,
                           IconPixmap(u"caret-right", caret, Color::TextSecondary(), ratio));
    } else {
        painter.drawPixmap(left, (height() - side) / 2,
                           IconPixmap(u"desktop", side, Color::Success(), ratio));
    }
    painter.setPen(Color::Text());
    painter.setFont(font());
    const QRect area(qRound(38 * scale), 0,
                     width() - qRound((view.update ? 70 : 52) * scale), height());
    painter.drawText(area, Qt::AlignLeft | Qt::AlignVCenter,
                     fontMetrics().elidedText(text(), Qt::ElideRight, area.width()));
}

} // namespace Spotlight
