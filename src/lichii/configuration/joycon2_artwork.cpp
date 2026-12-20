// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/configuration/joycon2_artwork.h"

#include <algorithm>
#include <array>
#include <cmath>

#include <QEasingCurve>
#include <QPainter>
#include <QPainterPath>
#include <QRadialGradient>

#include "input_common/helpers/switch2_protocol.h"
#include "lichii/spotlight/theme.h"

namespace JoyCon2UI {

namespace {

using namespace InputCommon::Switch2;

// EGLA-774 Joy-Con 2 flat vector palette
struct HandColors {
    QColor accent;
    QColor deep;
    QColor light;
};

constexpr HandColors LeftColors() {
    return {QColor(0x3E, 0xC0, 0xEC), QColor(0x23, 0x90, 0xBC), QColor(0x9B, 0xE1, 0xF8)};
}

constexpr HandColors RightColors() {
    return {QColor(0xFF, 0x6E, 0x58), QColor(0xD0, 0x4A, 0x36), QColor(0xFF, 0xB4, 0xA6)};
}

const QColor BodyFill(0x2B, 0x2E, 0x33);
const QColor BodyEdge(0x1D, 0x1F, 0x23);
const QColor BodyRim(0x3B, 0x3F, 0x45);
const QColor ButtonFill(0x17, 0x18, 0x1B);
const QColor GlyphColor(0x74, 0x79, 0x84);
const QColor HardwareBlack(0x0E, 0x13, 0x16);
const QColor LedOnColor(0x8C, 0xFF, 0xB0);

bool BitPressed(u32 mask, u32 bit) {
    return (mask & bit) != 0;
}

// Helper to build the Joy-Con 2 front silhouette inside a 200x560 local coordinate space.
// Outer side rounded (92x104 corners), inner rail side straight at x=184 (Left) or x=16 (Right).
QPainterPath FrontBodyPath(bool is_left) {
    QPainterPath path;
    if (is_left) {
        path.moveTo(184.0, 0.0);
        path.lineTo(92.0, 0.0);
        path.arcTo(QRectF(0.0, 0.0, 184.0, 208.0), 90.0, 90.0);
        path.lineTo(0.0, 456.0);
        path.arcTo(QRectF(0.0, 352.0, 184.0, 208.0), 180.0, 90.0);
        path.lineTo(184.0, 560.0);
        path.closeSubpath();
    } else {
        path.moveTo(16.0, 0.0);
        path.lineTo(108.0, 0.0);
        path.arcTo(QRectF(16.0, 0.0, 184.0, 208.0), 90.0, -90.0);
        path.lineTo(200.0, 456.0);
        path.arcTo(QRectF(16.0, 352.0, 184.0, 208.0), 0.0, -90.0);
        path.lineTo(16.0, 560.0);
        path.closeSubpath();
    }
    return path;
}

QPainterPath FrontShoulderPath(bool is_left) {
    QPainterPath path;
    if (is_left) {
        path.moveTo(184.0, 0.0);
        path.lineTo(92.0, 0.0);
        path.arcTo(QRectF(0.0, 0.0, 184.0, 208.0), 90.0, 32.0);
        path.lineTo(184.0, 20.0);
        path.closeSubpath();
    } else {
        path.moveTo(16.0, 0.0);
        path.lineTo(108.0, 0.0);
        path.arcTo(QRectF(16.0, 0.0, 184.0, 208.0), 90.0, -32.0);
        path.lineTo(16.0, 20.0);
        path.closeSubpath();
    }
    return path;
}

} // namespace

JoyCon2HeroWidget::JoyCon2HeroWidget(QWidget* parent) : QWidget(parent) {
    setAttribute(Qt::WA_OpaquePaintEvent, false);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setMinimumHeight(256);

    turn_anim.setDuration(280);
    turn_anim.setEasingCurve(QEasingCurve::OutCubic);
    connect(&turn_anim, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
        turn_progress = value.toReal();
        update();
    });

    frame_timer.setInterval(33);
    connect(&frame_timer, &QTimer::timeout, this, [this] { update(); });
    clock.start();
}

void JoyCon2HeroWidget::SetPose(HeroPose pose, bool animate) {
    const bool changed = current_pose != pose;
    current_pose = pose;
    if (changed && animate && !reduced_motion &&
        (pose == HeroPose::EdgeLeft || pose == HeroPose::EdgeRight)) {
        turn_anim.stop();
        turn_anim.setStartValue(0.0);
        turn_anim.setEndValue(1.0);
        turn_anim.start();
    } else {
        turn_anim.stop();
        turn_progress = 1.0;
    }
    UpdateAnimationTimer();
    update();
}

void JoyCon2HeroWidget::SetHands(const HeroHandVisual& left, const HeroHandVisual& right) {
    left_vis = left;
    right_vis = right;
    update();
}

void JoyCon2HeroWidget::SetSearchCueActive(bool active) {
    if (search_cue_active == active) {
        return;
    }
    search_cue_active = active;
    UpdateAnimationTimer();
    update();
}

void JoyCon2HeroWidget::SetSyncPulseActive(bool active) {
    if (sync_pulse_active == active) {
        return;
    }
    sync_pulse_active = active;
    UpdateAnimationTimer();
    update();
}

void JoyCon2HeroWidget::SetReducedMotion(bool reduced) {
    reduced_motion = reduced;
    if (reduced_motion) {
        turn_anim.stop();
        turn_progress = 1.0;
    }
    UpdateAnimationTimer();
    update();
}

