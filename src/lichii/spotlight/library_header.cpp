// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <tuple>

#include <QActionGroup>
#include <QCoreApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QPainter>
#include <QToolButton>

#include "lichii/spotlight/library_header.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {

namespace {

class LibraryMenuButton final : public QAbstractButton {
public:
    LibraryMenuButton(QStringView icon_name, QWidget* parent)
        : QAbstractButton(parent), glyph(icon_name) {
        setFixedHeight(34);
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
        setFont(Font(13, 600));
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::TabFocus);
    }

    QSize sizeHint() const override {
        return {fontMetrics().horizontalAdvance(text()) + 77, 34};
    }

    QSize minimumSizeHint() const override {
        return {48, 34};
    }

    void SetOpen(bool open_) {
        open = open_;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(HasKeyboardFocus(this) ? Color::Accent() : Color::Stroke());
        painter.setBrush(underMouse() || open ? Color::ControlHover() : Color::Ink(0x24, 0x14));
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 17, 17);
        const auto ratio = devicePixelRatioF();
        const bool icon_only = width() < 100;
        painter.drawPixmap(icon_only ? 8 : 12, 10, IconPixmap(glyph, 15, Color::Text(), ratio));
        painter.drawPixmap(
            width() - (icon_only ? 22 : 26), 10,
            IconPixmap(open ? u"caret-up" : u"caret-down", 14, Color::TextSecondary(), ratio));
        if (icon_only) {
            return;
        }
        painter.setPen(Color::Text());
        painter.setFont(font());
        painter.drawText(QRect(35, 0, width() - 69, height()), Qt::AlignVCenter | Qt::AlignLeft,
                         fontMetrics().elidedText(text(), Qt::ElideRight, width() - 69));
    }

    void enterEvent(QEnterEvent*) override {
        update();
    }
    void leaveEvent(QEvent*) override {
        update();
    }

private:
    QStringView glyph;
    bool open = false;
};

void AttachMenu(LibraryMenuButton* button, QMenu* menu) {
    QObject::connect(menu, &QMenu::aboutToShow, button, [button] { button->SetOpen(true); });
    QObject::connect(menu, &QMenu::aboutToHide, button, [button] { button->SetOpen(false); });
    QObject::connect(button, &QAbstractButton::clicked, menu, [button, menu] {
        menu->popup(button->mapToGlobal(
            QPoint(button->width() - menu->sizeHint().width(), button->height() + 5)));
    });
}

class ViewButtons final : public QWidget {
    Q_DECLARE_TR_FUNCTIONS(Spotlight::ViewButtons)

public:
    ViewButtons(QAction* grid, QAction* list, QWidget* parent) : QWidget(parent) {
        setFixedSize(72, 34);
        setStyleSheet(QStringLiteral("background: transparent;"));
        auto* row = new QHBoxLayout(this);
        row->setContentsMargins(3, 3, 3, 3);
        row->setSpacing(2);
        const auto add = [&](QAction* action, QStringView icon_name, const QString& label) {
            auto* button = new QToolButton(this);
            button->setFixedSize(32, 28);
            button->setIconSize({15, 15});
            button->setToolTip(label);
            button->setAccessibleName(label);
            button->setCheckable(true);
            button->setCursor(Qt::PointingHandCursor);
            button->setFocusPolicy(Qt::TabFocus);
            button->setProperty("spotlightView", true);
            button->setIcon(Icon(icon_name, Color::Text, 15));
            const auto sync = [button, action] { button->setChecked(action->isChecked()); };
            sync();
            connect(action, &QAction::changed, button, sync);
            connect(button, &QToolButton::clicked, action, [action, sync] {
                action->trigger();
                sync();
            });
            row->addWidget(button);
        };
        add(grid, u"squares-four", tr("Grid view"));
        add(list, u"list", tr("List view"));
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(Color::Fill());
        painter.drawRoundedRect(rect(), 12, 12);
    }
};

} // namespace

