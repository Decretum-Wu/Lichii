// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <QFrame>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QStyledItemDelegate>
#include <QTextLayout>
#include <QVBoxLayout>
#include "lichii/multiplayer/friend_game_picker.h"
#include "lichii/multiplayer/friend_games.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace FriendLink {
namespace {
using namespace Spotlight;

constexpr int GroupHeight = 31;
constexpr int LibraryIndex = Qt::UserRole;
constexpr int GroupRow = QListWidgetItem::UserType;
constexpr int Selected = Qt::UserRole + 1;
constexpr int Entry = Qt::UserRole + 2;

QColor Tint(Compatibility status) {
    switch (status) {
    case Compatibility::Works:
        return Color::Success();
    case Compatibility::Possible:
        return Color::Warning();
    default:
        return Color::TextSecondary();
    }
}

QIcon Mark(Compatibility status) {
    return Icon(status == Compatibility::Works      ? u"check-circle"
                : status == Compatibility::Possible ? u"question"
                                                    : u"prohibit",
                Tint(status), 16);
}

QString Limit(const LocalPlay& play, bool compact) {
    if (!play.known || !play.consoles) {
        return {};
    }
    return (compact ? GamePicker::tr("Up to %1") : GamePicker::tr("Up to %1 players"))
        .arg(std::min(play.consoles, FriendPlay::MaxPlayers));
}

QString Detail(const LocalPlay& play) {
    return play.consoles && play.known ? play.instructions : play.reason;
}

void Art(QPainter& painter, const QRect& rect, const QIcon& icon) {
    if (icon.isNull()) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(Color::Fill());
        painter.drawRoundedRect(rect, 9, 9);
        Icon(u"game-controller", Color::TextSecondary, 22)
            .paint(&painter, rect.adjusted(8, 8, -8, -8));
    } else {
        PaintWholeIcon(painter, rect,
                       icon.pixmap(rect.size(), painter.device()->devicePixelRatioF()), 9);
    }
}

QStringList TitleLines(const QString& title, const QFont& font, int width) {
    QTextLayout layout(title, font);
    QTextOption option;
    option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    layout.setTextOption(option);
    layout.beginLayout();
    QStringList lines;
    while (true) {
        auto line = layout.createLine();
        if (!line.isValid()) {
            break;
        }
        line.setLineWidth(width);
        lines.push_back(title.mid(line.textStart(), line.textLength()).trimmed());
    }
    layout.endLayout();
    return lines.isEmpty() ? QStringList{title} : lines;
}