void JoyCon2HeroWidget::SetAnimationPhaseForTest(qreal led_step_index, qreal pulse_phase) {
    use_fixed_phase = true;
    fixed_led_step = led_step_index;
    fixed_pulse_phase = pulse_phase;
    turn_anim.stop();
    turn_progress = 1.0;
    UpdateAnimationTimer();
    update();
}

QSize JoyCon2HeroWidget::sizeHint() const {
    return {520, 268};
}

QSize JoyCon2HeroWidget::minimumSizeHint() const {
    return {340, 248};
}

void JoyCon2HeroWidget::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    UpdateAnimationTimer();
}

void JoyCon2HeroWidget::hideEvent(QHideEvent* event) {
    QWidget::hideEvent(event);
    frame_timer.stop();
}

void JoyCon2HeroWidget::UpdateAnimationTimer() {
    const bool need_anim =
        isVisible() && (search_cue_active || sync_pulse_active) && !reduced_motion &&
        !use_fixed_phase;
    if (need_anim) {
        if (!frame_timer.isActive()) {
            frame_timer.start();
        }
    } else {
        frame_timer.stop();
    }
}

std::array<qreal, 4> JoyCon2HeroWidget::CurrentLedLevels(bool active_cue) const {
    std::array<qreal, 4> levels{0.0, 0.0, 0.0, 0.0};
    if (!active_cue) {
        return levels;
    }
    if (reduced_motion && !use_fixed_phase) {
        levels[0] = 1.0;
        levels[1] = 0.35;
        return levels;
    }
    // 120 ms per step, 1 -> 2 -> 3 -> 4 loop; lit light 100%, immediate neighbours 35%.
    const int step =
        use_fixed_phase ? (static_cast<int>(fixed_led_step) & 3)
                        : static_cast<int>((clock.elapsed() / 120) % 4);
    for (int i = 0; i < 4; ++i) {
        if (i == step) {
            levels[static_cast<std::size_t>(i)] = 1.0;
        } else if (std::abs(i - step) == 1) {
            levels[static_cast<std::size_t>(i)] = 0.35;
        }
    }
    return levels;
}

qreal JoyCon2HeroWidget::CurrentPulsePhase() const {
    if (use_fixed_phase) {
        return std::clamp(fixed_pulse_phase, 0.0, 1.0);
    }
    if (reduced_motion) {
        return 0.0;
    }
    return static_cast<qreal>(clock.elapsed() % 1200) / 1200.0;
}

void JoyCon2HeroWidget::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);

    const QRectF stage = QRectF(rect()).adjusted(2.0, 2.0, -2.0, -2.0);
    QPainterPath bg_path;
    bg_path.addRoundedRect(stage, 18.0, 18.0);
    p.fillPath(bg_path, Spotlight::Color::DialogSolid());
    p.setPen(QPen(Spotlight::Color::StrokeSubtle(), 1.0));
    p.drawPath(bg_path);

    p.save();
    p.setClipPath(bg_path);

    switch (current_pose) {
    case HeroPose::FrontPair:
        PaintFrontPair(p, stage);
        break;
    case HeroPose::EdgeLeft:
        PaintEdgeReveal(p, stage, true);
        break;
    case HeroPose::EdgeRight:
        PaintEdgeReveal(p, stage, false);
        break;
    case HeroPose::SidewaysLeft:
        PaintSideways(p, stage, true);
        break;
    case HeroPose::SidewaysRight:
        PaintSideways(p, stage, false);
        break;
    }

    p.restore();
}

void JoyCon2HeroWidget::PaintFrontPair(QPainter& p, const QRectF& bounds) {
    const qreal h = std::min(bounds.height() - 48.0, 198.0);
    const qreal w = h * (200.0 / 560.0);
    const qreal gap = std::max(36.0, w * 0.56);
    const qreal total_w = w * 2.0 + gap;
    const qreal x0 = bounds.center().x() - total_w * 0.5;
    const qreal y0 = bounds.center().y() - h * 0.5 - 4.0;

    // Subtle radial glow behind live hands
    const auto paint_glow = [&](const QPointF& c, const QColor& col, bool live) {
        if (!live) {
            return;
        }
        QRadialGradient grad(c, h * 0.72);
        QColor inner = col;
        inner.setAlpha(34);
        QColor outer = col;
        outer.setAlpha(0);
        grad.setColorAt(0.0, inner);
        grad.setColorAt(1.0, outer);
        p.fillRect(bounds, grad);
    };

    const QRectF left_rect(x0, y0, w, h);
    const QRectF right_rect(x0 + w + gap, y0, w, h);
    const bool left_live = left_vis.status == InputCommon::JoyCon2HandStatus::Connected;
    const bool right_live = right_vis.status == InputCommon::JoyCon2HandStatus::Connected;

    paint_glow(left_rect.center(), LeftColors().accent, left_live);
    paint_glow(right_rect.center(), RightColors().accent, right_live);

    const std::array<qreal, 4> left_leds =
        left_live ? std::array<qreal, 4>{1.0, 0.0, 0.0, 0.0} : std::array<qreal, 4>{0, 0, 0, 0};
    const std::array<qreal, 4> right_leds =
        right_live ? std::array<qreal, 4>{1.0, 0.0, 0.0, 0.0} : std::array<qreal, 4>{0, 0, 0, 0};

    // Subtle live tilt angle when motion samples arrive
    const auto draw_tilted = [&](const QRectF& r, bool is_left, const HeroHandVisual& vis,
                                 const std::array<qreal, 4>& leds) {
        p.save();
        const qreal clamped_tilt =
            std::clamp(static_cast<qreal>(vis.tilt_roll_deg) * 0.35, -16.0, 16.0);
        if (std::abs(clamped_tilt) > 0.4) {
            p.translate(r.center());
            p.rotate(clamped_tilt);
            p.translate(-r.center());
        }
        PaintFrontController(p, r, is_left, vis, leds, true);
        p.restore();
    };

    draw_tilted(left_rect, true, left_vis, left_leds);
    draw_tilted(right_rect, false, right_vis, right_leds);

    QFont label_font = font();
    label_font.setPixelSize(11);
    label_font.setWeight(QFont::DemiBold);
    p.setFont(label_font);

    p.setPen(left_live ? Spotlight::Color::Success() : Spotlight::Color::TextSecondary());
    p.drawText(QRectF(left_rect.left() - 12, left_rect.bottom() + 6, left_rect.width() + 24, 18),
               Qt::AlignCenter, tr("Left"));

    p.setPen(right_live ? Spotlight::Color::Success() : Spotlight::Color::TextSecondary());
    p.drawText(QRectF(right_rect.left() - 12, right_rect.bottom() + 6, right_rect.width() + 24, 18),
               Qt::AlignCenter, tr("Right"));
}

