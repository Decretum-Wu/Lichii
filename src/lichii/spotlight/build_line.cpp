// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/build_line.h"

#include <algorithm>
#include <cmath>

#include <QHBoxLayout>
#include <QKeyEvent>
#include <QPainter>
#include <QScreen>
#include <QVBoxLayout>

#include "lichii/spotlight/build_parts.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {

using namespace BuildParts;

class BuildLine::Details final : public QWidget {
public:
    explicit Details(BuildLine* line)
        : QWidget(line, Qt::Popup | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint),
          title(Text({}, Font(16, 600), Color::Text(), true)),
          code(new PartLine(QStringLiteral("cpu"), tr("Game code"),
                            tr("Only what the update changed is built again"))),
          shaders(new PartLine(QStringLiteral("stack"), tr("Shaders"),
                               tr("Only the new ones are prepared"))),
          pause(new PillButton({}, {}, PillButton::Kind::Control, 36)) {
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_NoMouseReplay);
        setAttribute(Qt::WA_DeleteOnClose);
        setFocusPolicy(Qt::StrongFocus);
        setFixedWidth(520);
        FadeInOnShow(this, Motion::Hover);

        auto* column = new QVBoxLayout(this);
        column->setContentsMargins(20, 20, 20, 20);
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
        resize(width(), layout()->totalHeightForWidth(width()));
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Color::Stroke());
        painter.setBrush(Color::MenuPanel());
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), Radius::Panel,
                                Radius::Panel);
    }

    void keyPressEvent(QKeyEvent* event) override {
        if (event->key() == Qt::Key_Escape) {
            close();
        } else if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            pause->click();
        } else {
            QWidget::keyPressEvent(event);
        }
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
            details->close();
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

QSize BuildLine::sizeHint() const {
    return {fontMetrics().horizontalAdvance(text()) + (view.update ? 72 : 54), 34};
}

QSize BuildLine::minimumSizeHint() const {
    return {44, 34};
}

void BuildLine::Open() {
    if (!view.update || details) {
        return;
    }
    details = new Details(this);
    details->Set(*view.update);
    const QPoint below = mapToGlobal(QPoint{0, height() + 13});
    const QRect area = screen()->availableGeometry();
    details->move(std::clamp(below.x(), area.left(),
                             std::max(area.left(), area.right() - details->width() + 1)),
                  std::clamp(below.y(), area.top(),
                             std::max(area.top(), area.bottom() - details->height() + 1)));
    details->show();
    details->setFocus(Qt::PopupFocusReason);
}

void BuildLine::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(HasKeyboardFocus(this) ? QPen(Color::Accent(), 2) : QPen(Qt::NoPen));
    painter.setBrush(view.update && underMouse() ? Color::ControlHover() : Color::Control());
    painter.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), 16, 16);
    const qreal ratio = devicePixelRatioF();
    if (view.update) {
        constexpr qreal stroke = 2.5;
        const QRectF ring =
            QRectF(14, (height() - 16) / 2.0, 16, 16)
                .adjusted(stroke / 2, stroke / 2, -stroke / 2, -stroke / 2);
        painter.setBrush(Qt::NoBrush);
        painter.setPen(QPen(Color::Ink(0x38, 0x33), stroke));
        painter.drawEllipse(ring);
        painter.setPen(QPen(Color::Accent(), stroke, Qt::SolidLine, Qt::RoundCap));
        painter.drawArc(ring, 90 * 16,
                        -qRound(std::clamp(view.update->fraction, 0.0, 1.0) * 360 * 16));
        painter.drawPixmap(width() - 24, (height() - 12) / 2,
                           IconPixmap(u"caret-right", 12, Color::TextSecondary(), ratio));
    } else {
        painter.drawPixmap(14, (height() - 16) / 2,
                           IconPixmap(u"desktop", 16, Color::Success(), ratio));
    }
    painter.setPen(Color::Text());
    painter.setFont(font());
    const QRect area(38, 0, width() - (view.update ? 70 : 52), height());
    painter.drawText(area, Qt::AlignLeft | Qt::AlignVCenter,
                     fontMetrics().elidedText(text(), Qt::ElideRight, area.width()));
}

} // namespace Spotlight
