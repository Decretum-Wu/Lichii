// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/build_mark.h"

#include <algorithm>
#include <cmath>

#include <QPainter>

#include "lichii/spotlight/theme.h"

namespace Spotlight {

BuildMarks& BuildMarks::Instance() {
    static BuildMarks marks;
    return marks;
}

void BuildMarks::Set(u64 program_id, BuildMark mark) {
    // A step the ring can show, so that progress doesn't repaint the library all the time.
    mark.fraction = std::floor(mark.fraction * 50) / 50;
    if (Of(program_id) == mark) {
        return;
    }
    if (mark.kind == BuildMark::Kind::None) {
        marks.erase(program_id);
    } else {
        marks.insert_or_assign(program_id, mark);
    }
    emit Changed();
}

BuildMark BuildMarks::Of(u64 program_id) const {
    const auto it = marks.find(program_id);
    return it == marks.end() ? BuildMark{} : it->second;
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

void PaintBuildMark(QPainter& painter, const QRect& rect, const BuildMark& mark) {
    if (rect.isEmpty() || mark.kind == BuildMark::Kind::None) {
        return;
    }
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(Color::Panel());
    painter.drawEllipse(rect);
    const int side = rect.width() * 7 / 12;
    const QRect inner(rect.x() + (rect.width() - side) / 2, rect.y() + (rect.height() - side) / 2,
                      side, side);
    if (mark.kind == BuildMark::Kind::Built) {
        painter.drawPixmap(inner, IconPixmap(u"desktop", side, Color::Success(),
                                             painter.device()->devicePixelRatioF()));
    } else {
        PaintSmallRing(painter, inner, mark.fraction);
    }
    painter.restore();
}

QString BuildMarkToolTip(const BuildMark& mark) {
    switch (mark.kind) {
    case BuildMark::Kind::Built:
        return BuildMarks::tr("Built for this PC");
    case BuildMark::Kind::Working:
        return BuildMarks::tr("Being built for this PC");
    case BuildMark::Kind::None:
        break;
    }
    return {};
}

} // namespace Spotlight