LibraryHeader::LibraryHeader(QAction* grid, QAction* list, QMenu* artwork_size, QWidget* parent)
    : QWidget(parent), heading(new QLabel(tr("Library"), this)), count(new QLabel(this)),
      sort(new LibraryMenuButton(u"sort-ascending", this)),
      size_button(new LibraryMenuButton(u"image", this)),
      view_buttons(new ViewButtons(grid, list, this)), sort_choices(new QActionGroup(this)) {
    setObjectName(QStringLiteral("spotlightLibraryHeader"));
    auto* row = new QHBoxLayout(this);
    setFixedHeight(48);
    row->setContentsMargins(40, 0, 40, 14);
    row->setSpacing(10);
    heading->setFont(DisplayFont(20));
    row->addWidget(heading);
    count->setFont(Font(13));
    count->setProperty("spotlightInk", QStringLiteral("soft"));
    row->addWidget(count);
    row->addStretch();
    SetCount(0);

    sort->setToolTip(tr("Sort library"));
    sort->setText(tr("Recently played"));
    row->addWidget(sort);

    auto* menu = new Menu(this);
    menu->setMinimumWidth(260);
    menu->AddHeading(tr("Sort by"), Menu::Heading::Label);
    using enum Lichii::LibrarySort;
    const std::array options{
        std::tuple{Recent, tr("Recently played"), tr("Recently played")},
        std::tuple{Name, tr("Name"), tr("Name (A–Z)")},
        std::tuple{PlayTime, tr("Play time"), tr("Play time (most first)")},
        std::tuple{Size, tr("Size"), tr("Size (largest first)")},
    };
    for (const auto& [key, sort_label, text] : options) {
        auto* choice = menu->addAction(text);
        choice->setData(sort_label);
        choice->setCheckable(true);
        choice->setChecked(key == Recent);
        sort_choices->addAction(choice);
        connect(choice, &QAction::triggered, this, [this, key] { emit SortChanged(key); });
    }
    AttachMenu(static_cast<LibraryMenuButton*>(sort), menu);
    size_button->setObjectName(QStringLiteral("spotlightArtworkSize"));
    size_button->setText(tr("Artwork size"));
    size_button->setAccessibleName(tr("Artwork size"));
    size_button->setToolTip(tr("Change artwork size for this library view"));
    AttachMenu(static_cast<LibraryMenuButton*>(size_button), artwork_size);
    row->addWidget(size_button);
    row->addWidget(view_buttons);
}

void LibraryHeader::SetFormFactor(BigPictureFormFactor factor) {
    if (form_factor == factor) {
        return;
    }
    form_factor = factor;
    const bool tv = factor == BigPictureFormFactor::TV;
    const bool phone = factor == BigPictureFormFactor::Phone;
    const bool tablet = factor == BigPictureFormFactor::Tablet;
    auto* row = static_cast<QHBoxLayout*>(layout());
    const int side = tv ? 96 : phone ? 20 : tablet ? 36 : 40;
    setFixedHeight(tv ? 56 : phone ? 44 : 48);
    row->setContentsMargins(side, 0, side,
                            tv ? 16 : factor == BigPictureFormFactor::Desktop ? 14 : 12);
    row->setSpacing(phone ? 6 : 10);
    heading->setFont(DisplayFont(tv ? 26 : phone ? 18 : 20));
    count->setFont(Font(tv ? 16 : 13));
    const bool bp = factor != BigPictureFormFactor::Desktop;
    sort->setVisible(!bp);
    size_button->setVisible(!bp);
    size_button->setMaximumWidth(phone ? 52 : QWIDGETSIZE_MAX);
    view_buttons->setVisible(!bp);
}

void LibraryHeader::SetCount(int games) {
    count->setText(games == 1 ? tr("1 game") : tr("%1 games").arg(games));
}

void LibraryHeader::SetSortLabel(const QString& column_name) {
    const auto label = column_name.isEmpty() ? tr("Recently played") : column_name;
    sort->setText(label);
    for (auto* choice : sort_choices->actions()) {
        choice->setChecked(choice->data().toString() == label);
    }
}

} // namespace Spotlight
