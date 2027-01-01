// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QAbstractButton>
#include <QWidget>
#include "lichii/multiplayer/friend_lobby.h"

namespace FriendLink {

class GameField final : public QAbstractButton {
public:
    GameField();
    void SetGame(const LibraryGame* game);

protected:
    void paintEvent(QPaintEvent*) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    FriendPlay::Game game;
};

class GamePicker final : public QWidget {
    Q_OBJECT
public:
    explicit GamePicker(const std::vector<LibraryGame>& library);
    void Open(int selected);
    void Refresh(int selected);

signals:
    void Chosen(int index);
    void Back();

private:
    void Filter();
    void Choose();
    bool eventFilter(QObject* watched, QEvent* event) override;

    const std::vector<LibraryGame>& games;
    int current{-1};
    QLineEdit* search;
    QListWidget* rows;
    QLabel* count;
    QLabel* message;
    QWidget* results;
    QLabel* result_count;
    QWidget* move_hint;
    QWidget* choose_hint;
};

QIcon CompatibilityIcon(const FriendPlay::Game& game);

} // namespace FriendLink
