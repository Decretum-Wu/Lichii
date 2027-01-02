// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/build_parts.h"

#include <algorithm>
#include <cmath>

#include <QAbstractButton>
#include <QCoreApplication>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLocale>
#include <QPainter>
#include <QScreen>
#include <QShortcut>
#include <QVBoxLayout>

#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/dialog.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight::BuildParts {
namespace {

QString Tr(const char* text) {
    return QCoreApplication::translate("Spotlight::BuildParts", text);
}

class Popup final : public QWidget {
public:
    explicit Popup(QWidget* parent)
        : QWidget(parent, Qt::Popup | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint) {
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
        } else if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            if (auto* button = qobject_cast<QAbstractButton*>(focusWidget())) {
                button->click();
            }
        } else {
            QWidget::keyPressEvent(event);
        }
    }
};

} // namespace

QWidget* OpenBelow(QWidget* content, QWidget* anchor, int gap, std::function<void()> closed) {
    if (IsBigPictureActive()) {
        auto* dialog = new Dialog(anchor->window(), Dialog::Chrome::Content);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setWindowTitle(content->windowTitle());
        dialog->SetCardWidth(content->width());
        content->setMinimumWidth(0);
        content->setMaximumWidth(QWIDGETSIZE_MAX);
        auto* column = new QVBoxLayout(dialog);
        column->addWidget(content);
        if (closed) {
            QObject::connect(dialog, &QDialog::finished, anchor, closed);
        }
        dialog->open();
        return dialog;
    }
    auto* popup = new Popup(anchor);
    popup->setObjectName(content->objectName());
    auto* column = new QVBoxLayout(popup);
    column->setContentsMargins(0, 0, 0, 0);
    column->addWidget(content);
    popup->setFixedWidth(content->width());
    popup->resize(popup->width(), column->totalHeightForWidth(popup->width()));
    const QPoint below = anchor->mapToGlobal(QPoint{0, anchor->height() + gap});
    const QRect area = anchor->screen()->availableGeometry();
    popup->move(std::clamp(below.x(), area.left(),
                           std::max(area.left(), area.right() - popup->width() + 1)),
                std::clamp(below.y(), area.top(),
                           std::max(area.top(), area.bottom() - popup->height() + 1)));
    popup->closed = std::move(closed);
    popup->show();
    popup->setFocus(Qt::PopupFocusReason);
    return popup;
}

void FitBelow(QWidget* content) {
    auto* window = content->window();
    if (window != content && window->windowType() == Qt::Popup) {
        window->layout()->invalidate();
        window->resize(window->width(), window->layout()->totalHeightForWidth(window->width()));
    }
}

void ClickOnReturn(QDialog* dialog) {
    for (const int key : {Qt::Key_Return, Qt::Key_Enter}) {
        auto* shortcut = new QShortcut(QKeySequence(key), dialog);
        QObject::connect(shortcut, &QShortcut::activated, dialog, [dialog] {
            if (auto* button = qobject_cast<QAbstractButton*>(dialog->focusWidget())) {
                button->click();
            }
        });
    }
}

void PaintSmallRing(QPainter& painter, const QRectF& rect, double fraction) {
    const qreal stroke = rect.width() * 0.16;
    const QRectF circle = rect.adjusted(stroke / 2, stroke / 2, -stroke / 2, -stroke / 2);
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(Color::Ink(0x38, 0x33), stroke));
    painter.drawEllipse(circle);
    painter.setPen(QPen(Color::Accent(), stroke, Qt::SolidLine, Qt::RoundCap));
    painter.drawArc(circle, 90 * 16, -qRound(std::clamp(fraction, 0.0, 1.0) * 360 * 16));
}

GameIcon::GameIcon(const QPixmap& icon_, int side, qreal radius_, QWidget* parent)
    : QWidget(parent), icon(icon_), radius{radius_} {
    setFixedSize(side, side);
}

void GameIcon::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    if (!icon.isNull()) {
        PaintWholeIcon(painter, rect(), icon, radius);
        return;
    }
    const int size = width() / 2;
    painter.drawPixmap((width() - size) / 2, (height() - size) / 2,
                       IconPixmap(u"desktop", size, Color::TextSecondary(), devicePixelRatioF()));
}

QLabel* Text(const QString& text, const QFont& font, const QColor& color, bool wrap) {
    auto* label = new QLabel(text);
    label->setFont(font);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(wrap);
    label->setAttribute(Qt::WA_TransparentForMouseEvents);
    SetTextColor(label, color);
    return label;
}

QLabel* Picture(QStringView name, int size, const QColor& color) {
    auto* label = new QLabel;
    label->setPixmap(IconPixmap(name, size, color, label->devicePixelRatioF()));
    label->setFixedSize(size, size);
    label->setAttribute(Qt::WA_TransparentForMouseEvents);
    label->setStyleSheet(QStringLiteral("background: transparent;"));
    return label;
}

QWidget* Line() {
    auto* line = new QWidget;
    line->setFixedHeight(1);
    line->setAttribute(Qt::WA_StyledBackground);
    line->setStyleSheet(QStringLiteral("background: %1;").arg(CssColor(Color::Divider())));
    return line;
}

qreal TextScale(BigPictureFormFactor factor, qreal tv_scale) {
    return factor == BigPictureFormFactor::TV ? std::max(1.0, tv_scale * 1.4) : 1.0;
}

