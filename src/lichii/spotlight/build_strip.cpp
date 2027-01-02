// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/build_strip.h"

#include <QHBoxLayout>
#include <QPainter>
#include <QVBoxLayout>

#include "lichii/spotlight/build_parts.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {

using namespace BuildParts;

namespace {

void PaintPanel(QWidget* widget) {
    QPainter painter(widget);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Color::StrokeSubtle());
    painter.setBrush(Color::WithAlpha(Color::Dialog(), 255));
    painter.drawRoundedRect(QRectF(widget->rect()).adjusted(0.5, 0.5, -0.5, -0.5), Radius::Card,
                            Radius::Card);
}

QColor ToneColor(BuildMessage::Tone tone) {
    switch (tone) {
    case BuildMessage::Tone::Success:
        return Color::Success();
    case BuildMessage::Tone::Warning:
        return Color::Warning();
    case BuildMessage::Tone::Info:
        break;
    }
    return Color::Info();
}

} // namespace

BuildNotice::BuildNotice(QWidget* parent)
    : QWidget(parent), row(new QHBoxLayout(this)), icon(new QLabel), title(Text({}, Font(16, 600), Color::Text(), true)),
      text(Text({}, Font(14, 400), Color::TextSoft(), true)),
      dismiss(new PillButton({}, {}, PillButton::Kind::Control, 40)),
      action(new PillButton({}, {}, PillButton::Kind::Light, 40)) {
    row->setContentsMargins(20, 20, 20, 20);
    row->setSpacing(10);
    icon->setFixedSize(44, 44);
    icon->setAlignment(Qt::AlignCenter);
    row->addWidget(icon);
    row->addSpacing(6);
    auto* words = new QVBoxLayout;
    words->setSpacing(3);
    words->addWidget(title);
    words->addWidget(text);
    row->addLayout(words, 1);
    row->addSpacing(6);
    auto* buttons = new QHBoxLayout;
    buttons->setSpacing(10);
    buttons->addStretch();
    buttons->addWidget(dismiss);
    buttons->addWidget(action);
    row->addLayout(buttons);
    connect(dismiss, &QAbstractButton::clicked, this, &BuildNotice::Dismissed);
    connect(action, &QAbstractButton::clicked, this, &BuildNotice::ActionRequested);
}

void BuildNotice::SetMessage(const BuildMessage& next) {
    icon->setPixmap(IconPixmap(next.icon, 21, ToneColor(next.tone), devicePixelRatioF()));
    icon->setStyleSheet(QStringLiteral("background: %1; border-radius: %2px;")
                            .arg(CssColor(Color::Fill()))
                            .arg(Radius::Row));
    title->setText(next.title);
    text->setText(next.text);
    text->setVisible(!next.text.isEmpty());
    dismiss->setText(next.dismiss);
    dismiss->setVisible(!next.dismiss.isEmpty());
    action->setText(next.action);
    action->setVisible(!next.action.isEmpty());
    action->setProperty("controllerAboveLibrary", !next.action.isEmpty());
    dismiss->setProperty("controllerAboveLibrary", next.action.isEmpty());
}