void JoyCon2HeroWidget::PaintFrontController(QPainter& p, const QRectF& rect, bool is_left,
                                             const HeroHandVisual& vis,
                                             const std::array<qreal, 4>& led_levels,
                                             bool show_shoulder_badge) {
    const HandColors hand = is_left ? LeftColors() : RightColors();
    const bool live = vis.status == InputCommon::JoyCon2HandStatus::Connected;
    const bool shoulder_down =
        is_left ? (BitPressed(vis.buttons_mask, Button::L) || BitPressed(vis.buttons_mask, Button::ZL))
                : (BitPressed(vis.buttons_mask, Button::R) || BitPressed(vis.buttons_mask, Button::ZR));

    p.save();
    p.setOpacity(vis.emphasized ? 1.0 : 0.36);

    const qreal sx = rect.width() / 200.0;
    const qreal sy = rect.height() / 560.0;
    p.translate(rect.topLeft());
    p.scale(sx, sy);

    // Body silhouette
    const QPainterPath body = FrontBodyPath(is_left);
    p.fillPath(body, BodyFill);
    const QColor outline = vis.is_candidate ? Spotlight::Color::Accent()
                           : live           ? hand.accent
                                            : BodyRim;
    p.setPen(QPen(outline, vis.is_candidate || live ? 4.0 : 2.5));
    p.drawPath(body);

    // Shoulder bumper (L / R)
    p.fillPath(FrontShoulderPath(is_left), shoulder_down ? hand.accent : BodyRim);

    // Coloured inner rail strip (width 18 at inner edge)
    const qreal rail_x = is_left ? 182.0 : 0.0;
    p.setPen(Qt::NoPen);
    p.setBrush(hand.accent);
    p.drawRoundedRect(QRectF(rail_x, 0.0, 18.0, 560.0), 2.5, 2.5);
    p.setBrush(hand.deep);
    p.drawRect(QRectF(is_left ? 182.0 : 15.0, 0.0, 3.0, 560.0));

    // Four player LEDs on the front lip of the coloured strip (x=188 L / x=6 R, y=246+16n)
    const qreal led_x = is_left ? 188.0 : 6.0;
    for (int i = 0; i < 4; ++i) {
        const qreal level = led_levels[static_cast<std::size_t>(i)];
        const bool on = level > 0.05;
        QColor c = on ? LedOnColor : hand.deep;
        if (on) {
            c.setAlphaF(std::clamp(level, 0.35, 1.0));
        }
        p.setBrush(c);
        p.drawRoundedRect(QRectF(led_x, 246.0 + i * 16.0, 6.0, 10.0), 2.0, 2.0);
    }

    const auto draw_stick = [&](qreal cx, qreal cy, bool pressed) {
        p.setPen(Qt::NoPen);
        p.setBrush(BodyEdge);
        p.drawEllipse(QPointF(cx, cy), 47.0, 47.0);
        p.setPen(QPen(pressed ? Spotlight::Color::Accent() : hand.accent, 3.5));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(QPointF(cx, cy), 45.0, 45.0);

        const qreal dx = std::clamp(static_cast<qreal>(vis.stick_x), -1.0, 1.0) * 14.0;
        const qreal dy = -std::clamp(static_cast<qreal>(vis.stick_y), -1.0, 1.0) * 14.0;
        p.setPen(QPen(ButtonFill, 4.0));
        p.setBrush(pressed ? hand.accent : QColor(0x24, 0x26, 0x2A));
        p.drawEllipse(QPointF(cx + dx, cy + dy), 33.0, 33.0);
        p.setPen(Qt::NoPen);
        p.setBrush(pressed ? hand.light : QColor(0x2E, 0x31, 0x36));
        p.drawEllipse(QPointF(cx + dx, cy + dy), 22.0, 22.0);
    };

    if (is_left) {
        // Minus button
        p.setPen(Qt::NoPen);
        p.setBrush(BitPressed(vis.buttons_mask, Button::Minus) ? hand.accent : ButtonFill);
        p.drawRoundedRect(QRectF(148.0, 38.0, 20.0, 6.0), 3.0, 3.0);

        draw_stick(96.0, 152.0, BitPressed(vis.buttons_mask, Button::LeftStick));

        // Directional buttons
        struct DpadBtn {
            u32 bit;
            qreal cx;
            qreal cy;
            qreal rot;
        };
        const std::array<DpadBtn, 4> dpad{{
            {Button::Up, 96.0, 262.0, 0.0},
            {Button::Right, 134.0, 300.0, 90.0},
            {Button::Down, 96.0, 338.0, 180.0},
            {Button::Left, 58.0, 300.0, 270.0},
        }};
        for (const auto& b : dpad) {
            const bool down = BitPressed(vis.buttons_mask, b.bit);
            p.setPen(Qt::NoPen);
            p.setBrush(down ? hand.accent : ButtonFill);
            p.drawEllipse(QPointF(b.cx, b.cy), 18.0, 18.0);
            p.save();
            p.translate(b.cx, b.cy);
            p.rotate(b.rot);
            QPolygonF tri;
            tri << QPointF(0.0, -6.0) << QPointF(5.5, 4.0) << QPointF(-5.5, 4.0);
            p.setBrush(down ? ButtonFill : GlyphColor);
            p.drawPolygon(tri);
            p.restore();
        }

        // Capture button
        const bool cap_down = BitPressed(vis.buttons_mask, Button::Capture);
        p.setPen(Qt::NoPen);
        p.setBrush(cap_down ? hand.accent : ButtonFill);
        p.drawRoundedRect(QRectF(82.0, 396.0, 28.0, 28.0), 7.0, 7.0);
        p.setPen(QPen(cap_down ? ButtonFill : GlyphColor, 2.2));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(QPointF(96.0, 410.0), 6.5, 6.5);
    } else {
        // Plus button
        const bool plus_down = BitPressed(vis.buttons_mask, Button::Plus);
        p.setPen(Qt::NoPen);
        p.setBrush(plus_down ? hand.accent : ButtonFill);
        p.drawRoundedRect(QRectF(32.0, 38.0, 20.0, 6.0), 3.0, 3.0);
        p.drawRoundedRect(QRectF(39.0, 31.0, 6.0, 20.0), 3.0, 3.0);

        // ABXY buttons
        struct FaceBtn {
            u32 bit;
            qreal cx;
            qreal cy;
            const char* label;
        };
        const std::array<FaceBtn, 4> face{{
            {Button::X, 96.0, 112.0, "X"},
            {Button::A, 134.0, 150.0, "A"},
            {Button::B, 96.0, 188.0, "B"},
            {Button::Y, 58.0, 150.0, "Y"},
        }};
        QFont gf = font();
        gf.setPixelSize(16);
        gf.setWeight(QFont::Bold);
        p.setFont(gf);
        for (const auto& b : face) {
            const bool down = BitPressed(vis.buttons_mask, b.bit);
            p.setPen(Qt::NoPen);
            p.setBrush(down ? hand.accent : ButtonFill);
            p.drawEllipse(QPointF(b.cx, b.cy), 18.0, 18.0);
            p.setPen(down ? ButtonFill : GlyphColor);
            p.drawText(QRectF(b.cx - 18.0, b.cy - 18.0, 36.0, 36.0), Qt::AlignCenter,
                       QLatin1String(b.label));
        }

        draw_stick(96.0, 300.0, BitPressed(vis.buttons_mask, Button::RightStick));

        // Home button
        const bool home_down = BitPressed(vis.buttons_mask, Button::Home);
        p.setPen(Qt::NoPen);
        p.setBrush(home_down ? hand.accent : ButtonFill);
        p.drawRoundedRect(QRectF(82.0, 378.0, 28.0, 28.0), 7.0, 7.0);
        QPainterPath house;
        house.moveTo(89.0, 393.0);
        house.lineTo(96.0, 386.0);
        house.lineTo(103.0, 393.0);
        house.lineTo(103.0, 400.0);
        house.lineTo(89.0, 400.0);
        house.closeSubpath();
        p.setPen(QPen(home_down ? ButtonFill : GlyphColor, 2.2));
        p.setBrush(Qt::NoBrush);
        p.drawPath(house);

        // Joy-Con 2 C button
        const bool c_down = BitPressed(vis.buttons_mask, Button::C);
        p.setPen(Qt::NoPen);
        p.setBrush(c_down ? hand.accent : ButtonFill);
        p.drawEllipse(QPointF(96.0, 438.0), 14.0, 14.0);
        p.setPen(c_down ? ButtonFill : GlyphColor);
        p.drawText(QRectF(80.0, 422.0, 32.0, 32.0), Qt::AlignCenter, QStringLiteral("C"));
    }

    p.restore();

    // Floating L / R badge when shoulder is pressed live
    if (show_shoulder_badge && shoulder_down) {
        const qreal badge_w = 24.0;
        const qreal badge_h = 20.0;
        const QRectF badge(is_left ? rect.left() - badge_w - 8.0 : rect.right() + 8.0,
                           rect.top() - 2.0, badge_w, badge_h);
        p.setPen(Qt::NoPen);
        p.setBrush(hand.accent);
        p.drawRoundedRect(badge, 6.0, 6.0);
        QFont bf = font();
        bf.setPixelSize(11);
        bf.setWeight(QFont::Bold);
        p.setFont(bf);
        p.setPen(HardwareBlack);
        p.drawText(badge, Qt::AlignCenter, is_left ? QStringLiteral("L") : QStringLiteral("R"));
    }
}

