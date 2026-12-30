// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <QCheckBox>
#include <QComboBox>
#include <QGridLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScreen>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTreeWidget>
#include "lichii/multiplayer/friend_games.h"
#include "lichii/multiplayer/friend_lobby.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace FriendLink {
namespace {

using namespace Spotlight;

QString Text(const std::string& value) {
    return QString::fromStdString(value);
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

QTreeWidget* Table(const QStringList& columns) {
    auto* table = new QTreeWidget;
    table->setHeaderLabels(columns);
    table->setRootIsDecorated(false);
    table->setUniformRowHeights(true);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    table->header()->setStretchLastSection(false);
    table->header()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    table->header()->setMinimumSectionSize(78);
    table->setIconSize({28, 28});
    table->setStyleSheet(ResolveStyleSheet(
        QStringLiteral("QTreeView { background: @panelDeep@; border-radius: 14px; padding: 6px; }"
                       "QTreeView::item { height: 42px; padding: 0 8px; border: none; }"
                       "QTreeView::item:selected { background: @accent41@; color: @text@; }"
                       "QTreeView::item:hover:!selected { background: @fill@; }"
                       "QHeaderView::section { padding: 6px 8px; background: @panelDeep@;"
                       " color: @textSecondary@; border: none; }")));
    return table;
}

QString Mode(const FriendPlay::Game& game) {
    const auto play = GameMode(game);
    if (!play.consoles) {
        return play.instructions;
    }
    return (play.tested ? LobbyDialog::tr("Tested  ·  %1") : LobbyDialog::tr("Untested  ·  %1"))
        .arg(play.instructions);
}

} // namespace

LobbyDialog::LobbyDialog(QWidget* parent) : Spotlight::Dialog(parent) {
    auto* root = new QVBoxLayout(this);
    stack = new QStackedWidget;
    root->addWidget(stack, 1);
    status = Label();
    status->hide();
    root->addWidget(status);
    auto page = [this](QWidget*& widget) {
        widget = new QWidget;
        stack->addWidget(widget);
        auto* layout = new QVBoxLayout(widget);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(14);
        return layout;
    };
    auto* welcome = page(login);
    welcome->addStretch();
    auto* heading = Label(tr("Play together over the internet"));
    heading->setFont(Spotlight::DisplayFont(26));
    heading->setAlignment(Qt::AlignCenter);
    welcome->addWidget(heading);
    auto* explain = Label(tr("Connect Discord to browse or create game lobbies.\nYou’ll choose "
                             "whether to share your IP before you join."));
    explain->setAlignment(Qt::AlignCenter);
    welcome->addWidget(explain);
    connect_button = Button(tr("Connect Discord"), "primary", u"link");
    welcome->addWidget(connect_button, 0, Qt::AlignCenter);
    cancel_login = Button(tr("Cancel"));
    welcome->addWidget(cancel_login, 0, Qt::AlignCenter);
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
    rooms = Table({tr("Game"), tr("Lobby"), tr("Players"), tr("Access"), tr("Connection")});
    rooms->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    list->addWidget(rooms, 1);
    empty = Label();
    empty->setAlignment(Qt::AlignCenter);
    list->addWidget(empty, 1);
    details = Label();
    list->addWidget(details);
    auto* actions = new QHBoxLayout;
    auto* sign_out = Button(tr("Disconnect Discord"), "ghost");
    join = Button(tr("Review lobby"), "primary");
    actions->addWidget(sign_out);
    actions->addStretch();
    actions->addWidget(join);
    list->addLayout(actions);
    connect(sign_out, &QPushButton::clicked, this, &LobbyDialog::SignOutRequested);
    connect(create, &QPushButton::clicked, this, &LobbyDialog::Create);
    connect(refresh, &QPushButton::clicked, this, &LobbyDialog::RefreshRequested);
    connect(search, &QLineEdit::textChanged, this, &LobbyDialog::Filter);
    connect(rooms, &QTreeWidget::currentItemChanged, this, &LobbyDialog::UpdateSelection);
    connect(rooms, &QTreeWidget::itemActivated, join, &QPushButton::click);
    connect(join, &QPushButton::clicked, this, [this] {
        const int index = rooms->indexOfTopLevelItem(rooms->currentItem());
        if (index >= 0) {
            Join(listings[index]);
        }
    });

    auto* edit = page(form);
    auto* fields = new QGridLayout;
    fields->setHorizontalSpacing(18);
    fields->setVerticalSpacing(8);
    fields->setColumnStretch(0, 1);
    fields->setColumnStretch(1, 1);
    edit->addLayout(fields);
    auto field = [fields](int row, int column, int span, const QString& title, QWidget* control) {
        auto* label = Label(title);
        label->setBuddy(control);
        fields->addWidget(label, row, column, 1, span);
        fields->addWidget(control, row + 1, column, 1, span);
    };
    game_picker = new Spotlight::ElidingComboBox;
    game_picker->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    game_picker->setMinimumContentsLength(12);
    game_picker->setIconSize({26, 26});
    field(0, 0, 2, tr("Game"), game_picker);
    game_info = Label();
    fields->addWidget(game_info, 2, 0, 1, 2);
    room_name = new QLineEdit;
    room_name->setPlaceholderText(tr("4–20 characters"));
    room_name->setMaxLength(20);
    field(3, 0, 1, tr("Lobby name"), room_name);
    capacity = new QSpinBox;
    capacity->setRange(2, FriendPlay::MaxPlayers);
    capacity->setValue(FriendPlay::MaxPlayers);
    field(3, 1, 1, tr("Players, including you"), capacity);
    nickname = new QLineEdit;
    nickname->setMaxLength(20);
    nickname->setPlaceholderText(tr("4–20 characters"));
    field(5, 0, 1, tr("Your nickname"), nickname);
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
    edit->addWidget(direct);
    edit->addWidget(privacy);
    edit->addStretch();
    auto* form_actions = new QHBoxLayout;
    back = Button(tr("Back"));
    submit = Button(tr("Create lobby"), "primary");
    form_actions->addWidget(back);
    form_actions->addStretch();
    form_actions->addWidget(submit);
    edit->addLayout(form_actions);
    connect(game_picker, &QComboBox::currentIndexChanged, this, &LobbyDialog::UpdateMode);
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
    auto* roster = new QVBoxLayout;
    members = Table({tr("Player"), tr("Route"), tr("Ping")});
    roster->addWidget(members, 1);
    auto* moderation = new QHBoxLayout;
    kick = Button(tr("Kick"), "secondary");
    ban = Button(tr("Ban"), "destructive");
    report = Button(tr("Report"));
    moderation->addWidget(kick);
    moderation->addWidget(ban);
    moderation->addWidget(report);
    moderation->addStretch();
    roster->addLayout(moderation);
    center->addLayout(roster, 5);
    auto* chat = new QVBoxLayout;
    history = new QPlainTextEdit;
    history->setReadOnly(true);
    history->setPlaceholderText(tr("Lobby chat"));
    history->setMaximumBlockCount(200);
    chat->addWidget(history, 1);
    auto* send_row = new QHBoxLayout;
    message = new QLineEdit;
    message->setMaxLength(256);
    message->setPlaceholderText(tr("Message the lobby"));
    auto* send = Button(tr("Send"));
    send_row->addWidget(message, 1);
    send_row->addWidget(send);
    chat->addLayout(send_row);
    center->addLayout(chat, 4);
    inside->addLayout(center, 1);
    auto* bottom = new QHBoxLayout;
    auto* leave = Button(tr("Leave lobby"), "destructive", u"sign-out");
    invite = Button(tr("Invite on Discord"), "secondary", u"paper-plane-tilt");
    start = Button(tr("Start game"), "primary", u"play-fill");
    bottom->addWidget(leave);
    bottom->addStretch();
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
    connect(leave, &QPushButton::clicked, this, [this] {
        const auto self = std::ranges::find(membership.members, membership.member_id,
                                            &FriendPlay::Member::member_id);
        const auto id = membership.member_id;
        if (self != membership.members.end() && self->host && membership.members.size() > 1 &&
            QMessageBox::question(
                this, tr("Close lobby?"),
                tr("Leaving closes the lobby for everyone. Games will keep running."),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) {
            return;
        }
        if (id == membership.member_id)
            emit LeaveRequested();
    });
    connect(start, &QPushButton::clicked, this, &LobbyDialog::StartRequested);
    connect(invite, &QPushButton::clicked, this, [this] {
        ShowMessage(tr("In a Discord direct message, right-click your friend and choose Apps → "
                       "Invite to Game."));
    });
    connect(members, &QTreeWidget::currentItemChanged, this, &LobbyDialog::UpdateActions);
    connect(kick, &QPushButton::clicked, this, [this] { ConfirmRemoval(false); });
    connect(ban, &QPushButton::clicked, this, [this] { ConfirmRemoval(true); });
    connect(report, &QPushButton::clicked, this, &LobbyDialog::ReportPlayer);
    SetCardWidth(std::min(852, screen()->availableGeometry().width() - 80));
    SignIn(false);
}

void LobbyDialog::Page(QWidget* widget, const QString& title, const QString& subtitle,
                       QStringView icon) {
    stack->setCurrentWidget(widget);
    setWindowTitle(title);
    SetIcon(icon, Spotlight::Color::Accent());
    SetSubtitle(subtitle);
    ShowMessage({});
}

void LobbyDialog::SetPlayer(const QString& name, bool enabled) {
    nickname->setText(name);
    allow_direct = enabled;
    direct->setChecked(enabled);
}

void LobbyDialog::SignIn(bool waiting, const QString& text) {
    Page(login, tr("Fake Online P2P"), tr("Game lobbies"), u"users");
    rooms->clear();
    listings.clear();
    list_error.clear();
    target.reset();
    membership = {};
    history->clear();
    message->clear();
    nickname->clear();
    search->clear();
    password->clear();
    cancel_login->setVisible(waiting && text.isEmpty());
    connect_button->setEnabled(!waiting);
    connect_button->setText(waiting ? tr("Waiting for Discord…") : tr("Connect Discord"));
    ShowMessage(text);
}

void LobbyDialog::SetLibrary(std::vector<LibraryGame> library) {
    QString path;
    if (game_picker->currentIndex() >= 0) {
        path = games[game_picker->currentIndex()].path;
    }
    games = std::move(library);
    const QSignalBlocker block{game_picker};
    game_picker->clear();
    for (const auto& item : games) {
        const auto title = tr("%1 · %2").arg(item.title, Text(item.game.version));
        game_picker->addItem(
            item.icon, GameMode(item.game).consoles ? title : tr("%1 · No local mode").arg(title));
        game_picker->setItemData(game_picker->count() - 1, title, Qt::ToolTipRole);
        if (target ? item.game == target->game : item.path == path) {
            game_picker->setCurrentIndex(game_picker->count() - 1);
        }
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
    membership = {};
    history->clear();
    message->clear();
    Page(browser, tr("Game lobbies"),
         tr("Fake Online P2P  ·  Ping is measured to the host after joining."), u"globe");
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
            new QTreeWidgetItem(rooms, {Text(item.game_name), Text(item.name),
                                        tr("%1 / %2").arg(item.count).arg(item.capacity),
                                        item.has_password ? tr("Password") : tr("Open"),
                                        item.relay_only ? tr("Relay only") : tr("P2P or relay")});
        const auto id = Text(item.lobby_id);
        row->setData(0, Qt::UserRole, id);
        const auto local = std::ranges::find_if(
            games, [&](const auto& entry) { return entry.game.title_id == item.game.title_id; });
        row->setIcon(0, local != games.end() && !local->icon.isNull()
                            ? local->icon
                            : Spotlight::Icon(u"game-controller"));
        if (!Unavailable(item).isEmpty()) {
            for (int column = 0; column < rooms->columnCount(); ++column) {
                row->setForeground(column, Spotlight::Color::TextDisabled());
            }
        }
        row->setToolTip(0, Text(item.game_name));
        row->setToolTip(1, Text(item.name));
        row->setIcon(3, Spotlight::Icon(item.has_password ? u"lock-simple" : u"globe",
                                        item.has_password ? Spotlight::Color::Warning
                                                          : Spotlight::Color::Success,
                                        16));
        if (id == previous) {
            rooms->setCurrentItem(row);
        }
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
        row->setHidden(!Text(lobby.game_name + " " + lobby.name + " " + lobby.host)
                            .contains(pattern, Qt::CaseInsensitive));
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

void LobbyDialog::UpdateSelection() {
    const int index = rooms->indexOfTopLevelItem(rooms->currentItem());
    join->setEnabled(false);
    details->clear();
    if (index < 0) {
        return;
    }
    const auto& lobby = listings[index];
    auto note = Unavailable(lobby);
    if (note.isEmpty()) {
        join->setEnabled(create->isEnabled());
        note = Text(lobby.description);
    }
    details->setText(tr("%1  ·  Version %2  ·  Host: %3\n%4")
                         .arg(Text(lobby.game_name), Text(lobby.game.version), Text(lobby.host),
                              note.isEmpty() ? Mode(lobby.game) : note));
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

void LobbyDialog::Create() {
    target.reset();
    Page(form, tr("Create lobby"),
         tr("Fake Online P2P  ·  Your lobby will appear in the public list."), u"plus");
    game_picker->setEnabled(true);
    room_name->setReadOnly(false);
    room_name->clear();
    description->setReadOnly(false);
    description->clear();
    description->setPlaceholderText(tr("Optional • No links or contact details"));
    capacity->setEnabled(true);
    password->setEnabled(true);
    password->clear();
    password->setPlaceholderText(tr("Optional • Leave blank for open access"));
    direct->setEnabled(true);
    direct->setChecked(allow_direct);
    submit->setText(tr("Create lobby"));
    SetBusy(false);
    UpdatePrivacy();
    game_picker->setFocus();
}

void LobbyDialog::Join(const FriendPlay::Lobby& lobby) {
    Create();
    target = lobby;
    Page(form, tr("Join lobby"),
         tr("Hosted by %1  ·  %2 of %3 players")
             .arg(Text(lobby.host))
             .arg(lobby.count)
             .arg(lobby.capacity),
         u"users");
    const auto* item = Match(lobby.game);
    game_picker->setCurrentIndex(item ? int(item - games.data()) : -1);
    game_picker->setEnabled(false);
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

void LobbyDialog::UpdateMode() {
    const int index = game_picker->currentIndex();
    const bool found = index >= 0 && (!target || games[index].game == target->game);
    const auto reason = target ? Unavailable(*target) : QString{};
    const int consoles = found ? GameMode(games[index].game).consoles : 0;
    submit->setEnabled(consoles > 0 && !submitting && reason.isEmpty());
    if (!reason.isEmpty()) {
        game_info->setText(
            tr("%1 · %2  ·  %3").arg(Text(target->game_name), Text(target->game.version), reason));
        return;
    }
    if (!found) {
        game_info->setText(tr("Add a game to your library first."));
        return;
    }
    if (!target && consoles) {
        const bool at_limit = capacity->value() == capacity->maximum();
        capacity->setMaximum(std::min(FriendPlay::MaxPlayers, consoles));
        if (at_limit)
            capacity->setValue(capacity->maximum());
    }
    game_info->setText(Mode(games[index].game));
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
    status->setText(text);
    status->setVisible(!text.isEmpty());
}

void LobbyDialog::SetBusy(bool busy) {
    submitting = busy;
    back->setText(busy ? tr("Cancel") : tr("Back"));
    game_picker->setEnabled(!busy && !target);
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
    const auto nick = nickname->text().trimmed();
    if (!target && description->text().trimmed().toUtf8().size() > 256) {
        ShowMessage(tr("Shorten the description to 256 bytes or less."));
        return;
    }
    if (!valid.match(nick).hasMatch() || (!target && !valid.match(name).hasMatch())) {
        ShowMessage(
            tr("Names need 4–20 letters (A–Z), digits, spaces, dots, hyphens or underscores."));
        return;
    }
    if (password->text().toUtf8().size() > 64 ||
        (target && target->has_password && password->text().isEmpty())) {
        ShowMessage(tr("Enter a password of up to 64 bytes."));
        return;
    }
    const int index = game_picker->currentIndex();
    if (index < 0) {
        return;
    }
    const auto& game = games[index];
    const FriendPlay::Player player{nick.toStdString(), game.game, password->text().toStdString(),
                                    direct->isEnabled() && direct->isChecked()};
    const FriendPlay::Room listing{name.toStdString(), description->text().trimmed().toStdString(),
                                   game.title.toStdString(), capacity->value()};
    password->clear();
    emit Submit(game, player, listing, target ? target->lobby_id : std::string{});
}

void LobbyDialog::UpdateRoom(const FriendPlay::Membership& data) {
    const auto& lobby = data.lobby;
    const bool entering = stack->currentWidget() != room;
    membership = data;
    if (entering) {
        Page(room, Text(lobby.name),
             tr("%1  ·  %2  ·  Ping to host").arg(Text(lobby.game_name), Text(lobby.game.version)),
             u"users");
        mode->setText(Mode(lobby.game));
        SetPlaying(false);
    }
    const auto selected = members->currentItem()
                              ? members->currentItem()->data(0, Qt::UserRole).toString()
                              : QString{};
    const int scroll = members->verticalScrollBar()->value();
    const QSignalBlocker block{members};
    members->clear();
    bool host{};
    for (const auto& member : data.members) {
        const bool self = member.member_id == data.member_id;
        host |= self && member.host;
        const auto nick = Text(member.nickname);
        const auto route = member.host                                 ? tr("Host")
                           : member.route == FriendPlay::Route::None   ? tr("Connecting…")
                           : member.route == FriendPlay::Route::Direct ? tr("P2P")
                                                                       : tr("Relay");
        auto* row = new QTreeWidgetItem(
            members, {self ? tr("%1 (you)").arg(nick) : nick, route,
                      member.ping_ms ? tr("%1 ms").arg(*member.ping_ms) : QStringLiteral("—")});
        row->setData(0, Qt::UserRole, Text(member.member_id));
        row->setToolTip(0, nick);
        row->setForeground(1, member.host ? Spotlight::Color::TextSecondary()
                              : member.route == FriendPlay::Route::Direct
                                  ? Spotlight::Color::Success()
                                  : Spotlight::Color::Info());
        if (Text(member.member_id) == selected) {
            members->setCurrentItem(row);
        }
    }
    for (auto* button : {kick, ban, invite}) {
        button->setVisible(host);
    }
    members->verticalScrollBar()->setValue(scroll);
    UpdateActions();
}

void LobbyDialog::UpdateActions() {
    const auto* item = members->currentItem();
    const bool enabled =
        item && item->data(0, Qt::UserRole).toString() != Text(membership.member_id);
    kick->setEnabled(enabled);
    ban->setEnabled(enabled);
    report->setEnabled(enabled);
}

void LobbyDialog::ReportPlayer() {
    const auto* item = members->currentItem();
    if (!item) {
        return;
    }
    const auto id = item->data(0, Qt::UserRole).toString().toStdString();
    const QStringList reasons{tr("Abuse"), tr("Spam"), tr("Cheating"), tr("Other")};
    bool accepted{};
    const auto reason = QInputDialog::getItem(this, tr("Report player"),
                                              tr("Reason for reporting %1").arg(item->text(0)),
                                              reasons, 0, false, &accepted);
    if (accepted && reasons.contains(reason)) {
        static constexpr const char* codes[]{"abuse", "spam", "cheating", "other"};
        emit Report(id, codes[reasons.indexOf(reason)]);
    }
}

void LobbyDialog::ConfirmRemoval(bool block) {
    const auto* item = members->currentItem();
    if (!item) {
        return;
    }
    const auto id = item->data(0, Qt::UserRole).toString().toStdString();
    if (QMessageBox::question(this, block ? tr("Ban player") : tr("Kick player"),
                              (block ? tr("Ban %1 until this lobby closes?")
                                     : tr("Remove %1 from this lobby? They can join again."))
                                  .arg(item->text(0)),
                              QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::No) == QMessageBox::Yes) {
        emit Moderate(id, block);
    }
}

void LobbyDialog::SetPlaying(bool playing) {
    start->setText(playing ? tr("Return to game") : tr("Start game"));
}

void LobbyDialog::Chat(const QString& from, const QString& text) {
    history->appendPlainText(tr("%1: %2").arg(from, text));
}

} // namespace FriendLink