void BuildNotice::SetHandheld(bool on, qreal next_scale) {
    if (handheld == on && qFuzzyCompare(scale, next_scale)) {
        return;
    }
    handheld = on;
    scale = next_scale;
    row->setDirection(on ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    icon->setVisible(!on);
    title->setFont(Font(qRound(16 * scale), 600));
    text->setFont(Font(qRound(14 * scale), 400));
    for (auto* button : {dismiss, action}) {
        button->SetButtonHeight(qRound(40 * scale), on ? qRound(14 * scale) : 0);
    }
}

void BuildNotice::paintEvent(QPaintEvent*) {
    PaintPanel(this);
}

BuildStrip::BuildStrip(QWidget* parent)
    : QWidget(parent), column(new QVBoxLayout(this)), heading(new QHBoxLayout),
      words(new QVBoxLayout), parts(new QHBoxLayout), ring(new Ring(52)), title(Text({}, Font(16, 600), Color::Text(), true)),
      text(Text({}, Font(14, 400), Color::TextSoft(), true)),
      time(Text({}, Font(14, 500), Color::TextSoft())),
      cancel(new PillButton(tr("Cancel"), {}, PillButton::Kind::Control, 40)),
      pause(new PillButton({}, {}, PillButton::Kind::Control, 40)),
      code(new PartLine(QStringLiteral("cpu"), tr("Game code"),
                        tr("The game’s own program, part by part"))),
      shaders(new PartLine(QStringLiteral("stack"), tr("Shaders"),
                           tr("What draws the picture, prepared before you need it"))) {
    column->setContentsMargins(20, 20, 20, 20);
    column->setSpacing(18);

    heading->setSpacing(10);
    heading->addWidget(ring);
    heading->addSpacing(6);
    words->setSpacing(3);
    words->addWidget(title);
    words->addWidget(text);
    heading->addLayout(words, 1);
    heading->addWidget(time);
    heading->addSpacing(6);
    heading->addWidget(cancel);
    heading->addWidget(pause);
    column->addLayout(heading);

    parts->setSpacing(36);
    parts->addWidget(code, 1);
    parts->addWidget(shaders, 1);
    column->addLayout(parts);

    pause->setProperty("controllerAboveLibrary", true);
    connect(cancel, &QAbstractButton::clicked, this, &BuildStrip::CancelRequested);
    connect(pause, &QAbstractButton::clicked, this, [this] {
        if (progress.stage == BuildProgress::Stage::Paused) {
            emit ContinueRequested();
        } else {
            emit PauseRequested();
        }
    });
    SetProgress({});
}

void BuildStrip::SetProgress(const BuildProgress& next) {
    using enum BuildProgress::Stage;
    progress = next;
    const auto stage = next.stage;
    ring->SetFraction(next.fraction);
    ring->setAccessibleName(Percent(next.fraction));
    switch (stage) {
    case Waiting:
        title->setText(tr("Waiting to be built"));
        text->setText(tr("Another game comes first. Play uses emulation until it’s done."));
        break;
    case Building:
        title->setText(tr("Building for this PC"));
        text->setText(
            tr("Play uses emulation until it’s done. Building goes slower while you play."));
        break;
    case Resumed:
        title->setText(tr("Picked up where it stopped"));
        text->setText(tr("Lichii was closed at %1. Every finished part is kept, so nothing starts "
                         "over.")
                          .arg(Percent(next.stopped_at)));
        break;
    case Paused:
        title->setText(tr("Building is paused"));
        text->setText(tr("Every finished part is kept. Play uses emulation until it’s done."));
        break;
    }
    if (handheld && stage != Waiting) {
        title->setText(tr("%1 · %2").arg(stage == Paused ? tr("Paused") : tr("Building"),
                                         Percent(next.fraction)));
    }
    const bool paused = stage == Paused;
    time->setVisible(!paused && next.seconds_left.has_value());
    time->setText(next.seconds_left ? TimeLeft(*next.seconds_left) : QString{});
    pause->setText(paused ? tr("Continue") : tr("Pause"));
    pause->SetIcon(paused ? QStringLiteral("play") : QStringLiteral("pause"));
    code->SetPart(next.code);
    shaders->setVisible(next.shaders.has_value());
    if (next.shaders) {
        shaders->SetPart(*next.shaders);
    }
}

void BuildStrip::SetHandheld(bool on, qreal next_scale) {
    if (handheld == on && qFuzzyCompare(scale, next_scale)) {
        return;
    }
    scale = next_scale;
    if (handheld != on) {
        handheld = on;
        parts->setDirection(on ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
        ring->setVisible(!on);
        words->removeWidget(text);
        words->removeWidget(time);
        heading->removeWidget(time);
        column->removeWidget(text);
        if (on) {
            words->addWidget(time);
            column->addWidget(text);
        } else {
            words->addWidget(text);
            heading->insertWidget(heading->indexOf(cancel) - 1, time);
        }
    }
    title->setFont(Font(qRound(16 * scale), 600));
    text->setFont(Font(qRound((on ? 13 : 14) * scale), 400));
    time->setFont(Font(qRound(14 * scale), 500));
    for (auto* button : {cancel, pause}) {
        button->SetButtonHeight(qRound(40 * scale), on ? qRound(14 * scale) : 0);
    }
    for (auto* part : {code, shaders}) {
        part->SetHandheld(on, scale);
    }
    parts->setSpacing(on ? qRound(14 * scale) : 36);
    column->setSpacing(on ? qRound(14 * scale) : 18);
    SetProgress(BuildProgress{progress});
}

void BuildStrip::paintEvent(QPaintEvent*) {
    PaintPanel(this);
}

} // namespace Spotlight
