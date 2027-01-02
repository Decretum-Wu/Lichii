// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <set>
#include <QBuffer>
#include <QCheckBox>
#include <QClipboard>
#include <QDesktopServices>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHeaderView>
#include <QImageReader>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPushButton>
#include <QRegularExpression>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStyledItemDelegate>
#include <QTextBoundaryFinder>
#include <QTextLayout>
#include <QTime>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QUrl>
#include "friend_play/avatar.h"
#include "lichii/multiplayer/friend_game_picker.h"
#include "lichii/multiplayer/friend_games.h"
#include "lichii/multiplayer/friend_lobby.h"
#include "lichii/multiplayer/friend_preferences.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace FriendLink {
namespace {

using namespace Spotlight;

QString Text(const std::string& value) {
    return QString::fromStdString(value);
}

QString HostName(const FriendPlay::Lobby& lobby) {
    return Text(lobby.host_display_name.empty() ? lobby.host : lobby.host_display_name);
}

QLabel* Label(const QString& text = {}) {
    auto* label = new QLabel(text);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    label->setMinimumWidth(1);
    return label;
}

QPushButton* Button(const QString& title, const char* kind = "secondary", QStringView icon = {}) {
    auto* button = new QPushButton(title);
    button->setProperty("kind", QString::fromLatin1(kind));
    button->setAutoDefault(false);
    if (!icon.isEmpty()) {
        button->setIcon(
            Icon(icon, QLatin1StringView(kind) == u"primary" ? Color::OnAccent : Color::Text, 16));
    }
    return button;
}

QPixmap Portrait(const QString& label, const QPixmap& image = {}) {
    QPixmap result(64, 64);
    result.fill(Qt::transparent);
    QPainter painter(&result);
    painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
    if (!image.isNull()) {
        PaintWholeIcon(painter, QRectF(result.rect()), image, 32);
    } else {
        QTextBoundaryFinder finder(QTextBoundaryFinder::Grapheme, label);
        const auto letter = label.left(finder.toNextBoundary()).toUpper();
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor::fromHsv(qChecksum(label.toUtf8()) % 360, 70, 238));
        painter.drawEllipse(result.rect());
        painter.setPen(QColor(0x211d29));
        painter.setFont(Font(32, 700));
        painter.drawText(result.rect(), Qt::AlignCenter, letter);
    }
    return result;
}

class ListingDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    void paint(QPainter* p, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override {
        p->save();
        p->setClipRect(option.rect);
        const auto rect = option.rect.adjusted(8, 0, -6, 0);
        if (option.state & QStyle::State_Selected) {
            p->fillRect(option.rect, Color::AccentSoft());
        }
        index.data(Qt::DecorationRole)
            .value<QIcon>()
            .paint(p, rect.left(), rect.center().y() - 18, 36, 36);
        const int left = rect.left() + 46;
        const int width = rect.width() - 46;
        p->setFont(Font(14, 600));
        p->setPen(Color::Text());
        p->drawText(left, rect.center().y() - 4,
                    p->fontMetrics().elidedText(index.data().toString(), Qt::ElideRight, width));
        p->setFont(Font(12));
        p->setPen(Color::TextSecondary());
        index.data(Qt::UserRole + 2).value<QIcon>().paint(p, left, rect.center().y() + 4, 14, 14);
        p->drawText(left + 19, rect.center().y() + 16,
                    p->fontMetrics().elidedText(index.data(Qt::UserRole + 1).toString(),
                                                Qt::ElideRight, width - 19));
        p->restore();
    }
};

class ChatDelegate final : public QStyledItemDelegate {
public:
    explicit ChatDelegate(QListWidget* list) : QStyledItemDelegate(list), history(list) {}
    QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex& index) const override {
        const int w = std::max(1, history->viewport()->width() - 48);
        return {w + 48, MessageBody(index, w) + 36};
    }
    void paint(QPainter* p, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override {
        p->save();
        p->setClipRect(option.rect);
        const auto header = option.rect.adjusted(40, 6, -8, 0);
        index.data(Qt::DecorationRole)
            .value<QIcon>()
            .paint(p, option.rect.left() + 6, header.top(), 26, 26);
        const auto time = index.data(Qt::UserRole + 2).toString();
        p->setFont(Font(11));
        const int stamp = p->fontMetrics().horizontalAdvance(time);
        p->setFont(Font(13, 600));
        p->setPen(Color::Text());
        const auto name = p->fontMetrics().elidedText(index.data(Qt::UserRole + 1).toString(),
                                                      Qt::ElideMiddle, header.width() - stamp - 8);
        p->drawText(header.left(), header.top() + 13, name);
        const int x = header.left() + p->fontMetrics().horizontalAdvance(name) + 8;
        p->setFont(Font(11));
        p->setPen(Color::TextSecondary());
        p->drawText(x, header.top() + 13, time);
        p->setFont(Font(13));
        p->setPen(Color::Text());
        MessageBody(index, header.width(), p, header.topLeft() + QPoint(0, 20));
        p->restore();
    }

private:
    static int MessageBody(const QModelIndex& index, int width, QPainter* painter = nullptr,
                           QPoint origin = {}) {
        QTextLayout layout(index.data().toString(), Font(13));
        QTextOption option;
        option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        layout.setTextOption(option);
        layout.beginLayout();
        qreal y = 0;
        for (auto line = layout.createLine(); line.isValid(); line = layout.createLine()) {
            line.setLineWidth(std::max(width, 1));
            line.setPosition({0, y});
            y += line.height();
        }
        layout.endLayout();
        if (painter)
            layout.draw(painter, origin);
        return qCeil(y);
    }
    QListWidget* history;
};

QTreeWidget* Table(const QStringList& columns, int height) {
    auto* table = new QTreeWidget;
    table->setHeaderLabels(columns);
    table->setRootIsDecorated(false);
    table->setUniformRowHeights(true);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    table->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    table->header()->setStretchLastSection(false);
    table->header()->setSectionResizeMode(QHeaderView::Fixed);
    table->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    table->header()->setMinimumSectionSize(32);
    table->setFont(Font(13, 500));
    table->header()->setFont(Font(12, 500));
    table->setIconSize({26, 26});
    table->setStyleSheet(ResolveStyleSheet(
        QStringLiteral("QTreeView { background: @panelDeep@; border-radius: 14px; border: 1px "
                       "solid @stroke@; padding: 6px; }"
                       "QTreeView::item { height: %1px; padding: 0 5px; border: none; }"
                       "QTreeView::item:selected { background: @accent41@; color: @text@; }"
                       "QTreeView::item:hover:!selected { background: @fill@; }"
                       "QHeaderView::section { padding: 6px 5px; background: @panelDeep@;"
                       " color: @textSecondary@; border: none; }")
            .arg(height)));
    return table;
}