void JoyCon2HeroWidget::PaintAttachmentEdge(QPainter& p, const QRectF& rect, bool is_left,
                                            const std::array<qreal, 4>& led_levels,
                                            qreal pulse_phase, bool show_sync_pulse) {
    const HandColors hand = is_left ? LeftColors() : RightColors();

    p.save();
    const qreal sx = rect.width() / 84.0;
    const qreal sy = rect.height() / 560.0;
    p.translate(rect.topLeft());
    p.scale(sx, sy);

    // Outer dark body-edge capsule (84x560, rx=30)
    p.setPen(Qt::NoPen);
    p.setBrush(BodyFill);
    p.drawRoundedRect(QRectF(0.0, 0.0, 84.0, 560.0), 30.0, 30.0);

    // High-contrast coloured attachment face (x=12, y=14, w=60, h=532, rx=22)
    p.setBrush(hand.accent);
    p.drawRoundedRect(QRectF(12.0, 14.0, 60.0, 532.0), 22.0, 22.0);

    // Top & bottom sole pads
    QColor sole = hand.light;
    sole.setAlphaF(0.60);
    p.setBrush(sole);
    p.drawEllipse(QPointF(42.0, 42.0), 8.0, 8.0);
    p.drawEllipse(QPointF(42.0, 518.0), 8.0, 8.0);

    // Top & bottom long buttons (L: SL top, SR bottom; R: SR top, SL bottom)
    const auto draw_rail_btn = [&](qreal y) {
        p.setPen(QPen(hand.deep, 2.5));
        p.setBrush(hand.accent);
        p.drawRoundedRect(QRectF(22.0, y, 40.0, 118.0), 11.0, 11.0);
        p.setPen(Qt::NoPen);
        p.setBrush(hand.deep);
        p.drawEllipse(QPointF(42.0, y + 59.0), 3.0, 3.0);
    };
    draw_rail_btn(68.0);
    draw_rail_btn(372.0);

    // Optical mouse sensor window immediately ABOVE the magnet connector (x=36, y=206, 12x12)
    p.setPen(Qt::NoPen);
    p.setBrush(HardwareBlack);
    p.drawRoundedRect(QRectF(36.0, 206.0, 12.0, 12.0), 3.0, 3.0);

    // Long black magnetic connector down the centre (x=33, y=230, 18x70)
    p.drawRoundedRect(QRectF(33.0, 230.0, 18.0, 70.0), 6.0, 6.0);

    // Four player LEDs on the FRONT LIP of the coloured edge (left lip for L, right lip for R)
    const qreal lip_x = is_left ? 13.5 : 66.5;
    for (int i = 0; i < 4; ++i) {
        const qreal level = led_levels[static_cast<std::size_t>(i)];
        const bool on = level > 0.05;
        QColor c = on ? LedOnColor : hand.deep;
        if (on) {
            c.setAlphaF(std::clamp(level, 0.35, 1.0));
        }
        p.setBrush(c);
        p.drawRoundedRect(QRectF(lip_x, 238.0 + i * 15.0, 4.0, 9.0), 2.0, 2.0);
    }

    // Small round SYNC button immediately BELOW the black magnet and ABOVE the lower button (42, 324)
    constexpr qreal sy_center = 324.0;
    if (show_sync_pulse) {
        const qreal p1 = pulse_phase;
        const qreal p2 = std::fmod(pulse_phase + 0.5, 1.0);
        const auto draw_ring = [&](qreal phase) {
            QColor ring(255, 255, 255);
            ring.setAlphaF(0.70 * (1.0 - phase));
            p.setPen(QPen(ring, 2.2));
            p.setBrush(Qt::NoBrush);
            const qreal r = 18.0 + phase * 22.0;
            p.drawEllipse(QPointF(42.0, sy_center), r, r);
        };
        draw_ring(p1);
        draw_ring(p2);
    }

    // SYNC cap subtly dips during press cue
    const qreal press_dip =
        (show_sync_pulse && pulse_phase < 0.12) ? (1.0 - pulse_phase / 0.12) : 0.0;
    p.setPen(QPen(HardwareBlack, 1.8));
    p.setBrush(hand.deep);
    p.drawEllipse(QPointF(42.0, sy_center), 9.5, 9.5);
    p.setPen(Qt::NoPen);
    p.setBrush(hand.accent);
    p.drawEllipse(QPointF(42.0, sy_center), 5.5 - press_dip * 1.5, 5.5 - press_dip * 1.5);

    p.restore();
}

