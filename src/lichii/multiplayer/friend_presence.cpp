// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <QAbstractButton>
#include <QFrame>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QScreen>
#include <QStatusBar>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QVariantAnimation>
#include "lichii/multiplayer/friend_lobby.h"
#include "lichii/spotlight/reduced_motion.h"
#include "lichii/spotlight/theme.h"

namespace FriendLink {
namespace {
using namespace Spotlight;

class QuickPanel final : public QFrame {
    static constexpr int CornerRadius = 18;

public:
    QuickPanel(QWidget* anchor, QAbstractItemModel* model)
        : QFrame(anchor, Qt::Popup | Qt::FramelessWindowHint) {
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_NoMouseReplay);
        setStyleSheet(QStringLiteral("QLabel { padding: 0; }"));
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(16, 14, 16, 14);
        layout->setSpacing(10);
        auto* header = new QHBoxLayout;
        header->setSpacing(12);
        art = new QLabel;
        art->setFixedSize(38, 38);
        header->addWidget(art);
        auto* titles = new QVBoxLayout;
        titles->setSpacing(2);
        name = new QLabel;
        game = new QLabel;
        for (auto* line : {name, game}) {
            line->setTextFormat(Qt::PlainText);
            line->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
            titles->addWidget(line);
        }
        name->setStyleSheet(ResolveStyleSheet(QStringLiteral("color: @text@;")));
        game->setStyleSheet(ResolveStyleSheet(QStringLiteral("color: @textSecondary@;")));
        name->setFont(DisplayFont(19));
        game->setFont(Font(13));
        header->addLayout(titles, 1);
        count = new QLabel;
        count->setStyleSheet(ResolveStyleSheet(QStringLiteral(
            "background: @fill@; color: @text@; padding: 5px 9px; border-radius: 12px;")));
        header->addWidget(count, 0, Qt::AlignVCenter);
        layout->addLayout(header);
        players = new QTreeView;
        players->setModel(model);
        players->setTextElideMode(Qt::ElideMiddle);
        players->setRootIsDecorated(false);
        players->setUniformRowHeights(true);
        players->setEditTriggers(QAbstractItemView::NoEditTriggers);
        players->setSelectionMode(QAbstractItemView::NoSelection);
        players->setIconSize({26, 26});
        players->setMinimumSize(0, 0);
        players->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
        players->setFont(Font(13, 500));
        players->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        players->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
        auto* columns = players->header();
        columns->setFixedHeight(26);
        columns->setStretchLastSection(false);
        columns->setSectionResizeMode(QHeaderView::Fixed);
        columns->setSectionResizeMode(0, QHeaderView::Stretch);
        columns->resizeSection(1, 70);
        columns->resizeSection(2, 64);
        players->hideColumn(3);
        players->setStyleSheet(ResolveStyleSheet(
            QStringLiteral("QTreeView { background: transparent; border: none; padding: 0; }"
                           "QTreeView::item { height: 36px; padding: 0 2px; border: none; }"
                           "QHeaderView::section { background: transparent; color: "
                           "@textSecondary@; min-height: 20px; padding: 0 2px; border: none; }")));
        layout->addWidget(players, 1);
        auto* footer = new QHBoxLayout;
        leave =
            new QPushButton(Icon(u"sign-out", Color::Destructive, 16), LobbyDialog::tr("Leave"));
        open = new QPushButton(Icon(u"users", Color::OnAccent, 16), LobbyDialog::tr("Open lobby"));
        leave->setProperty("kind", QStringLiteral("destructive"));
        open->setProperty("kind", QStringLiteral("primary"));
        for (auto* action : {leave, open}) {
            action->setStyleSheet(QStringLiteral(
                "min-height: 32px; max-height: 32px; border-radius: 17px; padding: 0 14px;"));
        }
        footer->addWidget(leave);
        footer->addStretch();
        footer->addWidget(open);
        layout->addLayout(footer);
        connect(leave, &QPushButton::clicked, this, &QWidget::hide);
        connect(open, &QPushButton::clicked, this, &QWidget::hide);
    }

    void Refresh(const QString& lobby, const QString& title, const QIcon& cover, int capacity) {
        if (!players->model()->rowCount()) {
            hide();
            return;
        }
        art->setPixmap(cover.pixmap(art->size(), devicePixelRatioF()));
        count->setText(QStringLiteral("%1 / %2").arg(players->model()->rowCount()).arg(capacity));
        name->setToolTip(lobby);
        game->setToolTip(title);
        if (isVisible()) {
            Position();
        }
    }