int GameRow(QPainter* painter, QRect rect, const QString& title, const QIcon& icon,
            const FriendPlay::Game& game, bool selected, bool field, bool enabled = true) {
    const auto play = GameMode(game);
    const bool compact = rect.width() < 650;
    const auto font = Font(compact ? 13 : 14, 600);
    const auto small = Font(12);
    const auto badge = Font(12, 600);
    const auto version = QString::fromStdString(game.version);
    const auto limit = Limit(play, compact);
    const auto right = field            ? play.StatusText()
                       : !play.consoles ? GamePicker::tr("Unavailable")
                                        : limit;
    const int right_width = right.isEmpty() ? 0 : QFontMetrics(badge).horizontalAdvance(right) + 24;
    const int reserve = field && enabled ? 28 : 0;
    const int mid = rect.center().y();
    const int tail = rect.right() - 12 - reserve - right_width;
    const int left = rect.left() + 60;
    const int selected_width = selected && !compact ? 88 : 0;
    const int available = std::max(1, tail - left - 12 - selected_width);
    const int space = std::max(1, available - QFontMetrics(small).horizontalAdvance(version) - 8);
    const auto lines =
        field ? QStringList{QFontMetrics(font).elidedText(title, Qt::ElideRight, space)}
              : TitleLines(title, font, space);
    if (!painter) {
        return 52 + 20 * (int(lines.size()) - 1);
    }
    auto& p = *painter;
    Art(p, QRect(rect.left() + 10, mid - 18, 38, 38), icon);
    p.setPen(play.consoles ? Color::Text() : Color::TextSecondary());
    p.setFont(font);
    int y = mid - 3 - 10 * (int(lines.size()) - 1);
    for (const auto& line : lines) {
        p.drawText(left, y, line);
        y += 19;
    }
    const int vx = left + p.fontMetrics().horizontalAdvance(lines.back()) + 8;
    p.setPen(Color::TextSecondary());
    p.setFont(small);
    p.drawText(vx, y - 19, version);
    auto detail = Detail(play);
    if (field && !limit.isEmpty()) {
        const QString suffix = QStringLiteral("  ·  ") + limit;
        detail = p.fontMetrics().elidedText(detail, Qt::ElideRight,
                                            available - p.fontMetrics().horizontalAdvance(suffix)) +
                 suffix;
    }
    p.drawText(left, y, p.fontMetrics().elidedText(detail, Qt::ElideRight, available));
    if (selected_width) {
        p.setPen(Color::AccentLight());
        p.drawText(tail - selected_width, mid + 5, GamePicker::tr("Selected"));
        Icon(u"check", Color::AccentLight, 14).paint(&p, tail - 31, mid - 7, 14, 14);
    }
    if (!right.isEmpty()) {
        const auto mark =
            field ? Mark(play.status)
                  : Icon(play.consoles ? u"users" : u"lock-simple", Color::TextSecondary, 16);
        mark.paint(&p, tail, mid - 7, 16, 16);
        p.setPen(field           ? Tint(play.status)
                 : play.consoles ? Color::Text()
                                 : Color::TextSecondary());
        p.setFont(badge);
        p.drawText(tail + 22, mid + 5, right);
    }
    if (reserve) {
        Icon(u"caret-down", Color::TextSecondary, 16).paint(&p, rect.right() - 26, mid - 7, 16, 16);
    }
    return 0;
}

class GameDelegate final : public QStyledItemDelegate {
public:
    explicit GameDelegate(QListWidget* view) : QStyledItemDelegate(view), rows(view) {}

    QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex& index) const override {
        const int width = rows->viewport()->width();
        if (!index.data(LibraryIndex).isValid()) {
            return {width, GroupHeight};
        }
        const auto entry = index.data(Entry).value<LibraryGame>();
        return {width, GameRow(nullptr, QRect(0, 0, width, 0), entry.title, entry.icon, entry.game,
                               index.data(Selected).toBool(), false)};
    }

    void paint(QPainter* p, const QStyleOptionViewItem& opt,
               const QModelIndex& index) const override {
        p->save();
        p->setClipRect(opt.rect);
        p->setRenderHint(QPainter::Antialiasing);
        if (!index.data(LibraryIndex).isValid()) {
            p->fillRect(opt.rect, Color::DialogSolid());
            const auto title = index.data().toString();
            const auto rect = opt.rect.adjusted(10, 0, -6, 0);
            const int mid = rect.center().y();
            index.data(Qt::DecorationRole).value<QIcon>().paint(p, rect.left(), mid - 7, 16, 16);
            p->setPen(index.data(Qt::ForegroundRole).value<QBrush>().color());
            p->setFont(Font(13, 600));
            p->drawText(rect.left() + 22, mid + 5, title);
            const int x = rect.left() + 32 + p->fontMetrics().horizontalAdvance(title);
            p->setPen(Color::TextSecondary());
            p->setFont(Font(12));
            p->drawText(x, mid + 5, index.data(Qt::AccessibleDescriptionRole).toString());
        } else {
            const auto entry = index.data(Entry).value<LibraryGame>();
            const bool active = opt.state & QStyle::State_Selected;
            if (active ||
                ((opt.state & QStyle::State_MouseOver) && (opt.state & QStyle::State_Enabled))) {
                p->setPen(active ? Color::Accent() : Qt::transparent);
                p->setBrush(active ? Color::AccentSoft() : Color::Fill());
                p->drawRoundedRect(QRectF(opt.rect).adjusted(.5, .5, -.5, -.5), 11, 11);
            }
            GameRow(p, opt.rect, entry.title, entry.icon, entry.game, index.data(Selected).toBool(),
                    false);
        }
        p->restore();
    }

