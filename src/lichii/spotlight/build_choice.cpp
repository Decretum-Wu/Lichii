// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/build_choice.h"

#include <QHBoxLayout>
#include <QPainter>
#include <QVBoxLayout>

#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/build_parts.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {
namespace {

using namespace BuildParts;

class Facts final : public QWidget {
public:
    Facts() {
        column = new QVBoxLayout(this);
        column->setContentsMargins(18, 0, 18, 0);
        column->setSpacing(0);
    }

    void Add(QStringView icon, const QString& title, const QString& text) {
        if (column->count() > 0) {
            column->addWidget(Line());
        }
        auto* row = new QHBoxLayout;
        row->setContentsMargins(0, 14, 0, 14);
        row->setSpacing(16);
        row->addWidget(Picture(icon, 24, Color::TextSecondary()), 0, Qt::AlignTop);
        auto* words = new QVBoxLayout;
        words->setSpacing(2);
        words->addWidget(Text(title, Font(16, 600), Color::Text(), true));
        words->addWidget(Text(text, Font(14, 400), Color::TextSoft(), true));
        row->addLayout(words, 1);
        column->addLayout(row);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Color::StrokeSubtle());
        painter.setBrush(Color::FillFaint());
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), Radius::Inset,
                                Radius::Inset);
    }

private:
    QVBoxLayout* column;
};

class GameIcon final : public QWidget {
public:
    explicit GameIcon(const QPixmap& icon_) : icon(icon_) {
        setFixedSize(60, 60);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        PaintWholeIcon(painter, rect(), icon, Radius::Row);
    }

private:
    QPixmap icon;
};

} // namespace

BuildChoiceDialog::BuildChoiceDialog(const BuildPlan& plan, const QPixmap& icon, QWidget* parent)
    : Dialog(parent, Chrome::Content) {
    setWindowTitle(tr("Build %1 for this PC").arg(plan.game));
    SetCardWidth(680);

    auto* column = new QVBoxLayout(this);
    column->setContentsMargins(28, 28, 28, 28);
    column->setSpacing(22);

    auto* heading = new QHBoxLayout;
    heading->setSpacing(16);
    if (!icon.isNull()) {
        heading->addWidget(new GameIcon(icon), 0, Qt::AlignTop);
    }
    auto* words = new QVBoxLayout;
    words->setSpacing(6);
    words->addWidget(Text(windowTitle(), DisplayFont(26), Color::Text(), true));
    words->addWidget(Text(tr("Lichii turns the whole game into a program for this PC. After that, "
                             "Play starts it directly."),
                          Font(15, 400), Color::TextSoft(), true));
    heading->addLayout(words, 1);
    column->addLayout(heading);

    auto* facts = new Facts;
    facts->Add(u"clock", tr("It takes a while, once"),
               tr("How long depends on the game and your PC. You see the time left as soon as "
                  "Lichii has measured it."));
    facts->Add(u"hard-drives", tr("It takes space on your disk"),
               plan.space_needed ? tr("Lichii needs %1 free while it works. You have %2.")
                                       .arg(Size(*plan.space_needed), Size(plan.space_free))
                                 : tr("You have %1 free.").arg(Size(plan.space_free)));
    facts->Add(u"floppy-disk", tr("Your saves stay the same"),
               tr("Settings, mods and cheats too. Both ways of playing share them."));
    facts->Add(u"play", tr("Emulation stays"),
               tr("Play with it while Lichii builds, and go back to it whenever you like."));
    column->addWidget(facts);

    column->addWidget(Text(tr("Made on this PC from your own copy of the game. It can help where "
                              "emulation is slow, but not in every game."),
                           Font(13, 400), Color::TextSecondary(), true));

    auto* buttons = new QHBoxLayout;
    buttons->setSpacing(10);
    buttons->addStretch();
    auto* later = new PillButton(tr("Not now"), {}, PillButton::Kind::Control, 44);
    auto* build = new PillButton(tr("Build for this PC"), {}, PillButton::Kind::Accent, 44);
    buttons->addWidget(later);
    buttons->addWidget(build);
    column->addLayout(buttons);
    connect(later, &QAbstractButton::clicked, this, &QDialog::reject);
    connect(build, &QAbstractButton::clicked, this, &QDialog::accept);
    build->setFocus(Qt::OtherFocusReason);
    for (auto* const child : findChildren<QWidget*>()) {
        child->ensurePolished();
    }
    column->invalidate();
    column->activate();
    // The card's frame would otherwise grow it to the size hint of wrapped labels, which is taller.
    if (!IsBigPictureActive()) {
        setFixedHeight(heightForWidth(width()));
    }
}

} // namespace Spotlight