    void Position() {
        auto* button = parentWidget();
        const auto bounds = button->screen()->availableGeometry().adjusted(8, 8, -8, -8);
        auto* bar = button->window()->findChild<QStatusBar*>();
        QWidget* edge = bar && bar->isAncestorOf(button) ? static_cast<QWidget*>(bar) : button;
        const int bottom = std::min(bounds.bottom() + 1, edge->mapToGlobal(QPoint(0, 0)).y() - 8);
        const int desired = 164 + 36 * players->model()->rowCount();
        resize(
            std::min(384, bounds.width()),
            std::min(
                desired,
                std::max(200, bottom - std::max(bounds.top(),
                                                button->window()->mapToGlobal(QPoint(0, 8)).y()))));
        const int x = button->mapToGlobal(QPoint(button->width(), 0)).x() - width();
        move(std::clamp(x, bounds.left(), std::max(bounds.left(), bounds.right() + 1 - width())),
             std::max(bounds.top(), bottom - height()));
        layout()->activate();
        for (auto* line : {name, game}) {
            line->setText(
                line->fontMetrics().elidedText(line->toolTip(), Qt::ElideRight, line->width()));
        }
    }

    QPushButton* leave;
    QPushButton* open;

protected:
    void showEvent(QShowEvent* event) override {
        RoundPopupCorners(this, CornerRadius);
        QFrame::showEvent(event);
    }
    void keyPressEvent(QKeyEvent* event) override {
        if (event->key() == Qt::Key_Escape) {
            hide();
            return;
        }
        QFrame::keyPressEvent(event);
    }
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setBrush(Color::MenuSurface());
        painter.setPen(Color::Stroke());
        painter.drawRoundedRect(QRectF(rect()).adjusted(.5, .5, -.5, -.5), CornerRadius,
                                CornerRadius);
        painter.setPen(Color::Divider());
        for (const int y : {players->y() - 3, players->geometry().bottom() + 4}) {
            painter.drawLine(1, y, width() - 2, y);
        }
    }

private:
    QLabel* art;
    QLabel* name;
    QLabel* game;
    QLabel* count;
    QTreeView* players;
};

