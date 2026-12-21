// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>

#include <QFontMetrics>
#include <QPainter>
#include <QPainterPath>
#include <QPixmapCache>

#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/theme.h"

namespace Spotlight {

namespace {

std::atomic<bool> big_picture_active{false};

void PaintDpad(QPainter& painter, const QRectF& rect, const QColor& fill, const QColor& cutout) {
    const qreal s = std::min(rect.width(), rect.height());
    const qreal cx = rect.center().x();
    const qreal cy = rect.center().y();
    const qreal arm = s * 0.30;
    const qreal len = s * 0.86;
    const qreal r = s * 0.08;

    QPainterPath cross;
    cross.setFillRule(Qt::WindingFill);
    cross.addRoundedRect(QRectF(cx - arm / 2.0, cy - len / 2.0, arm, len), r, r);
    cross.addRoundedRect(QRectF(cx - len / 2.0, cy - arm / 2.0, len, arm), r, r);

    painter.setPen(Qt::NoPen);
    painter.setBrush(fill);
    painter.drawPath(cross.simplified());

    const qreal dot = s * 0.14;
    painter.setBrush(cutout);
    painter.drawEllipse(QPointF(cx, cy), dot / 2.0, dot / 2.0);
}

void PaintShoulder(QPainter& painter, const QRectF& rect, const QString& label, const QColor& fill,
                   const QColor& ink) {
    const qreal w = rect.width();
    const qreal h = rect.height() * 0.68;
    const QRectF pill(rect.left(), rect.center().y() - h / 2.0, w, h);
    painter.setPen(Qt::NoPen);
    painter.setBrush(fill);
    painter.drawRoundedRect(pill, h * 0.42, h * 0.42);

    painter.setPen(ink);
    painter.setFont(Font(std::max(9, qRound(h * 0.66)), 700));
    painter.drawText(pill, Qt::AlignCenter, label);
}

void PaintCircleBadge(QPainter& painter, const QRectF& rect, const QString& label,
                      const QColor& fill, const QColor& ink) {
    const qreal d = std::min(rect.width(), rect.height()) * 0.88;
    const QRectF circle(rect.center().x() - d / 2.0, rect.center().y() - d / 2.0, d, d);
    painter.setPen(Qt::NoPen);
    painter.setBrush(fill);
    painter.drawEllipse(circle);

    painter.setPen(ink);
    painter.setFont(Font(std::max(10, qRound(d * 0.58)), 700));
    painter.drawText(circle, Qt::AlignCenter, label);
}

} // namespace

bool IsBigPictureActive() {
    return big_picture_active.load(std::memory_order_relaxed);
}

void SetBigPictureActive(bool active) {
    big_picture_active.store(active, std::memory_order_relaxed);
}

BigPictureFormFactor FormFactorForSize(QSize size, bool active) {
    if (!active) {
        return BigPictureFormFactor::Desktop;
    }
    const int width = size.width();
    const int height = size.height();
    if (width < 600) {
        return BigPictureFormFactor::Phone;
    }
    if (width >= 1280 && width >= height) {
        return BigPictureFormFactor::TV;
    }
    return BigPictureFormFactor::Tablet;
}

qreal BigPictureTvScale(QSize size) {
    if (size.width() <= 0 || size.height() <= 0) {
        return 1.0;
    }
    return std::clamp(std::min(size.width() / 1920.0, size.height() / 1080.0), 0.72, 2.0);
}

void PaintControllerGlyph(QPainter& painter, const QRectF& rect, ControllerGlyph glyph,
                          const QColor& badge_fill, const QColor& badge_ink) {
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    switch (glyph) {
    case ControllerGlyph::Dpad:
        PaintDpad(painter, rect, badge_fill, badge_ink);
        break;
    case ControllerGlyph::A:
        PaintCircleBadge(painter, rect, QStringLiteral("A"), badge_fill, badge_ink);
        break;
    case ControllerGlyph::B:
        PaintCircleBadge(painter, rect, QStringLiteral("B"), badge_fill, badge_ink);
        break;
    case ControllerGlyph::X:
        PaintCircleBadge(painter, rect, QStringLiteral("X"), badge_fill, badge_ink);
        break;
    case ControllerGlyph::Y:
        PaintCircleBadge(painter, rect, QStringLiteral("Y"), badge_fill, badge_ink);
        break;
    case ControllerGlyph::Plus:
        PaintCircleBadge(painter, rect, QStringLiteral("+"), badge_fill, badge_ink);
        break;
    case ControllerGlyph::Minus:
        PaintCircleBadge(painter, rect, QStringLiteral("−"), badge_fill, badge_ink);
        break;
    case ControllerGlyph::L:
        PaintShoulder(painter, rect, QStringLiteral("L"), badge_fill, badge_ink);
        break;
    case ControllerGlyph::R:
        PaintShoulder(painter, rect, QStringLiteral("R"), badge_fill, badge_ink);
        break;
    case ControllerGlyph::Home: {
        const qreal d = std::min(rect.width(), rect.height()) * 0.88;
        const QRectF circle(rect.center().x() - d / 2.0, rect.center().y() - d / 2.0, d, d);
        painter.setPen(Qt::NoPen);
        painter.setBrush(badge_fill);
        painter.drawEllipse(circle);
        const int icon_size = std::max(10, qRound(d * 0.56));
        const QPixmap house =
            IconPixmap(u"house", icon_size, badge_ink, painter.device()->devicePixelRatioF());
        painter.drawPixmap(QPointF(circle.center().x() - icon_size / 2.0,
                                   circle.center().y() - icon_size / 2.0),
                           house);
        break;
    }
    }
    painter.restore();
}

QPixmap ControllerGlyphPixmap(ControllerGlyph glyph, int size, const QColor& badge_fill,
                              const QColor& badge_ink, qreal device_pixel_ratio) {
    const QString key = QStringLiteral("bp-glyph:%1:%2:%3:%4:%5")
                            .arg(static_cast<int>(glyph))
                            .arg(size)
                            .arg(badge_fill.rgba(), 0, 16)
                            .arg(badge_ink.rgba(), 0, 16)
                            .arg(device_pixel_ratio);
    if (QPixmap cached; QPixmapCache::find(key, &cached)) {
        return cached;
    }
    const int px = std::max(1, qRound(size * device_pixel_ratio));
    QImage image(px, px, QImage::Format_ARGB32_Premultiplied);
    image.setDevicePixelRatio(device_pixel_ratio);
    image.fill(Qt::transparent);
    {
        QPainter painter(&image);
        PaintControllerGlyph(painter, QRectF(0, 0, size, size), glyph, badge_fill, badge_ink);
    }
    QPixmap pixmap = QPixmap::fromImage(std::move(image));
    pixmap.setDevicePixelRatio(device_pixel_ratio);
    QPixmapCache::insert(key, pixmap);
    return pixmap;
}

void PaintBigPictureFocusRing(QPainter& painter, const QRectF& rect, qreal radius) {
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(Color::WithAlpha(Color::Accent(), 0x55), 5.0));
    painter.drawRoundedRect(rect.adjusted(-1.0, -1.0, 1.0, 1.0), radius + 1.0, radius + 1.0);
    painter.setPen(QPen(Color::Accent(), 2.5));
    painter.drawRoundedRect(rect.adjusted(0.75, 0.75, -0.75, -0.75), radius, radius);
    painter.restore();
}