QString Mode(const FriendPlay::Game& game) {
    const auto play = GameMode(game);
    if (!play.consoles) {
        return play.reason;
    }
    return play.StatusText() + QStringLiteral("  ·  ") +
           (play.known ? play.instructions : play.reason);
}

} // namespace

LobbyDialog::LobbyDialog(QWidget* parent) : Spotlight::Dialog(parent) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    const auto area = screen()->availableGeometry().size();
    const bool compact = area.width() < 900;
    stack = new QStackedWidget;
    const bool low = area.height() < 570;
    stack->setMinimumHeight(1);
    setFixedHeight(std::min(710, area.height() + 56));
    if (low) {
        root->setSpacing(3);
        stack->setStyleSheet(QStringLiteral(
            "QLineEdit, QSpinBox { min-height: 24px; max-height: 24px; padding-top: 0; "
            "padding-bottom: 0; font-size: 12px; border-radius: 8px; }"
            "QPushButton { min-height: 28px; max-height: 28px; border-radius: 14px; }"));
    }
    picture_timer = new QTimer(this);
    picture_timer->setSingleShot(true);
    connect(picture_timer, &QTimer::timeout, this, &LobbyDialog::UpdatePictures);
    copy_timer = new QTimer(this);
    copy_timer->setSingleShot(true);
    connect(copy_timer, &QTimer::timeout, this, [this] { ShowMessage({}); });
    root->addWidget(stack, 1);
    status = Label();
    status->hide();
    root->addWidget(status);
    auto page = [this, low](QWidget*& widget) {
        widget = new QWidget;
        stack->addWidget(widget);
        auto* layout = new QVBoxLayout(widget);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(low ? 5 : 14);
        return layout;
    };
    auto* welcome = page(login);
    welcome->addStretch();
    auto* heading = Label(tr("Connect Discord to play"));
    heading->setFont(Spotlight::DisplayFont(26));
    heading->setAlignment(Qt::AlignCenter);
    welcome->addWidget(heading);
    auto* explain = Label(tr("Players see your public name and Discord picture.\nYou can edit your "
                             "name and choose how to connect before joining."));
    explain->setAlignment(Qt::AlignCenter);
    welcome->addWidget(explain);
    connect_button = Button(tr("Connect Discord"), "primary", u"link");
    welcome->addWidget(connect_button, 0, Qt::AlignCenter);
    cancel_login = Button(tr("Cancel"));
    welcome->addWidget(cancel_login, 0, Qt::AlignCenter);
    auto* policies = new QHBoxLayout;
    auto add_policy = [this, policies](const QString& name, const QUrl& url) {
        auto* link = Button(name, "ghost", u"arrow-square-out");
        link->setToolTip(url.toString());
        connect(link, &QPushButton::clicked, this, [this, url] {
            if (!QDesktopServices::openUrl(url)) {
                ShowMessage(tr("Open this page in your browser: %1").arg(url.toString()));
            }
        });
        policies->addWidget(link);
    };
    policies->addStretch();
    add_policy(tr("Privacy notice"), QUrl(QStringLiteral("https://play.zortos.me/privacy")));
    add_policy(tr("Terms of use"), QUrl(QStringLiteral("https://play.zortos.me/terms")));
    policies->addStretch();
    welcome->addLayout(policies);
    welcome->addStretch();
    connect(connect_button, &QPushButton::clicked, this, &LobbyDialog::ConnectRequested);
    connect(cancel_login, &QPushButton::clicked, this, &LobbyDialog::SignOutRequested);

    auto* list = page(browser);
    auto* tools = new QHBoxLayout;
    search = new QLineEdit;
    search->setPlaceholderText(tr("Search games, lobbies or hosts"));
    search->setClearButtonEnabled(true);
    search->addAction(Spotlight::Icon(u"magnifying-glass"), QLineEdit::LeadingPosition)
        ->setEnabled(false);
    refresh = Button(tr("Refresh"), "secondary", u"arrow-clockwise");
    create = Button(tr("Create lobby"), "secondary", u"plus");
    tools->addWidget(search, 1);
    tools->addWidget(refresh);
    tools->addWidget(create);
    list->addLayout(tools);
    rooms = Table({compact ? tr("Lobby") : tr("Lobby and game"),
                   tr("Host"),
                   tr("Players"),
                   tr("Access"),
                   tr("Connection"),
                   {}},
                  low ? 48 : 60);
    rooms->setItemDelegateForColumn(0, new ListingDelegate(rooms));
    rooms->setColumnWidth(1, compact ? 104 : 146);
    rooms->setColumnWidth(2, compact ? 60 : 74);
    rooms->setColumnWidth(3, compact ? 86 : 122);
    rooms->setColumnWidth(4, compact ? 95 : 122);
    rooms->setColumnWidth(5, 84);
    rooms->viewport()->installEventFilter(this);
    connect(rooms->verticalScrollBar(), &QScrollBar::valueChanged, this,
            [this] { picture_timer->start(60); });
    list->addWidget(rooms, 1);
    empty = Label();
    empty->setAlignment(Qt::AlignCenter);
    list->addWidget(empty, 1);
    details = Label();
    auto* actions = new QHBoxLayout;
    profile_icon = Label();
    profile_icon->setFixedSize(26, 26);
    profile = Label();
    profile->setWordWrap(false);
    profile->setMaximumWidth(compact ? 78 : 150);
    auto* sign_out = Button(tr("Disconnect Discord"), "ghost");
    actions->addWidget(profile_icon);
    actions->addWidget(profile);
    actions->addWidget(sign_out);
    actions->addStretch();
    details->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    details->setFont(Font(12));
    actions->addWidget(details, 2);
    list->addLayout(actions);
    connect(sign_out, &QPushButton::clicked, this, &LobbyDialog::SignOutRequested);
    connect(create, &QPushButton::clicked, this, &LobbyDialog::Create);
    connect(refresh, &QPushButton::clicked, this, &LobbyDialog::RefreshRequested);
    connect(search, &QLineEdit::textChanged, this, &LobbyDialog::Filter);
    connect(rooms, &QTreeWidget::currentItemChanged, this, &LobbyDialog::UpdateSelection);
    connect(rooms, &QTreeWidget::itemActivated, this, &LobbyDialog::Review);

    auto* edit = page(form);
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setStyleSheet(QStringLiteral(
        "QScrollArea, QScrollArea > QWidget > QWidget { background: transparent; border: none; }"));
    auto* body = new QWidget;
    auto* controls = new QVBoxLayout(body);
    controls->setContentsMargins(0, 0, 0, 0);
    controls->setSpacing(10);
    body->setStyleSheet(
        ResolveStyleSheet(QStringLiteral("QSpinBox:disabled { color: @textSoft@; }")));
    scroll->setWidget(body);
    edit->addWidget(scroll, 1);
    auto* fields = new QGridLayout;
    fields->setHorizontalSpacing(low ? 8 : 18);
    fields->setVerticalSpacing(low ? 3 : 12);
    fields->setColumnStretch(1, 1);
    fields->setColumnStretch(3, 1);
    controls->addLayout(fields);
    auto field = [fields](int row, int column, int span, const QString& title, QWidget* control) {
        auto* label = Label(title);
        label->setBuddy(control);
        label->setWordWrap(false);
        label->setFont(Font(12, 500));
        fields->addWidget(label, row, 2 * column);
        fields->addWidget(control, row, 2 * column + 1, 1, 2 * span - 1);
    };
    game_field = new GameField;
    if (low) {
        game_field->setFixedHeight(52);
    }
    field(0, 0, 2, tr("Game"), game_field);
    game_info = Label();
    fields->addWidget(game_info, 1, 0, 1, 4);
    game_info->setFont(Font(12));
    room_name = new QLineEdit;
    room_name->setPlaceholderText(tr("4–20 characters"));
    room_name->setMaxLength(20);
    field(3, 0, 1, tr("Lobby name"), room_name);
    capacity = new QSpinBox;
    capacity->setRange(2, FriendPlay::MaxPlayers);
    capacity->setValue(FriendPlay::MaxPlayers);
    field(3, 1, 1, tr("Players"), capacity);
    nickname = new QLineEdit;
    nickname->setClearButtonEnabled(true);
    auto* initial = nickname->addAction(QIcon{}, QLineEdit::LeadingPosition);
    connect(initial, &QAction::triggered, nickname, [this] { nickname->setFocus(); });
    connect(nickname, &QLineEdit::textChanged, initial, [initial](const QString& name) {
        initial->setVisible(!name.trimmed().isEmpty());
        initial->setIcon(Portrait(name.trimmed()));
    });
    field(5, 0, 1, tr("Public name"), nickname);
    password = new QLineEdit;
    password->setEchoMode(QLineEdit::Password);
    password->setMaxLength(64);
    field(5, 1, 1, tr("Password"), password);
    description = new QLineEdit;
    description->setMaxLength(256);
    field(7, 0, 2, tr("Description"), description);
    direct = new QCheckBox(tr("Allow direct connections (P2P)"));
    direct->setProperty("toggle", true);
    privacy = Label();
    controls->addStretch();
    edit->setSpacing(low ? 3 : 12);
    edit->addWidget(direct);
    auto* notice = new QHBoxLayout;
    auto* warning = Label();
    warning->setPixmap(Icon(u"warning-circle", Color::Warning, 16).pixmap(16, 16));
    notice->addWidget(warning);
    notice->addWidget(privacy, 1);
    privacy->setFont(Font(low ? 12 : 13));
    edit->addLayout(notice);
    auto* form_actions = new QHBoxLayout;
    back = Button(tr("Back"));
    submit = Button(tr("Create lobby"), "primary");
    form_actions->addWidget(back);
    form_actions->addStretch();
    form_actions->addWidget(submit);
    edit->addLayout(form_actions);
    connect(direct, &QCheckBox::toggled, this, &LobbyDialog::UpdatePrivacy);
    connect(direct, &QCheckBox::clicked, this, [this](bool enabled) {
        allow_direct = enabled;
        emit DirectChanged(enabled);
    });
    connect(submit, &QPushButton::clicked, this, &LobbyDialog::SubmitForm);
    connect(back, &QPushButton::clicked, this, [this] {
        if (submitting) {
            emit LeaveRequested();
        } else {
            Browse();
        }
    });

    auto* inside = page(room);
    mode = Label();
    inside->addWidget(mode);
    auto* center = new QHBoxLayout;
    center->setSpacing(14);
    auto* roster = new QVBoxLayout;
    auto* roster_heading = new QHBoxLayout;
    auto* players = Label(tr("Players"));
    players->setFont(DisplayFont(18));
    player_count = Label();
    player_count->setWordWrap(false);
    player_count->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    roster_heading->addWidget(players);
    roster_heading->addWidget(player_count);
    roster_heading->addStretch();
    auto* ping = Label(tr("Ping to host"));
    ping->setWordWrap(false);
    ping->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    ping->setFont(Font(12));
    roster_heading->addWidget(ping);
    roster->addLayout(roster_heading);
    members = Table({tr("Player"), tr("Route"), tr("Ping"), {}}, low ? 36 : 43);
    members->setColumnWidth(1, compact ? 60 : 78);
    members->setColumnWidth(2, 68);
    members->setColumnWidth(3, 34);
    members->headerItem()->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
    members->setIconSize({30, 30});
    members->setTextElideMode(Qt::ElideMiddle);
    members->setSelectionMode(QAbstractItemView::NoSelection);
    roster->addWidget(members, 1);
    center->addLayout(roster, 11);
    auto* chat = new QVBoxLayout;
    auto* chat_heading = Label(tr("Lobby chat"));
    chat_heading->setFont(DisplayFont(18));
    chat->addWidget(chat_heading);
    history = new QListWidget;
    history->setItemDelegate(new ChatDelegate(history));
    history->setResizeMode(QListView::Adjust);
    history->setSelectionMode(QAbstractItemView::NoSelection);
    history->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    history->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    history->setStyleSheet(
        ResolveStyleSheet(QStringLiteral("QListWidget { background: @panelDeep@; border: 1px solid "
                                         "@stroke@; border-radius: 14px; padding: 7px; }")));
    chat->addWidget(history, 1);
    auto* send_row = new QHBoxLayout;
    message = new QLineEdit;
    message->setMaxLength(256);
    message->setPlaceholderText(compact ? tr("Message") : tr("Message the lobby"));
    auto* send = Button(tr("Send"));
    send_row->addWidget(message, 1);
    send_row->addWidget(send);
    chat->addLayout(send_row);
    center->addLayout(chat, 8);
    inside->addLayout(center, 1);
    auto* bottom = new QHBoxLayout;
    bottom->setSpacing(8);
    auto* leave = Button(tr("Leave lobby"), "destructive", u"sign-out");
    copy_invite = Button(tr("Copy invite"), "secondary", u"copy");
    invite = Button(tr("Invite on Discord"), "secondary", u"paper-plane-tilt");
    start = Button(tr("Start game"), "primary", u"play-fill");
    if (compact) {
        for (auto* button : {leave, copy_invite, invite, start}) {
            button->setIcon({});
            button->setStyleSheet(QStringLiteral("padding: 0 10px; font-size: 12px;"));
        }
    }
    bottom->addWidget(leave);
    bottom->addStretch();
    bottom->addWidget(copy_invite);
    bottom->addWidget(invite);
    bottom->addWidget(start);
    inside->addLayout(bottom);
    connect(send, &QPushButton::clicked, this, [this] {
        const auto text = message->text().trimmed();
        if (!text.isEmpty()) {
            emit SendMessage(text);
            message->clear();
        }
    });
    connect(message, &QLineEdit::returnPressed, send, &QPushButton::click);
    connect(leave, &QPushButton::clicked, this, &LobbyDialog::LeaveRoom);
    connect(start, &QPushButton::clicked, this, &LobbyDialog::StartRequested);
    connect(copy_invite, &QPushButton::clicked, this, [this] {
        const auto& lobby = membership.lobby;
        auto game = Text(lobby.game_name);
        if (game.endsWith(Text(lobby.game.title_id).right(8), Qt::CaseInsensitive)) {
            game = tr("Untitled game");
        }
        auto text = tr("Join me for %1 (version %2) in the lobby \"%3\".\n"
                       "In Lichii, open Multiplayer → Fake Online P2P Lobbies.")
                        .arg(game, Text(lobby.game.version), Text(lobby.name));
        static const QRegularExpression private_data{
            QStringLiteral(R"((?:\d{1,3}\.){3}\d{1,3}|::|(?:[\da-fA-F]{1,4}:){7}|[\da-fA-F]{16})")};
        if (text.contains(private_data)) {
            ShowMessage(tr("Invite not copied. The game or lobby details look like an IP address "
                           "or ID."));
            return;
        }
        if (lobby.has_password) {
            text += tr("\nTo join, ask me for the password.");
        }
        QGuiApplication::clipboard()->setText(text);
        ShowMessage(tr("Invite copied. Paste it in any chat."));
        copy_timer->start(2000);
    });
    connect(invite, &QPushButton::clicked, this, [this] {
        ShowMessage(
            tr("This only works for friends you can message on Discord.\n"
               "Right-click your friend in a direct message and choose Apps → Invite to Game."));
    });
    picker = new GamePicker(games);
    stack->addWidget(picker);
    connect(game_field, &QAbstractButton::clicked, this, [this] {
        Page(picker, tr("Choose a game"), {}, {});
        picker->Open(selected_game);
    });
    connect(picker, &GamePicker::Back, this, &LobbyDialog::ReturnToForm);
    connect(picker, &GamePicker::Chosen, this, [this](int index) {
        selected_game = index;
        ReturnToForm();
    });
    SetCardWidth(std::min(852, area.width() - 16));
    SignIn(false);
}