private:
    QListWidget* rows;
};

class GameRows final : public QListWidget {
public:
    void Reveal() {
        if (!currentItem()) {
            return;
        }
        scrollToItem(currentItem());
        const int y = visualItemRect(currentItem()).top();
        if (y < GroupHeight) {
            auto* bar = verticalScrollBar();
            bar->setValue(bar->value() + y - GroupHeight);
        }
    }

protected:
    void scrollContentsBy(int dx, int dy) override {
        QListWidget::scrollContentsBy(dx, dy);
        viewport()->update(0, 0, viewport()->width(), GroupHeight);
    }

    void paintEvent(QPaintEvent* event) override {
        QListWidget::paintEvent(event);
        auto* top = itemAt(1, 0);
        if (!top || verticalScrollBar()->value() == 0) {
            return;
        }
        int group = row(top);
        while (group > 0 && item(group)->type() != GroupRow) {
            --group;
        }
        QStyleOptionViewItem opt;
        initViewItemOption(&opt);
        opt.rect = QRect(0, 0, viewport()->width(), GroupHeight);
        if (auto* next = itemAt(1, GroupHeight - 1);
            next && next->type() == GroupRow && row(next) != group) {
            opt.rect.moveBottom(visualItemRect(next).top() - 1);
        }
        QPainter painter(viewport());
        itemDelegate()->paint(&painter, opt, model()->index(group, 0));
    }
};

QWidget* Hint(const QString& key, const QString& text) {
    auto* box = new QWidget;
    auto* row = new QHBoxLayout(box);
    row->setContentsMargins(0, 0, 0, 0);
    row->addWidget(new KeyCap(key));
    auto* label = new QLabel(text);
    label->setFont(Font(12));
    row->addWidget(label);
    return box;
}
} // namespace

QIcon CompatibilityIcon(const FriendPlay::Game& game) {
    return Mark(GameMode(game).status);
}

GameField::GameField() {
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setFixedHeight(58);
    setFocusPolicy(Qt::StrongFocus);
    setCursor(Qt::PointingHandCursor);
}

void GameField::SetGame(const LibraryGame* selected) {
    game = selected ? selected->game : FriendPlay::Game{};
    setText(selected ? selected->title : GamePicker::tr("Choose a game"));
    setIcon(selected ? selected->icon : QIcon{});
    QString summary = text();
    if (selected) {
        const auto play = GameMode(game);
        summary += QStringLiteral(" · ") + QString::fromStdString(game.version) +
                   QStringLiteral("\n") + play.StatusText() + QStringLiteral(" · ") + Detail(play);
    }
    setAccessibleName(summary);
    setToolTip(summary.toHtmlEscaped());
    update();
}

void GameField::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(hasFocus() ? Color::Accent() : Color::Stroke());
    p.setBrush(isEnabled() && underMouse() ? Color::Control() : Color::Fill());
    p.drawRoundedRect(QRectF(rect()).adjusted(.5, .5, -.5, -.5), 12, 12);
    if (!game.title_id.empty()) {
        GameRow(&p, rect(), text(), icon(), game, false, true, isEnabled());
    } else {
        p.setPen(Color::TextSecondary());
        p.drawText(rect().adjusted(14, 0, -14, 0), Qt::AlignVCenter, text());
    }
}

void GameField::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        click();
        return;
    }
    QAbstractButton::keyPressEvent(event);
}