BigPictureCueBar::BigPictureCueBar(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("spotlightBigPictureCueBar"));
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setStyleSheet(QStringLiteral("background: transparent;"));
    setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
    hide();
}

void BigPictureCueBar::SetCues(QList<ControllerCue> next_cues) {
    if (cues == next_cues) {
        return;
    }
    cues = std::move(next_cues);
    const bool show_bar = form_factor != BigPictureFormFactor::Desktop &&
                          form_factor != BigPictureFormFactor::Phone && !cues.isEmpty();
    setVisible(show_bar);
    updateGeometry();
    update();
}

void BigPictureCueBar::SetFormFactor(BigPictureFormFactor factor) {
    if (form_factor == factor) {
        return;
    }
    form_factor = factor;
    const bool show_bar = form_factor != BigPictureFormFactor::Desktop &&
                          form_factor != BigPictureFormFactor::Phone && !cues.isEmpty();
    setVisible(show_bar);
    updateGeometry();
    update();
}

void BigPictureCueBar::SetScale(qreal scale) {
    const qreal clamped = std::clamp(scale, 0.72, 2.0);
    if (qFuzzyCompare(tv_scale, clamped)) {
        return;
    }
    tv_scale = clamped;
    updateGeometry();
    update();
}

void BigPictureCueBar::SetEmbedded(bool value) {
    if (embedded == value) {
        return;
    }
    embedded = value;
    updateGeometry();
    update();
}