class PresenceButton final : public QAbstractButton {
public:
    PresenceButton(bool in_game, QAbstractItemModel* model, QWidget* parent)
        : QAbstractButton(parent), panel(new QuickPanel(this, model)), roster(model),
          diameter(in_game ? 22 : 26), step(in_game ? 15 : 18) {
        setFixedHeight(in_game ? 26 : 34);
        setMinimumWidth(52);
        setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
        setFont(Font(in_game ? 12 : 13, 600));
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        fade.setDuration(160);
        fade.setStartValue(0.4);
        fade.setEndValue(1.);
        connect(&fade, &QVariantAnimation::valueChanged, this, qOverload<>(&QWidget::update));
        panel->installEventFilter(this);
        connect(this, &QAbstractButton::clicked, this, [this] {
            if (panel->isVisible()) {
                panel->hide();
            } else {
                panel->ensurePolished();
                panel->Position();
                panel->show();
                panel->Position();
                panel->open->setFocus();
            }
        });
    }
    QSize sizeHint() const override {
        return {9 + diameter + step * std::clamp(roster->rowCount() - 1, 0, 4) +
                    fontMetrics().horizontalAdvance(text()) + 30,
                height()};
    }
    void RosterChanged() {
        QMap<QString, QString> next;
        for (int i = 0; i < roster->rowCount(); ++i) {
            const auto row = roster->index(i, 0);
            next.insert(row.data(Qt::UserRole).toString(), row.data().toString());
        }
        if (next.keys() != previous.keys() && isVisible() && !previous.empty() && !next.empty()) {
            static const bool reduced = PrefersReducedMotion();
            if (!reduced) {
                fade.start();
            }
            auto* bar = window()->findChild<QStatusBar*>();
            if (bar && bar->isAncestorOf(this) && bar->currentMessage().isEmpty()) {
                const bool joined = next.size() > previous.size();
                const auto& changed = joined ? next : previous;
                const auto& other = joined ? previous : next;
                for (auto it = changed.cbegin(); it != changed.cend(); ++it) {
                    if (!other.contains(it.key())) {
                        bar->showMessage(
                            (joined ? LobbyDialog::tr("%1 joined") : LobbyDialog::tr("%1 left"))
                                .arg(it.value()),
                            2000);
                        break;
                    }
                }
            }
        }
        previous = std::move(next);
    }
    QuickPanel* panel;

protected:
    bool eventFilter(QObject* object, QEvent* event) override {
        if (object == panel && (event->type() == QEvent::Hide || event->type() == QEvent::Show)) {
            update();
        }
        return QAbstractButton::eventFilter(object, event);
    }
    void hideEvent(QHideEvent*) override {
        panel->hide();
    }
    void keyPressEvent(QKeyEvent* event) override {
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            click();
            return;
        }
        QAbstractButton::keyPressEvent(event);
    }
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
        const bool expanded = panel->isVisible();
        painter.setBrush(underMouse() ? Color::WithAlpha(Color::Accent(), 58)
                                      : Color::AccentSoft());
        painter.setPen(hasFocus() || expanded ? QPen(Color::Accent()) : Qt::NoPen);
        painter.drawRoundedRect(QRectF(rect()).adjusted(.5, .5, -.5, -.5), height() / 2.,
                                height() / 2.);
        const int n = roster->rowCount();
        const bool compact = width() < sizeHint().width();
        const int circles =
            width() < 32 + diameter + step * std::min(4, n - 1) ? 1 : std::min(n, 5);
        const int top = (height() - diameter) / 2;
        if (fade.state() == QAbstractAnimation::Running)
            painter.setOpacity(fade.currentValue().toReal());
        for (int i = 0; i < circles; ++i) {
            QRect tile(top + 1 + step * i, top, diameter, diameter);
            painter.setPen(QPen(Color::Panel(), 1));
            painter.setBrush(Color::Pick(0x564757, 0xe3d3e3));
            painter.drawEllipse(tile);
            if (i == 4) {
                painter.save();
                painter.setPen(Color::Text());
                painter.setFont(Font(11, 600));
                painter.drawText(tile, Qt::AlignCenter, QStringLiteral("+%1").arg(n - 4));
                painter.restore();
            } else {
                roster->index(i, 0)
                    .data(Qt::DecorationRole)
                    .value<QIcon>()
                    .paint(&painter, tile.adjusted(1, 1, -1, -1));
            }
        }
        painter.setPen(Color::Text());
        painter.setOpacity(1.);
        const int left = top + diameter + step * (circles - 1) + 7;
        painter.drawText(QRect(left, 0, width() - left, height()), Qt::AlignVCenter,
                         compact ? QString::number(n) : text());
        if (!compact) {
            Icon(expanded ? u"caret-down" : u"caret-up", Color::AccentLight, 12)
                .paint(&painter, width() - 21, height() / 2 - 6, 12, 12);
        }
    }

private:
    QVariantAnimation fade;
    QMap<QString, QString> previous;
    QAbstractItemModel* roster;
    int diameter;
    int step;
};
} // namespace

QWidget* LobbyDialog::CreatePresence(bool in_game) {
    auto* footer = in_game ? nullptr : new QWidget;
    auto* button = new PresenceButton(in_game, members->model(), footer);
    if (footer) {
        auto* layout = new QHBoxLayout(footer);
        layout->setContentsMargins(40, 10, 40, 20);
        layout->addStretch();
        layout->addWidget(button);
    }
    QWidget* container = footer ? footer : button;
    container->hide();
    connect(button->panel->leave, &QPushButton::clicked, this, &LobbyDialog::LeaveRoom);
    connect(button->panel->open, &QPushButton::clicked, this, &LobbyDialog::OpenRequested);
    connect(this, &LobbyDialog::PresenceChanged, button,
            [this, button, container](const QString& lobby, const QString& game, const QIcon& art,
                                      int player_limit) {
                const auto n = members->topLevelItemCount();
                button->RosterChanged();
                button->setText(tr("%1 in lobby").arg(n));
                button->setAccessibleName(tr("%1 in lobby. Show players").arg(n));
                button->setToolTip(button->accessibleName());
                button->updateGeometry();
                button->update();
                container->setVisible(n > 0);
                button->panel->Refresh(lobby, game, art, player_limit);
            });
    return container;
}

} // namespace FriendLink