void JoyCon2HeroWidget::PaintEdgeReveal(QPainter& p, const QRectF& bounds, bool is_left) {
    const HandColors hand = is_left ? LeftColors() : RightColors();
    const qreal t = std::clamp(turn_progress, 0.0, 1.0);
    const auto leds = CurrentLedLevels(search_cue_active);
    const qreal pulse = CurrentPulsePhase();

    // Scale front (0.55x) and enlarged attachment edge (0.9x) to fit stage height cleanly
    const qreal edge_h = std::min(bounds.height() - 36.0, 224.0);
    const qreal edge_w = edge_h * (84.0 / 560.0);
    const qreal front_h = edge_h * 0.62;
    const qreal front_w = front_h * (200.0 / 560.0);
    const qreal edge_y = bounds.center().y() - edge_h * 0.5 - 4.0;
    const qreal front_y = bounds.center().y() - front_h * 0.5 - 4.0;

    // Position front + enlarged edge + callouts cleanly inside bounds (mirrored for Right hand)
    const qreal cx = bounds.center().x();
    const qreal edge_x = is_left ? (cx - edge_w * 0.5 - 12.0) : (cx - edge_w * 0.5 + 12.0);
    const qreal proj_gap = std::clamp(bounds.width() * 0.095, 38.0, 62.0);
    const qreal front_x = is_left ? (edge_x - proj_gap - front_w) : (edge_x + edge_w + proj_gap);

    const QRectF edge_rect(edge_x, edge_y, edge_w, edge_h);
    const QRectF front_rect(front_x, front_y, front_w, front_h);

    // Hand-coloured radial glow behind the enlarged edge
    QRadialGradient glow(edge_rect.center(), edge_h * 0.68);
    QColor glow_in = hand.accent;
    glow_in.setAlpha(34);
    QColor glow_out = hand.accent;
    glow_out.setAlpha(0);
    glow.setColorAt(0.0, glow_in);
    glow.setColorAt(1.0, glow_out);
    p.fillRect(bounds, glow);

    // Dashed projection lines connecting front rail edge to enlarged attachment face
    const qreal front_rail_x = is_left ? front_rect.right() : front_rect.left();
    const qreal edge_near_x = is_left ? edge_rect.left() : edge_rect.right();
    QPen proj_pen(Spotlight::Color::Stroke(), 1.2, Qt::DashLine);
    proj_pen.setDashPattern({4.0, 5.0});
    p.setPen(proj_pen);
    p.drawLine(QPointF(front_rail_x, front_rect.top() + 4.0),
               QPointF(edge_near_x, edge_rect.top() + 12.0));
    p.drawLine(QPointF(front_rail_x, front_rect.bottom() - 4.0),
               QPointF(edge_near_x, edge_rect.bottom() - 12.0));

    // Draw front Joy-Con beside the enlarged edge so player sees both front and flat inner face
    HeroHandVisual front_vis = is_left ? left_vis : right_vis;
    front_vis.emphasized = true;
    front_vis.is_candidate = false;
    PaintFrontController(p, front_rect, is_left, front_vis, leds, false);

    // Animate turn-to-edge scaleX from 0.25 -> 1.0 on entry
    const qreal edge_scale_x = 0.25 + 0.75 * t;
    p.save();
    p.translate(edge_rect.center());
    p.scale(edge_scale_x, 1.0);
    p.translate(-edge_rect.center());
    PaintAttachmentEdge(p, edge_rect, is_left, leds, pulse, sync_pulse_active);
    p.restore();

    // Callout annotations matching Paper boards 03 & 04
    const auto y_at = [&](qreal svg_y) { return edge_rect.top() + edge_rect.height() * (svg_y / 560.0); };
    const qreal callout_dir = is_left ? 1.0 : -1.0;
    const qreal edge_far_x = is_left ? edge_rect.right() : edge_rect.left();
    const qreal line_start_x = edge_far_x + callout_dir * 8.0;
    const qreal line_end_x = line_start_x + callout_dir * 22.0;

    QFont small_font = font();
    small_font.setPixelSize(11);
    small_font.setWeight(QFont::Medium);
    p.setFont(small_font);

    // Top button label (SL on Left, SR on Right)
    const qreal top_btn_y = y_at(127.0);
    p.setPen(QPen(Spotlight::Color::Stroke(), 1.3));
    p.drawLine(QPointF(line_start_x, top_btn_y), QPointF(line_end_x, top_btn_y));
    p.setPen(Spotlight::Color::TextSecondary());
    const QString top_label = is_left ? QStringLiteral("SL") : QStringLiteral("SR");
    if (is_left) {
        p.drawText(QRectF(line_end_x + 6.0, top_btn_y - 9.0, 34.0, 18.0),
                   Qt::AlignVCenter | Qt::AlignLeft, top_label);
    } else {
        p.drawText(QRectF(line_end_x - 40.0, top_btn_y - 9.0, 34.0, 18.0),
                   Qt::AlignVCenter | Qt::AlignRight, top_label);
    }

    // Bottom button label (SR on Left, SL on Right)
    const qreal bot_btn_y = y_at(431.0);
    p.setPen(QPen(Spotlight::Color::Stroke(), 1.3));
    p.drawLine(QPointF(line_start_x, bot_btn_y), QPointF(line_end_x, bot_btn_y));
    p.setPen(Spotlight::Color::TextSecondary());
    const QString bot_label = is_left ? QStringLiteral("SR") : QStringLiteral("SL");
    if (is_left) {
        p.drawText(QRectF(line_end_x + 6.0, bot_btn_y - 9.0, 34.0, 18.0),
                   Qt::AlignVCenter | Qt::AlignLeft, bot_label);
    } else {
        p.drawText(QRectF(line_end_x - 40.0, bot_btn_y - 9.0, 34.0, 18.0),
                   Qt::AlignVCenter | Qt::AlignRight, bot_label);
    }

    // "Lights" callout on the front-lip side of the enlarged edge
    const qreal lights_y = y_at(264.0);
    const qreal lip_near_x = edge_near_x - callout_dir * 4.0;
    const qreal lip_end_x = lip_near_x - callout_dir * 10.0;
    p.setPen(QPen(Spotlight::Color::Stroke(), 1.3));
    p.drawLine(QPointF(lip_near_x, lights_y), QPointF(lip_end_x, lights_y));
    p.setPen(Spotlight::Color::TextSecondary());
    if (is_left) {
        p.drawText(QRectF(lip_end_x - 46.0, lights_y - 9.0, 42.0, 18.0),
                   Qt::AlignVCenter | Qt::AlignRight, tr("Lights"));
    } else {
        p.drawText(QRectF(lip_end_x + 4.0, lights_y - 9.0, 46.0, 18.0),
                   Qt::AlignVCenter | Qt::AlignLeft, tr("Lights"));
    }

    // High-contrast SYNC pill + "Hold it / until the lights flash" callout
    const qreal sync_y = y_at(324.0);
    p.setPen(QPen(Spotlight::Color::Text(), 1.4));
    p.drawLine(QPointF(line_start_x, sync_y), QPointF(line_end_x, sync_y));

    const qreal pill_w = 48.0;
    const qreal pill_h = 22.0;
    const QRectF pill = is_left
                            ? QRectF(line_end_x + 6.0, sync_y - pill_h * 0.5, pill_w, pill_h)
                            : QRectF(line_end_x - 6.0 - pill_w, sync_y - pill_h * 0.5, pill_w,
                                     pill_h);
    const bool is_dark = !Spotlight::IsLight();
    p.setPen(Qt::NoPen);
    p.setBrush(is_dark ? QColor(0xFA, 0xF9, 0xFC) : HardwareBlack);
    p.drawRoundedRect(pill, 6.0, 6.0);
    QFont pill_font = font();
    pill_font.setPixelSize(11);
    pill_font.setWeight(QFont::Bold);
    p.setFont(pill_font);
    p.setPen(is_dark ? HardwareBlack : QColor(0xFA, 0xF9, 0xFC));
    p.drawText(pill, Qt::AlignCenter, QStringLiteral("SYNC"));

    QFont cue_bold = font();
    cue_bold.setPixelSize(11);
    cue_bold.setWeight(QFont::DemiBold);
    QFont cue_sub = font();
    cue_sub.setPixelSize(10);
    const QString cue_line1 = sync_pulse_active ? tr("Hold it") : tr("Check lights");
    const QString cue_line2 =
        sync_pulse_active ? tr("until the lights flash") : tr("flashing in your hand");
    if (is_left) {
        const qreal tx = pill.right() + 8.0;
        const qreal tw = std::max(80.0, bounds.right() - tx - 8.0);
        p.setFont(cue_bold);
        p.setPen(Spotlight::Color::Text());
        p.drawText(QRectF(tx, sync_y - 13.0, tw, 15.0), Qt::AlignVCenter | Qt::AlignLeft,
                   cue_line1);
        p.setFont(cue_sub);
        p.setPen(Spotlight::Color::TextSecondary());
        p.drawText(QRectF(tx, sync_y + 1.0, tw, 15.0), Qt::AlignVCenter | Qt::AlignLeft, cue_line2);
    } else {
        const qreal tw = std::max(80.0, pill.left() - bounds.left() - 16.0);
        const qreal tx = pill.left() - 8.0 - tw;
        p.setFont(cue_bold);
        p.setPen(Spotlight::Color::Text());
        p.drawText(QRectF(tx, sync_y - 13.0, tw, 15.0), Qt::AlignVCenter | Qt::AlignRight,
                   cue_line1);
        p.setFont(cue_sub);
        p.setPen(Spotlight::Color::TextSecondary());
        p.drawText(QRectF(tx, sync_y + 1.0, tw, 15.0), Qt::AlignVCenter | Qt::AlignRight,
                   cue_line2);
    }

    // Bottom caption
    QFont cap_font = font();
    cap_font.setPixelSize(11);
    p.setFont(cap_font);
    p.setPen(Spotlight::Color::TextMuted());
    p.drawText(QRectF(bounds.left() + 14.0, bounds.bottom() - 22.0, bounds.width() - 28.0, 16.0),
               Qt::AlignLeft | Qt::AlignVCenter,
               is_left ? tr("Left Joy-Con 2 · flat inner edge")
                       : tr("Right Joy-Con 2 · flat inner edge"));
}

