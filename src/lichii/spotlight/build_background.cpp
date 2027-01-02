// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/build_background.h"

#include <algorithm>
#include <cmath>
#include <utility>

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

namespace {

using Stage = BuildWork::Stage;

QString Kept(const BuildPart& part, const QString& kept, const QString& progress) {
    return part.kept >= 1.0 ? kept : progress.arg(Percent(part.kept + part.made));
}

QString About(const BuildWork& work) {
    if (work.stage == Stage::Ready) {
        return BuildBackground::tr("Built for this PC");
    }
    if (!work.update && !work.code) {
        return BuildBackground::tr("Building for this PC");
    }
    if (!work.code) {
        return {};
    }
    QString text = Kept(*work.code, BuildBackground::tr("Code kept"), BuildBackground::tr("Code %1"));
    if (work.shaders) {
        text = BuildBackground::tr("%1 · %2")
                   .arg(text, Kept(*work.shaders, BuildBackground::tr("shaders kept"),
                                   BuildBackground::tr("shaders %1")));
    }
    return text;
}

class SmallRing final : public QWidget {
public:
    SmallRing() {
        setFixedSize(16, 16);
    }

    void SetFraction(double next) {
        fraction = next;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        PaintSmallRing(painter, rect(), fraction);
    }

private:
    double fraction = 0;
};

class WorkRow final : public QWidget {
public:
    WorkRow(const QPixmap& icon, const QString& game)
        : about(Text({}, Font(13, 400), Color::TextSoft())), ring(new SmallRing),
          check(Picture(u"check-circle", 16, Color::Success())),
          state(Text({}, Font(13, 600), Color::Text())) {
        auto* row = new QHBoxLayout(this);
        row->setContentsMargins(0, 7, 0, 7);
        row->setSpacing(12);
        row->addWidget(new GameIcon(icon, 34, Radius::Small));
        auto* words = new QVBoxLayout;
        words->setSpacing(1);
        words->addStretch();
        words->addWidget(Text(game, Font(14, 600), Color::Text(), true));
        words->addWidget(about);
        words->addStretch();
        row->addLayout(words, 1);
        row->addWidget(ring);
        row->addWidget(check);
        row->addWidget(state);
    }

    void Set(const BuildWork& work) {
        about->setText(About(work));
        about->setVisible(!about->text().isEmpty());
        ring->setVisible(work.stage == Stage::Working);
        ring->SetFraction(work.fraction);
        check->setVisible(work.stage == Stage::Ready);
        QColor color = Color::TextSecondary();
        switch (work.stage) {
        case Stage::Waiting:
            state->setText(BuildBackground::tr("Waiting"));
            break;
        case Stage::Working:
            color = Color::Text();
            state->setText(work.seconds_left ? TimeLeft(*work.seconds_left)
                                             : Percent(work.fraction));
            break;
        case Stage::Paused:
            state->setText(BuildBackground::tr("Paused"));
            break;
        case Stage::Ready:
            color = Color::Success();
            state->setText(BuildBackground::tr("Ready"));
            break;
        }
        SetTextColor(state, color);
    }

private:
    QLabel* about;
    SmallRing* ring;
    QLabel* check;
    QLabel* state;
};

bool AllPaused(const BuildWorkList& work) {
    return std::ranges::none_of(work.games, [](const BuildWork& game) {
        return game.stage == Stage::Waiting || game.stage == Stage::Working;
    });
}

bool SameGames(const BuildWorkList& a, const BuildWorkList& b) {
    return std::ranges::equal(a.games, b.games, {}, &BuildWork::id, &BuildWork::id);
}

} // namespace

class BuildBackground::List final : public QWidget {
public:
    explicit List(BuildBackground* button_)
        : button(button_), title(Text({}, Font(16, 600), Color::Text(), true)),
          text(Text({}, Font(14, 400), Color::TextSoft(), true)),
          pause(new PillButton({}, {}, PillButton::Kind::Control, 36)) {
        const bool window = IsBigPictureActive();
        setObjectName(QStringLiteral("buildBackgroundList"));
        setWindowTitle(tr("In the background"));
        setFixedWidth(520);
        if (window) {
            title->setFont(DisplayFont(26));
        }
        auto* column = new QVBoxLayout(this);
        const int margin = window ? 0 : 20;
        column->setContentsMargins(margin, margin, margin, margin);
        column->setSpacing(14);
        auto* words = new QVBoxLayout;
        words->setSpacing(3);
        words->addWidget(title);
        words->addWidget(text);
        column->addLayout(words);
        column->addWidget(Line());
        rows = new QVBoxLayout;
        rows->setSpacing(0);
        column->addLayout(rows);
        column->addWidget(Line());
        auto* foot = new QHBoxLayout;
        foot->setSpacing(10);
        foot->addWidget(Text(tr("One game at a time, and slower while you play. If you close "
                                "Lichii, it goes on next time."),
                             Font(13, 400), Color::TextSecondary(), true),
                        1);
        foot->addWidget(pause);
        column->addLayout(foot);
        connect(pause, &QAbstractButton::clicked, button, [this] {
            if (AllPaused(button->work)) {
                emit button->ContinueRequested();
            } else {
                emit button->PauseRequested();
            }
        });
        for (const auto& game : button->work.games) {
            auto* row = new WorkRow(button->icon_of ? button->icon_of(game.id) : QPixmap{},
                                    game.game);
            rows->addWidget(row);
            lines.push_back(row);
        }
        Update();
    }

