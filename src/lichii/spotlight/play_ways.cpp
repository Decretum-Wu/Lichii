// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/play_ways.h"

#include <algorithm>
#include <functional>

#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLocale>
#include <QPainter>
#include <QScreen>
#include <QVBoxLayout>

#include "lichii/spotlight/theme.h"

namespace Spotlight {
namespace {

class WaysMenu final : public QWidget {
public:
    explicit WaysMenu(QWidget* parent)
        : QWidget(parent, Qt::Popup | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint) {
        setObjectName(QStringLiteral("playWaysMenu"));
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_NoMouseReplay);
        setAttribute(Qt::WA_DeleteOnClose);
        setFocusPolicy(Qt::StrongFocus);
        FadeInOnShow(this, Motion::Hover);
    }

    std::function<void()> closed;

protected:
    void hideEvent(QHideEvent* event) override {
        QWidget::hideEvent(event);
        if (!event->spontaneous() && closed) {
            closed();
        }
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Color::Stroke());
        painter.setBrush(Color::MenuPanel());
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), Radius::Panel,
                                Radius::Panel);
    }

    void keyPressEvent(QKeyEvent* event) override {
        if (event->key() == Qt::Key_Escape) {
            close();
            return;
        }
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            if (auto* button = qobject_cast<QAbstractButton*>(focusWidget())) {
                button->click();
            }
            return;
        }
        QWidget::keyPressEvent(event);
    }
};

QLabel* Text(const QString& text, const QFont& font, const QColor& color, bool wrap = false) {
    auto* label = new QLabel(text);
    label->setFont(font);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(wrap);
    label->setAttribute(Qt::WA_TransparentForMouseEvents);
    SetTextColor(label, color);
    return label;
}

QLabel* Picture(QStringView name, int size, const QColor& color, qreal ratio) {
    auto* label = new QLabel;
    label->setPixmap(IconPixmap(name, size, color, ratio));
    label->setFixedSize(size, size);
    label->setAttribute(Qt::WA_TransparentForMouseEvents);
    label->setStyleSheet(QStringLiteral("background: transparent;"));
    return label;
}

QVBoxLayout* Words(const QString& title, const QString& sub) {
    auto* words = new QVBoxLayout;
    words->setSpacing(2);
    words->addWidget(Text(title, Font(15, 600), Color::Text()));
    words->addWidget(Text(sub, Font(13, 400), Color::TextSoft(), true));
    return words;
}

/// One way to play. The way that is in use is marked and can't be clicked.
class WayRow final : public QAbstractButton {
public:
    WayRow(QStringView icon, const QColor& tint, const QString& title, const QString& sub,
           bool marked_, bool clickable_)
        : marked{marked_}, clickable{clickable_} {
        setAccessibleName(title);
        setAccessibleDescription(sub);
        setFocusPolicy(clickable ? Qt::StrongFocus : Qt::NoFocus);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        if (clickable) {
            setCursor(Qt::PointingHandCursor);
            setAttribute(Qt::WA_Hover);
        }
        row = new QHBoxLayout(this);
        row->setContentsMargins(12, 12, 12, 12);
        row->setSpacing(14);
        row->addWidget(Picture(icon, 20, tint, devicePixelRatioF()));
        row->addLayout(Words(title, sub), 1);
    }

    void Add(QWidget* widget) {
        row->addWidget(widget);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(HasKeyboardFocus(this) ? QPen(Color::Accent(), 2) : QPen(Qt::NoPen));
        painter.setBrush(marked                      ? Color::AccentSoft()
                         : !clickable                ? QColor(Qt::transparent)
                         : underMouse() || isDown() ? Color::ControlHover()
                                                     : Color::Fill());
        painter.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), Radius::Field,
                                Radius::Field);
    }

private:
    QHBoxLayout* row;
    bool marked;
    bool clickable;
};

QWidget* Line() {
    auto* line = new QWidget;
    line->setFixedHeight(1);
    line->setAttribute(Qt::WA_StyledBackground);
    line->setStyleSheet(QStringLiteral("background: %1;").arg(CssColor(Color::Divider())));
    return line;
}

} // namespace

PlayWays::PlayWays(QWidget* parent) : QAbstractButton(parent) {
    setAccessibleName(tr("How to play"));
    setToolTip(tr("How to play"));
    setCursor(Qt::PointingHandCursor);
    setFocusPolicy(Qt::TabFocus);
    SetButtonHeight(height);
}

void PlayWays::SetView(const GameBuildView& next) {
    view = next;
}

void PlayWays::SetButtonHeight(int next_height) {
    height = next_height;
    setFixedSize(sizeHint());
    update();
}

QSize PlayWays::sizeHint() const {
    return {qRound(height * 0.91), height};
}

