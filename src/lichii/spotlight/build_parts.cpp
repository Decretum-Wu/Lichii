// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/build_parts.h"

#include <algorithm>
#include <cmath>

#include <QCoreApplication>
#include <QHBoxLayout>
#include <QLocale>
#include <QPainter>
#include <QVBoxLayout>

#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight::BuildParts {
namespace {

QString Tr(const char* text) {
    return QCoreApplication::translate("Spotlight::BuildParts", text);
}

} // namespace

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

PartLine::PartLine(const QString& icon, const QString& name, const QString& about, QWidget* parent)
    : QWidget(parent), bar(new Bar), state(Text({}, Font(13, 600), Color::TextSoft())) {
    setAccessibleName(name);
    auto* column = new QVBoxLayout(this);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(8);
    auto* heading = new QHBoxLayout;
    heading->setSpacing(8);
    heading->addWidget(Picture(icon, 16, Color::TextSecondary()));
    heading->addWidget(Text(name, Font(14, 600), Color::Text()), 1);
    heading->addWidget(state);
    column->addLayout(heading);
    column->addWidget(bar);
    column->addWidget(Text(about, Font(13, 400), Color::TextSecondary(), true));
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