GamePicker::GamePicker(const std::vector<LibraryGame>& library) : games(library) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);
    auto* tools = new QHBoxLayout;
    auto* title = new QLabel(tr("Choose a game"));
    title->setFont(DisplayFont(20));
    count = new QLabel;
    count->setFont(Font(12));
    tools->addWidget(title);
    tools->addWidget(count);
    tools->addStretch(1);
    search = new QLineEdit;
    search->setPlaceholderText(tr("Search your library"));
    search->setClearButtonEnabled(true);
    search
        ->addAction(Icon(u"magnifying-glass", Color::TextSecondary, 16), QLineEdit::LeadingPosition)
        ->setEnabled(false);
    search->setMinimumWidth(226);
    search->setMaximumWidth(396);
    auto* shortcut = new KeyCap(QStringLiteral("Ctrl F"));
    shortcut->setAttribute(Qt::WA_TransparentForMouseEvents);
    auto* inset = new QHBoxLayout(search);
    inset->setContentsMargins(0, 0, 9, 0);
    inset->addWidget(shortcut, 0, Qt::AlignRight | Qt::AlignVCenter);
    tools->addWidget(search, 4);
    auto* close = new CircleButton(QStringLiteral("x"), 32);
    close->setAccessibleName(tr("Back"));
    tools->addWidget(close);
    layout->addLayout(tools);
    rows = new GameRows;
    rows->setAccessibleName(tr("Games in your library"));
    rows->setStyleSheet(
        QStringLiteral("QListWidget { background: transparent; border: none; padding: 0; } "
                       "QListWidget::item { padding: 0; margin: 0; border: none; }"));
    rows->setItemDelegate(new GameDelegate(rows));
    rows->setMouseTracking(true);
    rows->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    rows->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    rows->setResizeMode(QListView::Adjust);
    rows->setMinimumSize(1, 1);
    rows->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
    layout->addWidget(rows, 1);
    message = new QLabel(tr(
        "No games can host a lobby\nAdd a game with Local Wireless or LAN Play to your library."));
    message->setFont(Font(13));
    message->setWordWrap(true);
    layout->addWidget(message);
    results = new QWidget;
    auto* result_line = new QHBoxLayout(results);
    result_line->setContentsMargins(4, 0, 0, 0);
    result_count = new QLabel;
    result_count->setTextFormat(Qt::PlainText);
    result_count->setFont(Font(12));
    result_count->setMinimumWidth(1);
    auto* clear = new QPushButton(tr("Clear search"));
    clear->setProperty("kind", QStringLiteral("ghost"));
    clear->setAutoDefault(false);
    clear->setStyleSheet(ResolveStyleSheet(QStringLiteral("color: @accentLight@;")));
    result_line->addWidget(result_count);
    result_line->addWidget(clear);
    result_line->addStretch();
    layout->addWidget(results);
    auto* divider = new QFrame;
    divider->setFixedHeight(1);
    divider->setStyleSheet(ResolveStyleSheet(QStringLiteral("background: @divider@;")));
    layout->addWidget(divider);
    auto* hints = new QHBoxLayout;
    hints->setSpacing(18);
    move_hint = Hint(QStringLiteral("↑ ↓"), tr("Move"));
    hints->addWidget(move_hint);
    hints->addWidget(Hint(QStringLiteral("Ctrl F"), tr("Search")));
    hints->addStretch();
    hints->addWidget(Hint(QStringLiteral("Esc"), tr("Back")));
    choose_hint = Hint(tr("Enter"), tr("Choose"));
    hints->addWidget(choose_hint);
    layout->addLayout(hints);
    connect(close, &QAbstractButton::clicked, this, &GamePicker::Back);
    connect(clear, &QPushButton::clicked, this, [this] {
        search->clear();
        search->setFocus();
    });
    connect(search, &QLineEdit::textChanged, this, &GamePicker::Filter);
    connect(search, &QLineEdit::textChanged, shortcut,
            [shortcut](const QString& text) { shortcut->setVisible(text.isEmpty()); });
    connect(rows, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        if (item->flags() & Qt::ItemIsSelectable) {
            Choose();
        }
    });
    connect(rows, &QListWidget::currentRowChanged, this,
            [this] { static_cast<GameRows*>(rows)->Reveal(); });
    auto* find = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_F), this);
    find->setContext(Qt::WidgetWithChildrenShortcut);
    connect(find, &QShortcut::activated, this, [this] {
        search->setFocus();
        search->selectAll();
    });
    search->installEventFilter(this);
    rows->installEventFilter(this);
    rows->viewport()->installEventFilter(this);
}