    void Update() {
        const auto& current = button->work;
        switch (current.cause) {
        case BuildWorkList::Cause::LichiiUpdate:
            title->setText(tr("Lichii builds games differently now"));
            text->setText(tr("So their code is built again. You can play all of them: what isn’t "
                             "ready runs with emulation."));
            break;
        case BuildWorkList::Cause::Shaders:
            title->setText(tr("Shaders are being prepared"));
            text->setText(tr("The game code is all kept. You can play meanwhile, but a game can "
                             "hitch now and then until its shaders are ready."));
            break;
        case BuildWorkList::Cause::Any:
            title->setText(windowTitle());
            text->setText(tr("You can play meanwhile. What isn’t ready runs with emulation."));
            break;
        }
        for (std::size_t i = 0; i < lines.size(); ++i) {
            lines[i]->Set(current.games[i]);
        }
        const bool paused = AllPaused(current);
        pause->setText(paused ? tr("Continue") : tr("Pause"));
        pause->SetIcon(paused ? QStringLiteral("play") : QStringLiteral("pause"));
        FitBelow(this);
    }

private:
    BuildBackground* button;
    QLabel* title;
    QLabel* text;
    PillButton* pause;
    QVBoxLayout* rows;
    std::vector<WorkRow*> lines;
};

BuildBackground::BuildBackground(QWidget* parent) : QAbstractButton(parent) {
    setFont(Font(14, 600));
    setAttribute(Qt::WA_Hover);
    setCursor(Qt::PointingHandCursor);
    setFocusPolicy(Qt::TabFocus);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    connect(this, &QAbstractButton::clicked, this, &BuildBackground::Open);
    hide();
}

void BuildBackground::SetIcons(IconOf next) {
    icon_of = std::move(next);
}

void BuildBackground::SetWork(const BuildWorkList& next) {
    const bool same = SameGames(work, next);
    work = next;
    if (list && (!same || work.games.empty())) {
        list->window()->close();
    } else if (list) {
        list->Update();
    }
    if (!work.games.empty()) {
        const int count = static_cast<int>(work.games.size());
        const bool updates = std::ranges::all_of(work.games, &BuildWork::update);
        fraction = 0;
        for (const auto& game : work.games) {
            fraction += (game.stage == Stage::Ready ? 1.0 : game.fraction) / count;
        }
        if (AllPaused(work)) {
            setText(tr("Paused · %1").arg(Percent(fraction)));
        } else if (count > 1) {
            setText(updates ? tr("Updating %n games", nullptr, count)
                            : tr("Building %n games", nullptr, count));
        } else {
            setText((updates ? tr("Updating · %1") : tr("Building · %1")).arg(Percent(fraction)));
        }
        setAccessibleName(text());
    }
    const bool shown = !work.games.empty();
    const int needed = shown ? FullWidth() : 0;
    if (isHidden() == shown || needed != full_width) {
        full_width = needed;
        setVisible(shown);
        updateGeometry();
        emit Resized();
    }
    setToolTip(ring_only ? text() : QString{});
    update();
}

void BuildBackground::SetButtonHeight(int next_height, int font_px) {
    height = next_height;
    setFont(Font(font_px > 0 ? font_px : 14, 600));
    updateGeometry();
    update();
}

void BuildBackground::SetRingOnly(bool on) {
    if (std::exchange(ring_only, on) != on) {
        setToolTip(ring_only ? text() : QString{});
        updateGeometry();
        update();
    }
}

QSize BuildBackground::sizeHint() const {
    return {ring_only ? height : FullWidth(), height};
}

int BuildBackground::FullWidth() const {
    // As wide as the widest number, so that the bar doesn't move with every percent.
    QString widest = text();
    for (QChar& letter : widest) {
        if (letter.isDigit()) {
            letter = QLatin1Char('0');
        }
    }
    return fontMetrics().horizontalAdvance(widest) + qRound(height * 1.4);
}

void BuildBackground::Open() {
    if (list || work.games.empty()) {
        return;
    }
    list = new List(this);
    OpenBelow(list, this, 8);
}

void BuildBackground::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const qreal radius = Radius::Pill(height);
    painter.setPen(HasKeyboardFocus(this) ? QPen(Color::Accent(), 2) : QPen(Color::StrokeSubtle()));
    painter.setBrush(underMouse() || list ? Color::ControlHover() : Color::Control());
    painter.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), radius, radius);
    const int side = qRound(height * 0.4);
    const int inset = ring_only ? (width() - side) / 2 : qRound(height * 0.4);
    PaintSmallRing(painter, QRectF(inset, (height - side) / 2.0, side, side), fraction);
    if (ring_only) {
        return;
    }
    painter.setPen(Color::Text());
    painter.setFont(font());
    painter.drawText(QRect(inset + side + qRound(height * 0.22), 0, width(), height),
                     Qt::AlignLeft | Qt::AlignVCenter, text());
}

} // namespace Spotlight
