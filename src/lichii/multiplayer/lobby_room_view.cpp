// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/multiplayer/lobby_room_view.h"

#include <QEvent>
#include <QHeaderView>
#include <QLayout>
#include <QPainter>
#include <QPainterPath>
#include <QScrollBar>

#include "lichii/spotlight/theme.h"

LobbyRoomView::LobbyRoomView(QWidget* parent) : QTreeView(parent) {
    setObjectName(QStringLiteral("LobbyRooms"));
    setFrameShape(QFrame::NoFrame);
    setAutoFillBackground(false);
    viewport()->setAutoFillBackground(false);
    header()->setAutoFillBackground(false);
    header()->viewport()->setAutoFillBackground(false);
}

bool LobbyRoomView::event(QEvent* event) {
    if (event->type() == QEvent::Paint) {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);

        const QRectF bounds = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        const QColor border = Spotlight::Color::BlendOver(Spotlight::Color::StrokeSubtle(),
                                                          Spotlight::Color::DialogSolid());

        painter.setPen(Qt::NoPen);
        painter.setBrush(Spotlight::Color::FillFaint());
        painter.drawRoundedRect(bounds, Spotlight::Radius::Inset, Spotlight::Radius::Inset);

        if (header() && header()->isVisible() && header()->height() > 0) {
            const int header_bottom = header()->geometry().bottom() + 1;
            QPainterPath inner_clip;
            inner_clip.addRoundedRect(QRectF(rect()).adjusted(1.0, 1.0, -1.0, -1.0),
                                      Spotlight::Radius::Inset - 1.0,
                                      Spotlight::Radius::Inset - 1.0);
            painter.save();
            painter.setClipPath(inner_clip);
            painter.fillRect(QRectF(1.0, 1.0, width() - 2.0, header_bottom - 1.0),
                             Spotlight::Color::Field());
            painter.fillRect(QRectF(1.0, header_bottom - 1.0, width() - 2.0, 1.0),
                             Spotlight::Color::Divider());
            painter.restore();
        }

        painter.setPen(QPen(border, 1.0));
        painter.setBrush(Qt::NoBrush);
        painter.drawRoundedRect(bounds, Spotlight::Radius::Inset, Spotlight::Radius::Inset);
        return true;
    }
    return QTreeView::event(event);
}

void LobbyRoomView::updateGeometries() {
    QTreeView::updateGeometries();
    if (auto* vbar = verticalScrollBar()) {
        if (auto* container = vbar->parentWidget(); container && container->layout()) {
            const int top = (header() && header()->isVisible()) ? header()->height() + 4 : 10;
            container->layout()->setContentsMargins(0, top, 2, 10);
        }
    }
    if (auto* hbar = horizontalScrollBar()) {
        if (auto* container = hbar->parentWidget(); container && container->layout()) {
            container->layout()->setContentsMargins(12, 0, 12, 2);
        }
    }
}

void LobbyRoomView::drawRow(QPainter* painter, const QStyleOptionViewItem& option,
                            const QModelIndex& index) const {
    const bool selected = selectionModel() && selectionModel()->isSelected(index);
    const bool hovered = (option.state & QStyle::State_MouseOver) != 0;
    if (selected || hovered) {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        painter->setPen(Qt::NoPen);
        painter->setBrush(selected ? Spotlight::Color::AccentSoft()
                                   : Spotlight::Color::RowHover());
        painter->drawRoundedRect(QRectF(option.rect).adjusted(6, 2, -6, -2),
                                 Spotlight::Radius::Small, Spotlight::Radius::Small);
        painter->restore();
    }
    auto row = option;
    row.state &= ~(QStyle::State_Selected | QStyle::State_MouseOver | QStyle::State_HasFocus);
    QTreeView::drawRow(painter, row, index);
}