void LobbyDialog::Page(QWidget* widget, const QString& title, const QString& subtitle,
                       QStringView icon) {
    if (stack->currentWidget() != widget) {
        picture_timer->stop();
        pictures.clear();
        if (IsBrowsing()) {
            for (int i = 0; i < rooms->topLevelItemCount(); ++i) {
                auto* row = rooms->topLevelItem(i);
                row->setIcon(1, Portrait(row->text(1)));
            }
        }
    }
    stack->setCurrentWidget(widget);
    SetTitleVisible(widget != picker);
    SetCloseVisible(widget != picker);
    setWindowTitle(title);
    SetIcon(icon, Spotlight::Color::Accent());
    SetSubtitle(subtitle);
    ShowMessage({});
}

void LobbyDialog::SetPlayer(const QString& name, bool unicode_names, bool enabled) {
    display_names = unicode_names;
    nickname->setMaxLength(display_names ? 128 : 20);
    nickname->setPlaceholderText(display_names ? tr("1–32 characters") : tr("4–20 characters"));
    nickname->setText(name);
    profile->setText(
        profile->fontMetrics().elidedText(name, Qt::ElideRight, profile->maximumWidth()));
    profile->setToolTip(name);
    profile_icon->setPixmap(
        Portrait(name).scaled(26, 26, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    allow_direct = enabled;
    direct->setChecked(enabled);
}

void LobbyDialog::SignIn(bool waiting, const QString& text) {
    Page(login, tr("Fake Online P2P"), tr("Game lobbies"), u"users");
    rooms->clear();
    listings.clear();
    list_error.clear();
    target.reset();
    ClearRoom();
    profile->clear();
    profile_icon->clear();
    display_names = false;
    nickname->clear();
    search->clear();
    password->clear();
    cancel_login->setVisible(waiting && text.isEmpty());
    connect_button->setEnabled(!waiting);
    connect_button->setText(waiting ? tr("Waiting for Discord…") : tr("Connect Discord"));
    ShowMessage(text);
}

void LobbyDialog::SetLibrary(std::vector<LibraryGame> library) {
    const QString path = selected_game < 0 ? QString{} : games[selected_game].path;
    games = std::move(library);
    selected_game = -1;
    for (int i = 0; i < int(games.size()); ++i) {
        const auto play = GameMode(games[i].game);
        if (!play.consoles) {
            continue;
        }
        if (games[i].path == path) {
            selected_game = i;
            break;
        }
        if (selected_game == -1 ||
            (play.status == Compatibility::Works &&
             GameMode(games[selected_game].game).status != Compatibility::Works)) {
            selected_game = i;
        }
    }
    if (stack->currentWidget() == picker) {
        picker->Refresh(selected_game);
    }
    if (!listings.empty()) {
        List(listings);
    }
    UpdateMode();
}

const LibraryGame* LobbyDialog::Match(const FriendPlay::Game& game) const {
    const auto item = std::ranges::find(games, game, &LibraryGame::game);
    return item == games.end() ? nullptr : &*item;
}

bool LobbyDialog::IsBrowsing() const {
    return stack->currentWidget() == browser;
}

void LobbyDialog::SetRefreshing(bool refreshing) {
    refresh->setEnabled(!refreshing);
    create->setEnabled(!refreshing);
    if (refreshing && listings.empty()) {
        empty->setText(tr("Looking for lobbies…"));
    }
    UpdateSelection();
}

void LobbyDialog::Browse() {
    password->clear();
    target.reset();
    ClearRoom();
    Page(browser, tr("Game lobbies"), tr("Fake Online P2P"), u"globe");
    Filter();
    emit RefreshRequested();
}

void LobbyDialog::List(const std::vector<FriendPlay::Lobby>& lobbies, const QString& error) {
    list_error = error;
    const auto previous =
        rooms->currentItem() ? rooms->currentItem()->data(0, Qt::UserRole).toString() : QString{};
    const int scroll = rooms->verticalScrollBar()->value();
    listings = lobbies;
    const QSignalBlocker block{rooms};
    rooms->clear();
    for (const auto& item : listings) {
        auto* row =
            new QTreeWidgetItem(rooms, {Text(item.name), HostName(item),
                                        tr("%1 / %2").arg(item.count).arg(item.capacity),
                                        item.has_password ? tr("Password") : tr("Open"),
                                        item.relay_only ? tr("Relay only") : tr("P2P or relay")});
        const auto id = Text(item.lobby_id);
        const auto game = tr("%1 · %2").arg(Text(item.game_name), Text(item.game.version));
        row->setData(0, Qt::UserRole, id);
        row->setData(0, Qt::UserRole + 1, game);
        row->setData(0, Qt::UserRole + 2, CompatibilityIcon(item.game));
        const auto local = std::ranges::find_if(
            games, [&](const auto& entry) { return entry.game.title_id == item.game.title_id; });
        row->setIcon(0, local != games.end() && !local->icon.isNull() ? local->icon
                                                                      : Icon(u"game-controller"));
        row->setToolTip(
            0, tr("%1 · %2 · %3").arg(Text(item.name), game, Mode(item.game)).toHtmlEscaped());
        row->setToolTip(1, HostName(item).toHtmlEscaped());
        row->setIcon(1, Portrait(HostName(item)));
        if (screen()->availableGeometry().width() >= 900) {
            row->setIcon(3, Icon(item.has_password ? u"lock-simple" : u"globe",
                                 item.has_password ? Color::Warning : Color::Success, 16));
        }
        if (item.relay_only) {
            row->setForeground(4, Color::Info());
        }
        auto* cell = new QWidget;
        auto* layout = new QHBoxLayout(cell);
        layout->setContentsMargins(2, 0, 2, 0);
        const auto reason = Unavailable(item);
        if (reason.isEmpty()) {
            auto* action = Button(tr("Join…"));
            action->setAccessibleName(tr("Review lobby %1").arg(Text(item.name)));
            action->setFixedSize(72, 32);
            action->setStyleSheet(ResolveStyleSheet(
                QStringLiteral("QPushButton { padding: 0; min-height: 30px; border-radius: 16px; }"
                               "QPushButton:checked, QPushButton:hover { background: @accent@; "
                               "color: @onAccent@; }")));
            action->setCheckable(true);
            layout->addWidget(action);
            connect(action, &QPushButton::clicked, this, [this, id] {
                for (int i = 0; i < rooms->topLevelItemCount(); ++i) {
                    auto* current = rooms->topLevelItem(i);
                    if (current->data(0, Qt::UserRole) == id) {
                        rooms->setCurrentItem(current);
                        Review(current);
                        return;
                    }
                }
            });
        } else {
            auto* unavailable = Label(item.count >= item.capacity ? tr("Full")
                                      : local == games.end()      ? tr("Missing")
                                      : !Match(item.game)         ? tr("Version")
                                                                  : tr("Blocked"));
            unavailable->setFont(Font(12, 600));
            unavailable->setAlignment(Qt::AlignCenter);
            unavailable->setToolTip(reason);
            layout->addWidget(unavailable);
        }
        rooms->setItemWidget(row, 5, cell);
        if (id == previous)
            rooms->setCurrentItem(row);
    }
    Filter();
    rooms->verticalScrollBar()->setValue(scroll);
}

void LobbyDialog::Filter() {
    const auto pattern = search->text().trimmed();
    QTreeWidgetItem* first{};
    for (int i = 0; i < rooms->topLevelItemCount(); ++i) {
        const auto& lobby = listings[i];
        auto* row = rooms->topLevelItem(i);
        const QString fields = Text(lobby.game_name + " " + lobby.name + " ") + HostName(lobby);
        row->setHidden(!fields.contains(pattern, Qt::CaseInsensitive));
        if (!row->isHidden() && !first) {
            first = row;
        }
    }
    if (!rooms->currentItem() || rooms->currentItem()->isHidden()) {
        rooms->setCurrentItem(first);
    }
    rooms->setVisible(first != nullptr);
    empty->setVisible(!first);
    if (!list_error.isEmpty()) {
        empty->setText(list_error);
    } else {
        empty->setText(listings.empty()
                           ? tr("No lobbies yet. Create one for a game in your library.")
                           : tr("No matching lobbies. Try another search."));
    }
    UpdateSelection();
}

void LobbyDialog::Review(QTreeWidgetItem* row) {
    const int index = rooms->indexOfTopLevelItem(row);
    if (index >= 0 && IsBrowsing() && create->isEnabled() && !row->isHidden() &&
        Unavailable(listings[index]).isEmpty()) {
        Join(listings[index]);
    }
}

void LobbyDialog::UpdateSelection() {
    if (!IsBrowsing())
        return;
    for (int i = 0; i < rooms->topLevelItemCount(); ++i) {
        auto* row = rooms->topLevelItem(i);
        if (auto* cell = rooms->itemWidget(row, 5)) {
            if (auto* action = cell->findChild<QPushButton*>()) {
                action->setEnabled(create->isEnabled());
                action->setChecked(row == rooms->currentItem());
            }
        }
    }
    const int index = rooms->indexOfTopLevelItem(rooms->currentItem());
    const auto reason = index >= 0 ? Unavailable(listings[index]) : QString{};
    details->setText(!reason.isEmpty() ? reason
                     : index >= 0      ? Mode(listings[index].game)
                                       : tr("Ping to the host appears after you join."));
    SetSubtitle(listings.size() == 1 ? tr("Fake Online P2P  ·  1 lobby")
                                     : tr("Fake Online P2P  ·  %1 lobbies").arg(listings.size()));
    picture_timer->start(0);
}

QString LobbyDialog::Unavailable(const FriendPlay::Lobby& lobby) const {
    if (lobby.count >= lobby.capacity) {
        return tr("This lobby is full.");
    } else if (lobby.protocol != "LFP2") {
        return tr("This lobby needs a different version of Lichii.");
    } else if (!GameMode(lobby.game).consoles) {
        return Mode(lobby.game);
    } else if (!Match(lobby.game)) {
        const auto owned = std::ranges::find_if(
            games, [&](const auto& local) { return local.game.title_id == lobby.game.title_id; });
        return owned != games.end() ? tr("You have %1. This lobby uses %2.")
                                          .arg(Text(owned->game.version), Text(lobby.game.version))
                                    : tr("Add this game to your library to join.");
    }
    return {};
}

void LobbyDialog::reject() {
    if (stack->currentWidget() == picker) {
        ReturnToForm();
        return;
    }
    Dialog::reject();
}

void LobbyDialog::ReturnToForm() {
    Page(form, tr("Create lobby"), tr("Public lobby  ·  Everyone needs the same game version."),
         u"plus");
    UpdateMode();
    game_field->setFocus();
}

void LobbyDialog::Create() {
    target.reset();
    ReturnToForm();
    room_name->setReadOnly(false);
    room_name->clear();
    description->setReadOnly(false);
    description->clear();
    description->setPlaceholderText(tr("Optional • No links or contact details"));
    capacity->setEnabled(true);
    password->setEnabled(true);
    password->clear();
    password->setPlaceholderText(tr("Blank for open access"));
    direct->setEnabled(true);
    direct->setChecked(allow_direct);
    submit->setText(tr("Create lobby"));
    SetBusy(false);
    UpdatePrivacy();
    game_field->setFocus();
}

void LobbyDialog::Join(const FriendPlay::Lobby& lobby) {
    Create();
    target = lobby;
    Page(form, tr("Join lobby"),
         tr("Hosted by %1  ·  %2 of %3 players")
             .arg(HostName(lobby), QString::number(lobby.count), QString::number(lobby.capacity)),
         u"users");
    game_field->setEnabled(false);
    room_name->setText(Text(lobby.name));
    room_name->setReadOnly(true);
    description->setText(Text(lobby.description));
    description->setPlaceholderText(tr("No description"));
    description->setReadOnly(true);
    description->setCursorPosition(0);
    capacity->setMaximum(FriendPlay::MaxPlayers);
    capacity->setValue(lobby.capacity);
    capacity->setEnabled(false);
    password->setEnabled(lobby.has_password);
    password->setPlaceholderText(lobby.has_password ? tr("Required") : tr("Not needed"));
    direct->setEnabled(!lobby.relay_only);
    direct->setChecked(!lobby.relay_only && allow_direct);
    submit->setText(tr("Join lobby"));
    UpdateMode();
    UpdatePrivacy();
    nickname->setFocus();
}

const LibraryGame* LobbyDialog::FormGame() const {
    if (target) {
        return Match(target->game);
    }
    return selected_game < 0 ? nullptr : &games[selected_game];
}

void LobbyDialog::UpdateMode() {
    const auto* game = FormGame();
    const int consoles = game ? GameMode(game->game).consoles : 0;
    const auto reason = target ? Unavailable(*target) : QString{};
    game_field->SetGame(game);
    submit->setEnabled(consoles > 0 && !submitting && reason.isEmpty());
    game_info->setVisible((!target && consoles) || !reason.isEmpty() || !game);
    if (!reason.isEmpty()) {
        game_info->setText(
            tr("%1 · %2  ·  %3").arg(Text(target->game_name), Text(target->game.version), reason));
    } else if (!game) {
        game_info->setText(games.empty() ? tr("Add a game to your library first.")
                                         : tr("No games can host a lobby"));
    } else if (!target && consoles) {
        game_info->setText(tr("Players in this lobby can join friends-only worlds."));
        const bool at_limit = capacity->value() == capacity->maximum();
        capacity->setMaximum(std::min(FriendPlay::MaxPlayers, consoles));
        if (at_limit)
            capacity->setValue(capacity->maximum());
    }
}

void LobbyDialog::UpdatePrivacy() {
    if (target && target->relay_only) {
        privacy->setText(tr("The host requires a relay. Your IP stays hidden from other players."));
    } else if (!direct->isChecked()) {
        privacy->setText(tr("Relay only. Other players won’t see your IP address."));
    } else {
        privacy->setText(
            target ? tr("Only the host can see your IP address. Turn this off to use a relay.")
                   : tr("Every direct guest can see your IP address, including strangers. Turn "
                        "this off to use a relay."));
    }
}

void LobbyDialog::ShowMessage(const QString& text) {
    copy_timer->stop();
    status->setText(text);
    status->setVisible(!text.isEmpty());
}

void LobbyDialog::SetBusy(bool busy) {
    submitting = busy;
    back->setText(busy ? tr("Cancel") : tr("Back"));
    game_field->setEnabled(!busy && !target);
    capacity->setEnabled(!busy && !target);
    direct->setEnabled(!busy && (!target || !target->relay_only));
    room_name->setReadOnly(busy || target.has_value());
    description->setReadOnly(busy || target.has_value());
    nickname->setEnabled(!busy);
    password->setEnabled(!busy && (!target || target->has_password));
    UpdateMode();
}

void LobbyDialog::SubmitForm() {
    static const QRegularExpression valid{QStringLiteral("^[a-zA-Z0-9._ -]{4,20}$")};
    const auto name = room_name->text().trimmed();
    const auto nick = nickname->text().trimmed().normalized(QString::NormalizationForm_C);
    if (!target && description->text().trimmed().toUtf8().size() > 256) {
        ShowMessage(tr("Shorten the description to 256 bytes or less."));
        return;
    }
    if (!target && !valid.match(name).hasMatch()) {
        ShowMessage(tr("Lobby names need 4–20 letters (A–Z), digits, spaces, dots, hyphens or "
                       "underscores."));
        return;
    }
    if (display_names ? !ValidDisplayName(nick) : !valid.match(nick).hasMatch()) {
        ShowMessage(
            display_names
                ? tr("Use 1–32 characters without links, mentions or special formatting.")
                : tr("Use 4–20 letters (A–Z), digits, spaces, dots, hyphens or underscores."));
        return;
    }
    if (password->text().toUtf8().size() > 64 ||
        (target && target->has_password && password->text().isEmpty())) {
        ShowMessage(tr("Enter a password of up to 64 bytes."));
        return;
    }
    const auto* selected = FormGame();
    if (!selected || !submit->isEnabled()) {
        return;
    }
    const auto& game = *selected;
    nickname->setText(nick);
    const auto alias = display_names ? RoomNickname(nick) : nick;
    const FriendPlay::Player player{alias.toStdString(), game.game, password->text().toStdString(),
                                    direct->isEnabled() && direct->isChecked(),
                                    display_names ? nick.toStdString() : std::string{}};
    const FriendPlay::Room listing{name.toStdString(), description->text().trimmed().toStdString(),
                                   game.title.toStdString(), capacity->value()};
    password->clear();
    emit Submit(game, player, listing, target ? target->lobby_id : std::string{});
}

void LobbyDialog::LeaveRoom() {
    const auto self =
        std::ranges::find(membership.members, membership.member_id, &FriendPlay::Member::member_id);
    const auto id = membership.member_id;
    if (self != membership.members.end() && self->host && membership.members.size() > 1 &&
        QMessageBox::question(isVisible() ? this : parentWidget(), tr("Close lobby?"),
                              tr("Leaving closes the lobby for everyone. Games will keep running."),
                              QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::No) != QMessageBox::Yes) {
        return;
    }
    if (id == membership.member_id)
        emit LeaveRequested();
}

void LobbyDialog::ClearRoom() {
    membership = {};
    member_labels.clear();
    members->clear();
    history->clear();
    message->clear();
    emit PresenceChanged({}, {}, {}, 0);
}

void LobbyDialog::UpdateRoom(const FriendPlay::Membership& snapshot) {
    const auto& lobby = snapshot.lobby;
    const bool entering = stack->currentWidget() != room;
    membership = snapshot;
    std::set<std::string> ids;
    std::erase_if(membership.members,
                  [&](const auto& member) { return !ids.insert(member.member_id).second; });
    std::ranges::stable_partition(membership.members, &FriendPlay::Member::host);
    member_labels = MemberLabels(membership.members);
    if (entering) {
        Page(room, Text(lobby.name),
             tr("%1 · %2 · %3")
                 .arg(Text(lobby.game_name), Text(lobby.game.version),
                      lobby.has_password ? tr("Password") : tr("Open")),
             u"users");
        const auto* local = Match(lobby.game);
        if (local && !local->icon.isNull()) {
            SetArtwork(local->icon);
        }
        mode->setText(Mode(lobby.game));
        SetPlaying(false);
    }
    const int scroll = members->verticalScrollBar()->value();
    const bool host = std::ranges::any_of(membership.members, [&](const auto& m) {
        return m.host && m.member_id == snapshot.member_id;
    });
    player_count->setText(tr("%1 / %2").arg(membership.members.size()).arg(lobby.capacity));
    for (int i = 0; i < member_labels.size(); ++i) {
        const auto& member = membership.members[i];
        const bool self = member.member_id == snapshot.member_id;
        const auto& name = member_labels.at(i);
        auto* row = members->topLevelItem(i);
        if (!row || row->data(0, Qt::UserRole).toString() != Text(member.member_id)) {
            if (row)
                delete members->takeTopLevelItem(i);
            row = new QTreeWidgetItem;
            members->insertTopLevelItem(i, row);
            row->setData(0, Qt::UserRole, Text(member.member_id));
            if (!self) {
                auto* menu = new QToolButton;
                menu->setIcon(Icon(u"dots-three", Color::Text, 24));
                menu->setIconSize(QSize(24, 24));
                menu->setStyleSheet(QStringLiteral("padding: 0;"));
                menu->setCursor(Qt::PointingHandCursor);
                members->setItemWidget(row, 3, menu);
                connect(
                    menu, &QToolButton::clicked, this, [this, menu, id = member.member_id, host] {
                        const auto player = std::ranges::find(membership.members, id,
                                                              &FriendPlay::Member::member_id);
                        if (player == membership.members.end())
                            return;
                        const auto label = member_labels.at(player - membership.members.begin());
                        QMenu actions(this);
                        if (host) {
                            actions.addAction(tr("Kick"), this, [this, id, label] {
                                ConfirmRemoval(id, label, false);
                            });
                            actions.addAction(tr("Ban"), this, [this, id, label] {
                                ConfirmRemoval(id, label, true);
                            });
                            actions.addSeparator();
                        }
                        actions.addAction(tr("Report"), this,
                                          [this, id, label] { ReportPlayer(id, label); });
                        actions.exec(menu->mapToGlobal(menu->rect().bottomLeft()));
                    });
            }
        }
        const auto route = member.host                                 ? tr("Host")
                           : member.route == FriendPlay::Route::None   ? tr("Joining")
                           : member.route == FriendPlay::Route::Direct ? tr("P2P")
                                                                       : tr("Relay");
        if (auto* menu = members->itemWidget(row, 3)) {
            menu->setAccessibleName(tr("Actions for %1").arg(name));
            menu->setToolTip(menu->accessibleName().toHtmlEscaped());
        }
        row->setText(0, self ? tr("%1 (you)").arg(name) : name);
        row->setToolTip(0, row->text(0).toHtmlEscaped());
        row->setText(1, route);
        row->setText(2, !member.host && member.ping_ms ? tr("%1 ms").arg(*member.ping_ms)
                                                       : QStringLiteral("—"));
        row->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
        row->setForeground(1, member.host                                 ? Color::AccentLight()
                              : member.route == FriendPlay::Route::Direct ? Color::Success()
                                                                          : Color::Info());
    }
    while (members->topLevelItemCount() > member_labels.size()) {
        delete members->takeTopLevelItem(members->topLevelItemCount() - 1);
    }
    invite->setVisible(host);
    copy_invite->setVisible(host);
    members->verticalScrollBar()->setValue(scroll);
    UpdatePictures();
}

bool LobbyDialog::eventFilter(QObject* object, QEvent* event) {
    if (object == rooms->viewport() &&
        (event->type() == QEvent::Show || event->type() == QEvent::Resize)) {
        picture_timer->start(0);
    }
    return Dialog::eventFilter(object, event);
}

void LobbyDialog::SetAvatar(const std::string& lobby, const std::string& member,
                            const std::vector<std::uint8_t>& png) {
    auto it = pictures.find({lobby, member});
    if (it == pictures.end() || it->age.isValid())
        return;
    it->age.start();
    if (png.size() >= 24 && png.size() <= FriendPlay::MaxAvatarBytes) {
        QBuffer buffer;
        buffer.setData(
            QByteArray::fromRawData(reinterpret_cast<const char*>(png.data()), png.size()));
        buffer.open(QIODevice::ReadOnly);
        QImageReader reader(&buffer, "png");
        reader.setAutoDetectImageFormat(false);
        if (reader.size() == QSize(64, 64)) {
            const auto image = reader.read();
            if (image.size() == QSize(64, 64))
                it->image = Portrait({}, QPixmap::fromImage(image));
        }
    }
    UpdatePictures();
}

void LobbyDialog::UpdatePictures() {
    constexpr int lifetime = 300000;
    int next = lifetime;
    std::set<PictureKey> keep;
    auto portrait = [&](const FriendPlay::Lobby& lobby, const std::string& id, const QString& name,
                        bool visible) {
        if (lobby.host_member_id.empty() || id.empty())
            return QIcon(Portrait(name));
        const PictureKey key{lobby.lobby_id, id};
        keep.insert(key);
        auto it = pictures.find(key);
        if (it != pictures.end() && it->age.isValid()) {
            const auto remaining = lifetime - it->age.elapsed();
            if (remaining > 0) {
                next = std::min(next, static_cast<int>(remaining));
                return QIcon(it->image.isNull() ? Portrait(name) : it->image);
            }
            pictures.erase(it);
            it = pictures.end();
        }
        if (visible && it == pictures.end()) {
            pictures.insert(key, Picture{});
            emit AvatarRequested(key.first, key.second);
        }
        return QIcon(Portrait(name));
    };
    if (IsBrowsing()) {
        for (int i = 0; i < rooms->topLevelItemCount(); ++i) {
            auto* row = rooms->topLevelItem(i);
            const auto& lobby = listings[i];
            const bool visible = rooms->isVisible() && !row->isHidden() &&
                                 rooms->viewport()->rect().intersects(rooms->visualItemRect(row));
            auto face = portrait(lobby, lobby.host_member_id, HostName(lobby), visible);
            face.addPixmap(face.pixmap(64, 64), QIcon::Selected);
            row->setIcon(1, face);
        }
    } else if (stack->currentWidget() == room) {
        QMap<QString, QIcon> faces;
        for (int i = 0; i < members->topLevelItemCount(); ++i) {
            const auto& member = membership.members[i];
            const auto icon =
                portrait(membership.lobby, member.member_id, member_labels.at(i), true);
            members->topLevelItem(i)->setIcon(0, icon);
            faces.insert(Text(member.member_id), icon);
        }
        for (int i = 0; i < history->count(); ++i) {
            auto* line = history->item(i);
            const auto face = faces.value(line->data(Qt::UserRole).toString());
            line->setIcon(face.isNull() ? QIcon(Portrait(line->data(Qt::UserRole + 1).toString()))
                                        : face);
        }
        const auto& lobby = membership.lobby;
        const auto* local = Match(lobby.game);
        emit PresenceChanged(Text(lobby.name), Text(lobby.game_name),
                             local && !local->icon.isNull() ? local->icon
                                                            : Icon(u"game-controller"),
                             lobby.capacity);
    }
    pictures.removeIf([&](const auto& it) { return !keep.contains(it.key()); });
    if (!pictures.isEmpty())
        picture_timer->start(next);
}

void LobbyDialog::ReportPlayer(const std::string& id, const QString& name) {
    const QStringList reasons{tr("Abuse"), tr("Spam"), tr("Cheating"), tr("Other")};
    bool accepted{};
    const auto reason =
        QInputDialog::getItem(this, tr("Report player"), tr("Reason for reporting %1").arg(name),
                              reasons, 0, false, &accepted);
    if (accepted && reasons.contains(reason)) {
        static constexpr const char* codes[]{"abuse", "spam", "cheating", "other"};
        emit Report(id, codes[reasons.indexOf(reason)]);
    }
}

void LobbyDialog::ConfirmRemoval(const std::string& id, const QString& name, bool block) {
    if (QMessageBox::question(this, block ? tr("Ban player") : tr("Kick player"),
                              (block ? tr("Ban %1 until this lobby closes?")
                                     : tr("Remove %1 from this lobby? They can join again."))
                                  .arg(name),
                              QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::No) == QMessageBox::Yes) {
        emit Moderate(id, block);
    }
}

void LobbyDialog::SetPlaying(bool playing) {
    start->setText(playing ? tr("Return to game") : tr("Start game"));
}

void LobbyDialog::Chat(const std::string& from, const QString& text) {
    const auto sender = std::ranges::find(membership.members, from, &FriendPlay::Member::nickname);
    const bool known = sender != membership.members.end();
    const auto* row =
        known ? members->topLevelItem(static_cast<int>(sender - membership.members.begin()))
              : nullptr;
    const auto name = row ? row->text(0) : tr("Former player");
    const bool at_end =
        history->verticalScrollBar()->value() == history->verticalScrollBar()->maximum();
    auto* line = new QListWidgetItem(row ? row->icon(0) : QIcon(Portrait(name)), text, history);
    line->setData(Qt::UserRole, known ? Text(sender->member_id) : QString{});
    line->setData(Qt::UserRole + 1, name);
    line->setData(Qt::UserRole + 2, QTime::currentTime().toString(QStringLiteral("HH:mm")));
    line->setData(Qt::AccessibleTextRole, tr("%1: %2").arg(name, text));
    line->setToolTip(name.toHtmlEscaped());
    if (history->count() > 200)
        delete history->takeItem(0);
    if (at_end)
        history->scrollToBottom();
}

} // namespace FriendLink
