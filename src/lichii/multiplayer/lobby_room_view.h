// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QTreeView>

class LobbyRoomView final : public QTreeView {
    Q_OBJECT

public:
    explicit LobbyRoomView(QWidget* parent = nullptr);

protected:
    bool event(QEvent* event) override;
    void updateGeometries() override;
    void drawRow(QPainter* painter, const QStyleOptionViewItem& option,
                 const QModelIndex& index) const override;
};