void GamePicker::Open(int selected) {
    current = selected;
    if (search->text().isEmpty()) {
        Filter();
    } else {
        search->clear();
    }
    if (rows->currentItem()) {
        rows->setFocus();
    } else {
        search->setFocus();
    }
}

void GamePicker::Refresh(int selected) {
    current = selected;
    Filter();
}

void GamePicker::Filter() {
    const auto query = search->text().simplified();
    const QSignalBlocker block(rows);
    rows->clear();
    QListWidgetItem* active{};
    int total = 0;
    for (auto group : {Compatibility::Works, Compatibility::Possible, Compatibility::Unavailable}) {
        QListWidgetItem* header{};
        int matches = 0;
        bool known = true;
        for (int i = 0; i < int(games.size()); ++i) {
            const auto& entry = games[i];
            const QString name =
                entry.title + QStringLiteral(" ") + QString::fromStdString(entry.game.version);
            if (!name.contains(query, Qt::CaseInsensitive)) {
                continue;
            }
            const auto play = GameMode(entry.game);
            if (play.status != group) {
                continue;
            }
            if (!header) {
                header = new QListWidgetItem(Mark(group), play.StatusText(), rows, GroupRow);
                header->setFlags(Qt::NoItemFlags);
                header->setForeground(Tint(group));
            }
            ++matches;
            known &= play.known;
            auto* item = new QListWidgetItem(name, rows);
            item->setData(LibraryIndex, i);
            item->setData(Entry, QVariant::fromValue(entry));
            item->setData(Selected, i == current);
            const auto description =
                tr("%1 · %2 %3").arg(play.StatusText(), Detail(play), Limit(play, false));
            item->setData(Qt::AccessibleDescriptionRole, description);
            item->setToolTip(tr("%1 · %2").arg(name, description).toHtmlEscaped());
            if (!play.consoles) {
                item->setFlags(Qt::NoItemFlags);
            } else if (!active || i == current) {
                active = item;
            }
        }
        if (header) {
            const auto reason =
                group == Compatibility::Works ? tr("Tested with two players")
                : group == Compatibility::Possible
                    ? (known ? tr("Local mode, not yet tested") : tr("Not yet tested"))
                    : tr("No compatible local mode");
            header->setData(Qt::AccessibleDescriptionRole,
                            tr("%1   |   %2").arg(matches).arg(reason));
            total += matches;
        }
    }
    count->setText(total == 1 ? tr("1 game") : tr("%1 games").arg(total));
    results->setVisible(!query.isEmpty());
    const auto summary = total == 0   ? tr("No results")
                         : total == 1 ? tr("1 result")
                                      : tr("%1 results").arg(total);
    result_count->setText(
        tr("%1 for “%2”")
            .arg(summary, result_count->fontMetrics().elidedText(query, Qt::ElideRight, 280)));
    message->setVisible(!active && query.isEmpty());
    move_hint->setVisible(active);
    choose_hint->setVisible(active);
    rows->setCurrentItem(active);
    rows->scrollToTop();
    static_cast<GameRows*>(rows)->Reveal();
}

void GamePicker::Choose() {
    auto* item = rows->currentItem();
    if (item && (item->flags() & Qt::ItemIsSelectable)) {
        emit Chosen(item->data(LibraryIndex).toInt());
    }
}

bool GamePicker::eventFilter(QObject* watched, QEvent* event) {
    if (watched == rows->viewport() && event->type() == QEvent::MouseButtonPress &&
        rows->verticalScrollBar()->value() &&
        static_cast<QMouseEvent*>(event)->position().y() < GroupHeight) {
        return true;
    }
    if (event->type() == QEvent::KeyPress) {
        auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) {
            Choose();
            return true;
        }
        if (watched == search && (key->key() == Qt::Key_Up || key->key() == Qt::Key_Down)) {
            rows->setFocus();
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

} // namespace FriendLink