QString Size(u64 bytes) {
    // A decimal helps with "1.6 GB", not with "312.4 GB" or "5.0 GB".
    u64 unit = 1;
    while (bytes / unit >= 1024) {
        unit *= 1024;
    }
    const u64 tenths = (bytes * 10 + unit / 2) / unit;
    const int precision = tenths < 100 && tenths % 10 != 0 ? 1 : 0;
    return QLocale().formattedDataSize(static_cast<qint64>(bytes), precision,
                                       QLocale::DataSizeTraditionalFormat);
}

QString Percent(double fraction) {
    return Tr(QT_TRANSLATE_NOOP("Spotlight::BuildParts", "%1%"))
        .arg(static_cast<int>(std::floor(std::clamp(fraction, 0.0, 1.0) * 100 + 1e-9)));
}

QString TimeLeft(u64 seconds) {
    if (seconds < 60) {
        return Tr(QT_TRANSLATE_NOOP("Spotlight::BuildParts", "Less than a minute left"));
    }
    return Tr(QT_TRANSLATE_NOOP("Spotlight::BuildParts", "About %1 min left"))
        .arg((seconds + 30) / 60);
}

Ring::Ring(int diameter, QWidget* parent) : QWidget(parent) {
    setFixedSize(diameter, diameter);
}

void Ring::SetFraction(double next) {
    fraction = std::clamp(next, 0.0, 1.0);
    update();
}

void Ring::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    constexpr qreal stroke = 4;
    const QRectF circle =
        QRectF(rect()).adjusted(stroke / 2, stroke / 2, -stroke / 2, -stroke / 2);
    painter.setPen(QPen(Color::Ink(0x38, 0x33), stroke));
    painter.drawEllipse(circle);
    if (fraction > 0) {
        painter.setPen(QPen(Color::Accent(), stroke, Qt::SolidLine, Qt::RoundCap));
        painter.drawArc(circle, 90 * 16, -qRound(fraction * 360 * 16));
    }
    painter.setFont(Font(15, 600));
    painter.setPen(Color::Text());
    painter.drawText(rect(), Qt::AlignCenter,
                     QString::number(static_cast<int>(std::floor(fraction * 100 + 1e-9))));
}

class PartLine::Bar final : public QWidget {
public:
    Bar() {
        setFixedHeight(6);
    }

    void Set(const BuildPart& next) {
        part = next;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        const qreal total = part.kept + part.made + part.left;
        if (total <= 0) {
            return;
        }
        const bool split = part.kept > 0 && part.kept < total;
        const qreal gap = split ? 3 : 0;
        const qreal room = width() - gap;
        const qreal kept = room * part.kept / total;
        const auto piece = [&](qreal left, qreal length, const QColor& color) {
            if (length > 0) {
                painter.setBrush(color);
                painter.drawRoundedRect(QRectF(left, 0, length, height()), Radius::Track,
                                        Radius::Track);
            }
        };
        piece(0, kept, Color::Success());
        piece(kept + gap, room - kept, Color::Control());
        piece(kept + gap, room * part.made / total, Color::Accent());
    }

private:
    BuildPart part;
};

PartLine::PartLine(const QString& icon_, const QString& name_, const QString& about_,
                   QWidget* parent)
    : QWidget(parent), icon_name(icon_), bar(new Bar),
      icon(Picture(icon_, 16, Color::TextSecondary())),
      name(Text(name_, Font(14, 600), Color::Text())),
      about(Text(about_, Font(13, 400), Color::TextSecondary(), true)),
      state(Text({}, Font(13, 600), Color::TextSoft())) {
    setAccessibleName(name_);
    auto* column = new QVBoxLayout(this);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(8);
    auto* heading = new QHBoxLayout;
    heading->setSpacing(8);
    heading->addWidget(icon);
    heading->addWidget(name, 1);
    heading->addWidget(state);
    column->addLayout(heading);
    column->addWidget(bar);
    column->addWidget(about);
}

void PartLine::SetHandheld(bool on, qreal scale) {
    about->setVisible(!on);
    name->setFont(Font(qRound(14 * scale), 600));
    state->setFont(Font(qRound(13 * scale), 600));
    bar->setFixedHeight(qRound(6 * scale));
    const int side = qRound(16 * scale);
    icon->setFixedSize(side, side);
    icon->setPixmap(IconPixmap(icon_name, side, Color::TextSecondary(), devicePixelRatioF()));
}

void PartLine::SetPart(const BuildPart& next) {
    bar->Set(next);
    const double total = next.kept + next.made + next.left;
    if (next.kept > 0 && total > 0) {
        const int kept = static_cast<int>(std::floor(next.kept / total * 100 + 1e-9));
        state->setText(kept >= 100
                           ? Tr(QT_TRANSLATE_NOOP("Spotlight::BuildParts", "All kept"))
                           : Tr(QT_TRANSLATE_NOOP("Spotlight::BuildParts", "%1% kept · %2% redone"))
                                 .arg(kept)
                                 .arg(100 - kept));
    } else {
        state->setText(Percent(total > 0 ? next.made / total : 0));
    }
    setAccessibleDescription(state->text());
}

} // namespace Spotlight::BuildParts
