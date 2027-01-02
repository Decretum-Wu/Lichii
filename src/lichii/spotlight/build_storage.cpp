// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/build_storage.h"

#include <algorithm>
#include <utility>

#include <QHBoxLayout>
#include <QPainter>
#include <QPainterPath>
#include <QScrollArea>
#include <QScrollBar>
#include <QVBoxLayout>

#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/build_parts.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {
namespace {

using namespace BuildParts;

constexpr int RowHeight = 60;
constexpr int VisibleRows = 7;

class Rows final : public QWidget {
protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Color::StrokeSubtle());
        painter.setBrush(Color::FillFaint());
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), Radius::Inset,
                                Radius::Inset);
    }
};

class Row final : public QWidget {
public:
    explicit Row(bool asks_) : asks{asks_} {
        setFixedHeight(RowHeight);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        if (asks) {
            QPainter painter(this);
            painter.setRenderHint(QPainter::Antialiasing);
            painter.setPen(Qt::NoPen);
            painter.setBrush(Color::AccentSoft());
            painter.drawRoundedRect(QRectF(rect()).adjusted(4, 4, -4, -4), Radius::Tile,
                                    Radius::Tile);
        }
    }

private:
    bool asks;
};

class RowIcon final : public QWidget {
public:
    explicit RowIcon(const QPixmap& icon_) : icon(icon_) {
        setFixedSize(38, 38);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        if (!icon.isNull()) {
            PaintWholeIcon(painter, rect(), icon, Radius::Small);
            return;
        }
        painter.drawPixmap(9, 9,
                           IconPixmap(u"desktop", 20, Color::TextSecondary(), devicePixelRatioF()));
    }

private:
    QPixmap icon;
};

} // namespace

BuildStorageDialog::BuildStorageDialog(std::vector<StoredBuild> builds_, IconOf icon_of_,
                                       QWidget* parent)
    : Dialog(parent, Chrome::Content), builds(std::move(builds_)), icon_of(std::move(icon_of_)),
      summary(Text({}, Font(15, 400), Color::TextSoft(), true)), column(new QVBoxLayout(this)) {
    setWindowTitle(tr("Built games"));
    SetCardWidth(760);
    std::ranges::sort(builds, std::ranges::greater{}, &StoredBuild::size);

    column->setContentsMargins(28, 28, 28, 28);
    column->setSpacing(22);
    auto* words = new QVBoxLayout;
    words->setSpacing(6);
    words->addWidget(Text(windowTitle(), DisplayFont(26), Color::Text()));
    words->addWidget(summary);
    column->addLayout(words);
    auto* foot = new QHBoxLayout;
    foot->addStretch();
    auto* done = new PillButton(tr("Done"), {}, PillButton::Kind::Accent, 40);
    done->setAccessibleDescription(tr("Closes this window"));
    connect(done, &QAbstractButton::clicked, this, &QDialog::accept);
    foot->addWidget(done);
    column->addLayout(foot);
    Fill();
    done->setFocus(Qt::OtherFocusReason);
}

QWidget* BuildStorageDialog::MakeRow(const StoredBuild& build) {
    const bool asks = asking == build.id;
    auto* row = new Row(asks);
    auto* line = new QHBoxLayout(row);
    line->setContentsMargins(16, 0, 12, 0);
    line->setSpacing(14);
    line->addWidget(new RowIcon(icon_of ? icon_of(build.id) : QPixmap{}));
    auto* words = new QVBoxLayout;
    words->setSpacing(1);
    words->addStretch();
    words->addWidget(Text(asks ? tr("Remove this build and free %1?").arg(Size(build.size))
                               : build.game,
                          Font(14, 600), Color::Text()));
    if (asks) {
        words->addWidget(Text(tr("%1 then starts with emulation. Your save stays.").arg(build.game),
                              Font(12, 400), Color::TextSoft()));
    } else if (!build.complete) {
        words->addWidget(Text(tr("Not finished"), Font(12, 400), Color::TextSoft()));
    }
    words->addStretch();
    line->addLayout(words, 1);

    const auto add = [&](const QString& text, PillButton::Kind kind, const QString& key) {
        auto* button = new PillButton(text, {}, kind, 34);
        button->setObjectName(key + QString::number(build.id));
        button->setAccessibleDescription(build.game);
        line->addWidget(button);
        return button;
    };
    if (asks) {
        auto* keep = add(tr("Keep"), PillButton::Kind::Control, QStringLiteral("keep"));
        connect(keep, &QAbstractButton::clicked, this, [this, id = build.id] {
            asking.reset();
            Fill(QStringLiteral("remove%1").arg(id));
        });
        auto* remove = add(tr("Remove"), PillButton::Kind::Accent, QStringLiteral("confirm"));
        connect(remove, &QAbstractButton::clicked, this, [this, id = build.id] {
            asking.reset();
            std::erase_if(builds, [id](const StoredBuild& stored) { return stored.id == id; });
            emit RemoveRequested(id);
            Fill();
        });
    } else {
        line->addWidget(Text(Size(build.size), Font(14, 600), Color::Text()));
        auto* remove = add(tr("Remove"), PillButton::Kind::Control, QStringLiteral("remove"));
        remove->SetForegroundColor(Color::DestructiveText());
        connect(remove, &QAbstractButton::clicked, this, [this, id = build.id] {
            asking = id;
            Fill(QStringLiteral("keep%1").arg(id));
        });
    }
    return row;
}

void BuildStorageDialog::Fill(const QString& focus) {
    u64 total = 0;
    for (const auto& build : builds) {
        total += build.size;
    }
    summary->setText(builds.empty()
                         ? tr("No game is built on this PC.")
                         : tr("%1 on this PC. Saves, mods and settings are kept somewhere else and "
                              "never removed here.")
                               .arg(Size(total)));

    int scrolled = 0;
    if (list) {
        if (auto* scroll = qobject_cast<QScrollArea*>(list)) {
            scrolled = scroll->verticalScrollBar()->value();
        }
        column->removeWidget(list);
        // A button in it may be the one that was clicked.
        list->hide();
        list->deleteLater();
        list = nullptr;
    }
    if (!builds.empty()) {
        auto* rows = new Rows;
        auto* lines = new QVBoxLayout(rows);
        lines->setContentsMargins(0, 0, 0, 0);
        lines->setSpacing(0);
        for (const auto& build : builds) {
            if (lines->count() > 0) {
                lines->addWidget(Line());
            }
            lines->addWidget(MakeRow(build));
        }
        const int count = static_cast<int>(builds.size());
        auto* scroll = new QScrollArea;
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidgetResizable(true);
        scroll->setFocusPolicy(Qt::NoFocus);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        scroll->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; }"));
        scroll->viewport()->setAutoFillBackground(false);
        scroll->setWidget(rows);
        rows->setAutoFillBackground(false);
        scroll->setFixedHeight(std::min(count, VisibleRows) * (RowHeight + 1) - 1);
        list = scroll;
        column->insertWidget(1, list);
        list->show();
        column->activate();
        scroll->verticalScrollBar()->setValue(scrolled);
    }

    if (!IsBigPictureActive()) {
        for (auto* const child : findChildren<QWidget*>()) {
            child->ensurePolished();
        }
        column->invalidate();
        column->activate();
        setFixedHeight(heightForWidth(width()));
    }
    if (auto* button = focus.isEmpty() ? nullptr : findChild<QWidget*>(focus)) {
        button->setFocus(Qt::TabFocusReason);
    }
}

} // namespace Spotlight