void JoyCon2HeroWidget::PaintSideways(QPainter& p, const QRectF& bounds, bool is_left) {
    const HeroHandVisual& vis = is_left ? left_vis : right_vis;
    const HandColors hand = is_left ? LeftColors() : RightColors();

    // Horizontal Joy-Con 2 with coloured rail on TOP and SL/SR along the top edge
    const qreal w = std::min(bounds.width() - 120.0, 312.0);
    const qreal h = w * (200.0 / 560.0);
    const QRectF body_rect(bounds.center().x() - w * 0.5, bounds.center().y() - h * 0.5 - 2.0, w, h);

    // Subtle radial glow
    QRadialGradient glow(body_rect.center(), w * 0.55);
    QColor g_in = hand.accent;
    g_in.setAlpha(30);
    QColor g_out = hand.accent;
    g_out.setAlpha(0);
    glow.setColorAt(0.0, g_in);
    glow.setColorAt(1.0, g_out);
    p.fillRect(bounds, glow);

    const bool sl_down =
        BitPressed(vis.buttons_mask, is_left ? Button::SL_L : Button::SL_R);
    const bool sr_down =
        BitPressed(vis.buttons_mask, is_left ? Button::SR_L : Button::SR_R);

    // Rotate the 200x560 front vector 90 deg so the coloured inner rail sits on TOP!
    // Left inner rail is at x=182..200 -> rotating -90 deg puts it at the top edge.
    // Right inner rail is at x=0..18 -> rotating +90 deg puts it at the top edge.
    p.save();
    p.translate(body_rect.center());
    p.rotate(is_left ? -90.0 : 90.0);
    const QRectF upright(-h * 0.5, -w * 0.5, h, w);
    const std::array<qreal, 4> leds{1.0, 0.0, 0.0, 0.0};
    PaintFrontController(p, upright, is_left, vis, leds, false);
    p.restore();

    // SL and SR top bumper pills aligned over the coloured top rail
    const qreal btn_w = w * 0.24;
    const qreal btn_h = 18.0;
    const QRectF left_top_btn(body_rect.left() + w * 0.14, body_rect.top() - btn_h - 4.0, btn_w,
                              btn_h);
    const QRectF right_top_btn(body_rect.right() - w * 0.14 - btn_w, body_rect.top() - btn_h - 4.0,
                               btn_w, btn_h);
    const auto draw_sl_sr = [&](const QRectF& r, const QString& label, bool down) {
        p.setPen(QPen(down ? hand.accent : Spotlight::Color::Stroke(), 1.3));
        p.setBrush(down ? hand.accent : Spotlight::Color::Control());
        p.drawRoundedRect(r, 6.0, 6.0);
        QFont bf = font();
        bf.setPixelSize(10);
        bf.setWeight(QFont::Bold);
        p.setFont(bf);
        p.setPen(down ? HardwareBlack : Spotlight::Color::Text());
        p.drawText(r, Qt::AlignCenter, label);
    };
    draw_sl_sr(left_top_btn, QStringLiteral("SL"), sl_down);
    draw_sl_sr(right_top_btn, QStringLiteral("SR"), sr_down);

    QFont cap = font();
    cap.setPixelSize(11);
    cap.setWeight(QFont::Medium);
    p.setFont(cap);
    p.setPen(Spotlight::Color::TextSecondary());
    p.drawText(QRectF(bounds.left() + 12.0, body_rect.bottom() + 14.0, bounds.width() - 24.0, 18.0),
               Qt::AlignCenter, tr("SL and SR on top, rail facing you"));
}