int BigPictureCueBar::GlyphSize() const {
    return form_factor == BigPictureFormFactor::TV ? std::max(24, qRound(36.0 * tv_scale)) : 24;
}

int BigPictureCueBar::FontPixelSize() const {
    return form_factor == BigPictureFormFactor::TV ? std::max(14, qRound(21.0 * tv_scale)) : 14;
}

int BigPictureCueBar::ItemGap() const {
    return form_factor == BigPictureFormFactor::TV ? std::max(20, qRound(34.0 * tv_scale)) : 22;
}

int BigPictureCueBar::InnerGap() const {
    return form_factor == BigPictureFormFactor::TV ? std::max(7, qRound(9.0 * tv_scale)) : 8;
}

QSize BigPictureCueBar::sizeHint() const {
    if (cues.isEmpty()) {
        return {0, 0};
    }
    const int glyph = GlyphSize();
    const QFontMetrics metrics(Font(FontPixelSize(), 500));
    const int item_gap = ItemGap();
    const int inner_gap = InnerGap();
    int total = 0;
    for (int i = 0; i < cues.size(); ++i) {
        if (i > 0) {
            total += item_gap;
        }
        const int glyph_w = (cues[i].glyph == ControllerGlyph::L || cues[i].glyph == ControllerGlyph::R)
                                ? qRound(glyph * 1.25)
                                : glyph;
        total += glyph_w + inner_gap + metrics.horizontalAdvance(cues[i].label);
    }
    return {total + 4, glyph + (embedded ? 4 : 14)};
}

QSize BigPictureCueBar::minimumSizeHint() const {
    return {0, sizeHint().height()};
}

void BigPictureCueBar::paintEvent(QPaintEvent*) {
    if (cues.isEmpty()) {
        return;
    }
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const int glyph = GlyphSize();
    const QFont font = Font(FontPixelSize(), 500);
    const QFontMetrics metrics(font);
    const int item_gap = ItemGap();
    const int inner_gap = InnerGap();
    const QColor badge_fill = Color::Text();
    const QColor badge_ink = Color::InverseInk();
    const QColor label_ink = Color::TextSoft();

    const int right_pad = embedded ? 0 : (width() >= 1440 ? 96 : width() >= 600 ? 48 : 16);
    const int content_w = sizeHint().width() - 4;
    int x = std::max(0, width() - right_pad - content_w);
    const int cy = height() / 2;

    painter.setFont(font);
    for (int i = 0; i < cues.size(); ++i) {
        if (i > 0) {
            x += item_gap;
        }
        const auto& cue = cues[i];
        const int glyph_w =
            (cue.glyph == ControllerGlyph::L || cue.glyph == ControllerGlyph::R)
                ? qRound(glyph * 1.25)
                : glyph;
        const QRectF glyph_rect(x, cy - glyph / 2.0, glyph_w, glyph);
        PaintControllerGlyph(painter, glyph_rect, cue.glyph, badge_fill, badge_ink);
        x += glyph_w + inner_gap;

        const int text_w = metrics.horizontalAdvance(cue.label);
        painter.setPen(label_ink);
        painter.drawText(QRect(x, 0, text_w + 2, height()), Qt::AlignVCenter | Qt::AlignLeft,
                         cue.label);
        x += text_w;
    }
}

} // namespace Spotlight