QWidget* PlayWays::MakeMenu() {
    auto* menu = new WaysMenu(this);
    auto* column = new QVBoxLayout(menu);
    column->setContentsMargins(8, 8, 8, 8);
    column->setSpacing(2);
    auto* heading = Text(tr("How to play"), Font(12, 600), Color::TextMuted());
    heading->setContentsMargins(12, 6, 12, 6);
    column->addWidget(heading);

    const auto close_then = [menu](std::function<void()> action) {
        return [menu, action = std::move(action)] {
            menu->close();
            action();
        };
    };
    const bool ready = view.state == GameBuildView::State::Ready;
    const auto add_way = [&](PlayWay way, const QString& title, const QString& sub) {
        const bool used = !ready || view.way == way;
        auto* row = new WayRow(used ? u"check-circle-fill" : u"circle",
                               used ? Color::Accent() : Color::TextMuted(), title,
                               ready && used ? tr("Play starts it this way") : sub, used, false);
        if (!used) {
            auto* once = new PillButton(tr("Play once"), {}, PillButton::Kind::Control, 34);
            connect(once, &QAbstractButton::clicked, this,
                    close_then([this, way] { emit PlayOnceRequested(way); }));
            row->Add(once);
            auto* always = new PillButton(tr("Always"), {}, PillButton::Kind::Control, 34);
            connect(always, &QAbstractButton::clicked, this,
                    close_then([this, way] { emit WayChosen(way); }));
            row->Add(always);
        }
        column->addWidget(row);
    };

    if (ready) {
        menu->setFixedWidth(520);
        add_way(PlayWay::Build, tr("Built for this PC"), tr("Made from your own copy"));
        add_way(PlayWay::Emulation, tr("Emulation"), tr("Always there, same saves"));
        column->addWidget(Line());
        auto* storage = new WayRow(
            u"hard-drives", Color::TextSecondary(), tr("Storage"),
            tr("%1 on this PC").arg(QLocale().formattedDataSize(static_cast<qint64>(
                view.size_on_disk), 1, QLocale::DataSizeTraditionalFormat)),
            false, true);
        storage->Add(Picture(u"caret-right", 16, Color::TextSecondary(), devicePixelRatioF()));
        connect(storage, &QAbstractButton::clicked, this,
                close_then([this] { emit StorageRequested(); }));
        column->addWidget(storage);
        return menu;
    }

    menu->setFixedWidth(430);
    add_way(PlayWay::Emulation, tr("Emulation"), tr("Ready right away. Every game starts this way."));
    if (view.state == GameBuildView::State::NotBuilt) {
        auto* build = new WayRow(u"desktop", Color::Text(), tr("Build for this PC"),
                                 tr("When emulation isn’t enough: turn the whole game into a "
                                    "program for this PC, once."),
                                 false, true);
        build->Add(Picture(u"caret-right", 16, Color::TextSecondary(), devicePixelRatioF()));
        connect(build, &QAbstractButton::clicked, this,
                close_then([this] { emit BuildRequested(); }));
        column->addWidget(build);
        return menu;
    }
    column->addWidget(Line());
    auto* why = new QHBoxLayout;
    why->setContentsMargins(12, 12, 12, 12);
    why->setSpacing(14);
    why->addWidget(Picture(u"info", 20, Color::TextSecondary(), devicePixelRatioF()), 0,
                   Qt::AlignTop);
    why->addWidget(Text(view.why_not, Font(14, 400), Color::TextSoft(), true), 1);
    column->addLayout(why);
    return menu;
}

void PlayWays::Open(const QWidget* anchor) {
    if (open || view.state == GameBuildView::State::Hidden) {
        return;
    }
    auto* menu = static_cast<WaysMenu*>(MakeMenu());
    menu->resize(menu->width(), menu->layout()->totalHeightForWidth(menu->width()));
    const QPoint below = anchor->mapToGlobal(QPoint{0, anchor->height() + 8});
    const QRect area = screen()->availableGeometry();
    menu->move(std::clamp(below.x(), area.left(),
                          std::max(area.left(), area.right() - menu->width() + 1)),
               std::clamp(below.y(), area.top(),
                          std::max(area.top(), area.bottom() - menu->height() + 1)));
    open = true;
    menu->closed = [this] {
        open = false;
        update();
    };
    update();
    menu->show();
    menu->setFocus(Qt::PopupFocusReason);
}

void PlayWays::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const QRectF shape = QRectF(rect()).adjusted(-height, 0, 0, 0);
    const qreal radius = Radius::Pill(height);
    painter.setPen(Qt::NoPen);
    painter.setBrush(Mix(Color::Accent(), Color::AccentLight(), hover.Value()));
    painter.drawRoundedRect(shape, radius, radius);
    if (open || isDown()) {
        painter.setBrush(Color::WithAlpha(Color::OnAccent(), IsLight() ? 0x2e : 0x26));
        painter.drawRoundedRect(shape, radius, radius);
    }
    if (HasKeyboardFocus(this)) {
        painter.setPen(Color::Text());
        painter.setBrush(Qt::NoBrush);
        painter.drawRoundedRect(shape.adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
    }
    painter.fillRect(QRectF(0, height / 4.0, 1, height / 2.0),
                     Color::WithAlpha(Color::OnAccent(), IsLight() ? 0x66 : 0x59));
    const int icon = qRound(height * 0.36);
    painter.drawPixmap((width() - icon) / 2 - 1, (height - icon) / 2,
                       IconPixmap(open ? u"caret-up" : u"caret-down", icon, Color::OnAccent(),
                                  devicePixelRatioF()));
}

void PlayWays::enterEvent(QEnterEvent*) {
    hover.SetHovered(true);
}

void PlayWays::leaveEvent(QEvent*) {
    hover.SetHovered(false);
}

} // namespace Spotlight