// -----------------------------------------------------------------------------
// JoyCon2TiltDial (semicircular gauge matching Paper board 07)
// -----------------------------------------------------------------------------

JoyCon2TiltDial::JoyCon2TiltDial(InputCommon::Switch2::JoyCon2Side side_, QWidget* parent)
    : QWidget(parent), side{side_} {
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
}

void JoyCon2TiltDial::SetMotionState(InputCommon::JoyCon2MotionStatus status, f32 roll, f32 pitch,
                                     f32 prog, bool global_enabled) {
    motion_status = status;
    roll_deg = roll;
    pitch_deg = pitch;
    progress = std::clamp(prog, 0.0f, 1.0f);
    global_motion_enabled = global_enabled;
    update();
}

QSize JoyCon2TiltDial::sizeHint() const {
    return {68, 46};
}

QSize JoyCon2TiltDial::minimumSizeHint() const {
    return {64, 42};
}

void JoyCon2TiltDial::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const bool unavailable = !global_motion_enabled ||
                             motion_status == InputCommon::JoyCon2MotionStatus::ButtonsOnly ||
                             motion_status == InputCommon::JoyCon2MotionStatus::Unavailable;
    const bool verified =
        global_motion_enabled && motion_status == InputCommon::JoyCon2MotionStatus::Verified;
    const bool live =
        global_motion_enabled && motion_status == InputCommon::JoyCon2MotionStatus::Live;

    const QColor hand_accent = side == InputCommon::Switch2::JoyCon2Side::Left
                                   ? LeftColors().accent
                                   : RightColors().accent;
    const QColor active_color = verified      ? Spotlight::Color::Success()
                                : unavailable ? Spotlight::Color::Warning()
                                : live        ? hand_accent
                                              : Spotlight::Color::TextMuted();

    const qreal cx = width() * 0.5;
    const qreal cy = height() - 7.0;
    const qreal r = std::min(width() * 0.42, height() - 12.0);
    const QRectF arc_rect(cx - r, cy - r, r * 2.0, r * 2.0);

    // Semicircular track
    p.setPen(QPen(Spotlight::Color::Stroke(), 3.5, Qt::SolidLine, Qt::RoundCap));
    p.setBrush(Qt::NoBrush);
    p.drawArc(arc_rect, 15 * 16, 150 * 16);

    // Progress arc when live or verified
    if (verified || (live && progress > 0.02f)) {
        const qreal span = verified ? 150.0 : 150.0 * static_cast<qreal>(progress);
        p.setPen(QPen(active_color, 3.5, Qt::SolidLine, Qt::RoundCap));
        p.drawArc(arc_rect, static_cast<int>((90.0 - span * 0.5) * 16.0),
                  static_cast<int>(span * 16.0));
    }

    // Center tick
    p.setPen(QPen(Spotlight::Color::TextMuted(), 1.5, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(QPointF(cx, cy - r - 2.0), QPointF(cx, cy - r + 4.0));

    // Pivoting needle tracking real decoded roll angle
    const qreal clamped_roll = std::clamp(static_cast<qreal>(roll_deg), -65.0, 65.0);
    const qreal angle_deg = unavailable ? 0.0 : clamped_roll;
    p.save();
    p.translate(cx, cy);
    p.rotate(angle_deg);
    p.setPen(QPen(active_color, 2.4, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(QPointF(0.0, 0.0), QPointF(0.0, -(r - 4.0)));
    p.restore();

    // Pivot dot
    p.setPen(Qt::NoPen);
    p.setBrush(active_color);
    p.drawEllipse(QPointF(cx, cy), 3.6, 3.6);
}

} // namespace JoyCon2UI
