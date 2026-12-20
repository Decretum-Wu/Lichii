// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>

#include <QEasingCurve>
#include <QPainter>
#include <QPainterPath>
#include <QPen>

#include "input_common/helpers/switch2_protocol.h"
#include "lichii/configuration/joycon2_artwork.h"
#include "lichii/spotlight/theme.h"

namespace JoyCon2UI {

namespace {

using InputCommon::JoyCon2HandStatus;
using InputCommon::JoyCon2MotionStatus;
namespace Btn = InputCommon::Switch2;

QColor LeftTint() {
    return Spotlight::IsLight() ? QColor(0x1f, 0x6f, 0xe5) : QColor(0x3a, 0x9b, 0xff);
}

QColor RightTint() {
    return Spotlight::IsLight() ? QColor(0xd9, 0x3b, 0x48) : QColor(0xff, 0x5c, 0x6c);
}

QColor ShellFill(bool is_connected, bool is_candidate) {
    if (Spotlight::IsLight()) {
        if (is_connected || is_candidate) {
            return QColor(0x2c, 0x2f, 0x3b);
        }
        return QColor(0x46, 0x48, 0x56);
    }
    if (is_connected || is_candidate) {
        return QColor(0x2a, 0x2d, 0x3a);
    }
    return QColor(0x21, 0x23, 0x2d);
}

QColor ShellInner() {
    return Spotlight::IsLight() ? QColor(0x21, 0x23, 0x2d) : QColor(0x1b, 0x1d, 0x26);
}

QColor ButtonFill(bool pressed, const QColor& active_accent) {
    if (pressed) {
        return active_accent;
    }
    return QColor(0x16, 0x18, 0x20);
}

QPainterPath RoundedJoyConBody(const QRectF& r, bool is_left) {
    // Classic Joy-Con 2 silhouette: large outer corner radius on top/bottom, tight inner rail edge.
    const qreal outer = r.width() * 0.44;
    const qreal inner = r.width() * 0.08;
    const qreal tl = is_left ? outer : inner;
    const qreal bl = is_left ? outer : inner;
    const qreal tr = is_left ? inner : outer;
    const qreal br = is_left ? inner : outer;

    QPainterPath path;
    path.moveTo(r.left() + tl, r.top());
    path.lineTo(r.right() - tr, r.top());
    path.quadTo(r.right(), r.top(), r.right(), r.top() + tr);
    path.lineTo(r.right(), r.bottom() - br);
    path.quadTo(r.right(), r.bottom(), r.right() - br, r.bottom());
    path.lineTo(r.left() + bl, r.bottom());
    path.quadTo(r.left(), r.bottom(), r.left(), r.bottom() - bl);
    path.lineTo(r.left(), r.top() + tl);
    path.quadTo(r.left(), r.top(), r.left() + tl, r.top());
    path.closeSubpath();
    return path;
}

void DrawLabeledCircleButton(QPainter& p, const QPointF& center, qreal radius, const QString& text,
                             bool pressed, const QColor& accent) {
    p.setPen(QPen(pressed ? accent.lighter(135) : QColor(0xff, 0xff, 0xff, 0x22), 1.0));
    p.setBrush(ButtonFill(pressed, accent));
    p.drawEllipse(center, radius, radius);
    if (!text.isEmpty()) {
        QFont f = p.font();
        f.setPixelSize(std::max(7, static_cast<int>(std::round(radius * 1.1))));
        f.setWeight(QFont::DemiBold);
        p.setFont(f);
        p.setPen(pressed ? QColor(0xff, 0xff, 0xff) : QColor(0xff, 0xff, 0xff, 0xaa));
        p.drawText(QRectF(center.x() - radius, center.y() - radius, radius * 2.0, radius * 2.0),
                   Qt::AlignCenter, text);
    }
}

void DrawStick(QPainter& p, const QPointF& center, qreal outer_r, f32 sx, f32 sy, bool clicked,
               const QColor& collar_tint, const QColor& active_accent) {
    // Switch 2 signature tinted under-stick collar
    p.setPen(Qt::NoPen);
    p.setBrush(Spotlight::Color::WithAlpha(collar_tint, 0xc8));
    p.drawEllipse(center, outer_r * 1.08, outer_r * 1.08);

    // Recessed well
    p.setBrush(QColor(0x11, 0x13, 0x19));
    p.drawEllipse(center, outer_r * 0.94, outer_r * 0.94);

    // Thumbstick cap displaced by real live stick input
    const qreal travel = outer_r * 0.34;
    const QPointF cap(center.x() + std::clamp(static_cast<qreal>(sx), -1.0, 1.0) * travel,
                      center.y() - std::clamp(static_cast<qreal>(sy), -1.0, 1.0) * travel);
    const bool moved = (sx * sx + sy * sy) > 0.04f;
    p.setPen(QPen(clicked || moved ? active_accent : QColor(0xff, 0xff, 0xff, 0x30),
                  clicked || moved ? 1.8 : 1.1));
    p.setBrush(clicked ? active_accent.darker(135) : QColor(0x28, 0x2b, 0x36));
    p.drawEllipse(cap, outer_r * 0.78, outer_r * 0.78);

    p.setPen(QPen(QColor(0xff, 0xff, 0xff, 0x1c), 1.0));
    p.setBrush(QColor(0x1d, 0x20, 0x2a));
    p.drawEllipse(cap, outer_r * 0.56, outer_r * 0.56);
}

} // namespace

JoyCon2HeroWidget::JoyCon2HeroWidget(QWidget* parent) : QWidget(parent) {
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setMinimumHeight(210);
    clock.start();

    turn_anim.setDuration(240);
    turn_anim.setEasingCurve(QEasingCurve::OutCubic);
    connect(&turn_anim, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
        turn_progress = value.toReal();
        update();
    });

    frame_timer.setInterval(33);
    connect(&frame_timer, &QTimer::timeout, this, [this] { update(); });
}

void JoyCon2HeroWidget::SetPose(HeroPose pose, bool animate) {
    if (current_pose == pose) {
        return;
    }
    current_pose = pose;
    if (animate && !reduced_motion &&
        (pose == HeroPose::EdgeLeft || pose == HeroPose::EdgeRight)) {
        turn_anim.stop();
        turn_progress = 0.0;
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

void JoyCon2HeroWidget::SetReducedMotion(bool reduced) {
    reduced_motion = reduced;
    UpdateAnimationTimer();
    update();
}

void JoyCon2HeroWidget::SetAnimationPhaseForTest(qreal led_step_index, qreal pulse_phase) {
    use_fixed_phase = true;
    fixed_led_step = led_step_index;
    fixed_pulse_phase = pulse_phase;
    frame_timer.stop();
    update();
}

void JoyCon2HeroWidget::UpdateAnimationTimer() {
    const bool needs_loop =
        isVisible() && search_cue_active && !reduced_motion && !use_fixed_phase &&
        (current_pose == HeroPose::EdgeLeft || current_pose == HeroPose::EdgeRight);
    if (needs_loop) {
        if (!frame_timer.isActive()) {
            frame_timer.start();
        }
    } else {
        frame_timer.stop();
    }
}

void JoyCon2HeroWidget::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    UpdateAnimationTimer();
}

void JoyCon2HeroWidget::hideEvent(QHideEvent* event) {
    frame_timer.stop();
    QWidget::hideEvent(event);
}

QSize JoyCon2HeroWidget::sizeHint() const {
    return {440, 226};
}

QSize JoyCon2HeroWidget::minimumSizeHint() const {
    return {280, 200};
}

void JoyCon2HeroWidget::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const QRectF bounds = rect().adjusted(8, 6, -8, -6);

    // Subtle Spotlight stage card backdrop
    p.setPen(QPen(Spotlight::Color::StrokeSubtle(), 1.0));
    p.setBrush(Spotlight::Color::FillFaint());
    p.drawRoundedRect(bounds, 16, 16);

    switch (current_pose) {
    case HeroPose::FrontPair:
        PaintFrontPair(p, bounds);
        break;
    case HeroPose::EdgeLeft:
        PaintEdgeReveal(p, bounds, true);
        break;
    case HeroPose::EdgeRight:
        PaintEdgeReveal(p, bounds, false);
        break;
    case HeroPose::SidewaysLeft:
        PaintSideways(p, bounds, true);
        break;
    case HeroPose::SidewaysRight:
        PaintSideways(p, bounds, false);
        break;
    }
}

void JoyCon2HeroWidget::PaintFrontPair(QPainter& p, const QRectF& bounds) {
    const qreal h = std::min(bounds.height() - 44.0, 172.0);
    const qreal w = h * (112.0 / 274.0);
    const qreal gap = std::max(36.0, w * 0.64);
    const qreal total_w = w * 2.0 + gap;
    const qreal x0 = bounds.center().x() - total_w * 0.5;
    const qreal y0 = bounds.center().y() - h * 0.5 - 4.0;

    PaintFrontController(p, QRectF(x0, y0, w, h), true, left_vis);
    PaintFrontController(p, QRectF(x0 + w + gap, y0, w, h), false, right_vis);
}

void JoyCon2HeroWidget::PaintFrontController(QPainter& p, const QRectF& r, bool is_left,
                                             const HeroHandVisual& vis) {
    p.save();
    const bool is_connected = vis.status == JoyCon2HandStatus::Connected ||
                              vis.status == JoyCon2HandStatus::Configuring;
    const bool is_error = vis.status == JoyCon2HandStatus::Error;
    const QColor side_tint = is_left ? LeftTint() : RightTint();
    const QColor active_accent = Spotlight::Color::Accent();

    const qreal opacity =
        (is_connected || vis.is_candidate || vis.emphasized) ? 1.0 : 0.42;
    p.setOpacity(opacity);

    // Shoulder trigger highlight (L/ZL or R/ZR)
    const bool shoulder_pressed =
        is_left ? ((vis.buttons_mask & (Btn::Button::L | Btn::Button::ZL)) != 0)
                : ((vis.buttons_mask & (Btn::Button::R | Btn::Button::ZR)) != 0);
    const QRectF shoulder(is_left ? r.left() + r.width() * 0.08 : r.right() - r.width() * 0.64,
                          r.top() - 4.0, r.width() * 0.56, r.height() * 0.085);
    p.setPen(Qt::NoPen);
    p.setBrush(shoulder_pressed ? active_accent : QColor(0x18, 0x1a, 0x22));
    p.drawRoundedRect(shoulder, 5, 5);

    // Soft glow behind candidate or connected controller
    if (vis.is_candidate || is_connected || is_error) {
        const QColor glow_color = is_error        ? Spotlight::Color::Warning()
                                  : vis.is_candidate ? active_accent
                                                     : side_tint;
        p.setPen(Qt::NoPen);
        p.setBrush(Spotlight::Color::WithAlpha(glow_color, 0x26));
        p.drawRoundedRect(r.adjusted(-5, -5, 5, 5), r.width() * 0.48, r.width() * 0.48);
    }

    // Main Joy-Con 2 shell
    const QPainterPath body = RoundedJoyConBody(r, is_left);
    p.setPen(QPen(vis.is_candidate ? active_accent
                  : is_error       ? Spotlight::Color::Warning()
                  : is_connected   ? Spotlight::Color::WithAlpha(side_tint, 0xc8)
                                   : QColor(0xff, 0xff, 0xff, 0x24),
                  vis.is_candidate || is_connected ? 1.8 : 1.1));
    p.setBrush(ShellFill(is_connected, vis.is_candidate));
    p.drawPath(body);

    // Switch 2 colored magnetic rail lip strip on inner edge
    const qreal lip_w = std::max(3.5, r.width() * 0.068);
    const QRectF lip(is_left ? r.right() - lip_w : r.left(), r.top() + r.height() * 0.08, lip_w,
                     r.height() * 0.84);
    p.setPen(Qt::NoPen);
    p.setBrush(Spotlight::Color::WithAlpha(side_tint, is_connected ? 0xe0 : 0x80));
    p.drawRoundedRect(lip, 2, 2);

    const qreal cx = r.center().x() + (is_left ? -r.width() * 0.02 : r.width() * 0.02);
    const qreal stick_r = r.width() * 0.22;
    const qreal btn_r = r.width() * 0.095;
    const qreal dpad_spread = r.width() * 0.23;

    if (is_left) {
        // Minus pill
        const bool minus_p = (vis.buttons_mask & Btn::Button::Minus) != 0;
        p.setPen(Qt::NoPen);
        p.setBrush(ButtonFill(minus_p, active_accent));
        p.drawRoundedRect(
            QRectF(r.right() - r.width() * 0.34, r.top() + r.height() * 0.09, r.width() * 0.20, 4.0),
            2, 2);

        // Left stick (upper)
        const bool ls_p = (vis.buttons_mask & Btn::Button::LeftStick) != 0;
        DrawStick(p, QPointF(cx, r.top() + r.height() * 0.285), stick_r, vis.stick_x, vis.stick_y,
                  ls_p, side_tint, active_accent);

        // D-pad buttons (lower)
        const QPointF dcenter(cx, r.top() + r.height() * 0.56);
        DrawLabeledCircleButton(p, dcenter + QPointF(0, -dpad_spread), btn_r, QStringLiteral("▲"),
                                (vis.buttons_mask & Btn::Button::Up) != 0, active_accent);
        DrawLabeledCircleButton(p, dcenter + QPointF(0, dpad_spread), btn_r, QStringLiteral("▼"),
                                (vis.buttons_mask & Btn::Button::Down) != 0, active_accent);
        DrawLabeledCircleButton(p, dcenter + QPointF(-dpad_spread, 0), btn_r, QStringLiteral("◀"),
                                (vis.buttons_mask & Btn::Button::Left) != 0, active_accent);
        DrawLabeledCircleButton(p, dcenter + QPointF(dpad_spread, 0), btn_r, QStringLiteral("▶"),
                                (vis.buttons_mask & Btn::Button::Right) != 0, active_accent);

        // Square Capture button
        const bool cap_p = (vis.buttons_mask & Btn::Button::Capture) != 0;
        const qreal cap_s = r.width() * 0.16;
        p.setPen(QPen(cap_p ? active_accent : QColor(0xff, 0xff, 0xff, 0x24), 1.0));
        p.setBrush(ButtonFill(cap_p, active_accent));
        p.drawRoundedRect(QRectF(r.right() - r.width() * 0.36, r.top() + r.height() * 0.75, cap_s, cap_s),
                          2.5, 2.5);
    } else {
        // Plus cross
        const bool plus_p = (vis.buttons_mask & Btn::Button::Plus) != 0;
        const QPointF pc(r.left() + r.width() * 0.24, r.top() + r.height() * 0.105);
        p.setPen(Qt::NoPen);
        p.setBrush(ButtonFill(plus_p, active_accent));
        p.drawRoundedRect(QRectF(pc.x() - 6.0, pc.y() - 2.0, 12.0, 4.0), 1.5, 1.5);
        p.drawRoundedRect(QRectF(pc.x() - 2.0, pc.y() - 6.0, 4.0, 12.0), 1.5, 1.5);

        // ABXY buttons (upper)
        const QPointF bcenter(cx, r.top() + r.height() * 0.285);
        DrawLabeledCircleButton(p, bcenter + QPointF(0, -dpad_spread), btn_r, QStringLiteral("X"),
                                (vis.buttons_mask & Btn::Button::X) != 0, active_accent);
        DrawLabeledCircleButton(p, bcenter + QPointF(0, dpad_spread), btn_r, QStringLiteral("B"),
                                (vis.buttons_mask & Btn::Button::B) != 0, active_accent);
        DrawLabeledCircleButton(p, bcenter + QPointF(-dpad_spread, 0), btn_r, QStringLiteral("Y"),
                                (vis.buttons_mask & Btn::Button::Y) != 0, active_accent);
        DrawLabeledCircleButton(p, bcenter + QPointF(dpad_spread, 0), btn_r, QStringLiteral("A"),
                                (vis.buttons_mask & Btn::Button::A) != 0, active_accent);

        // Right stick (lower)
        const bool rs_p = (vis.buttons_mask & Btn::Button::RightStick) != 0;
        DrawStick(p, QPointF(cx, r.top() + r.height() * 0.56), stick_r, vis.stick_x, vis.stick_y,
                  rs_p, side_tint, active_accent);

        // Home round button + Switch 2 square C button
        const bool home_p = (vis.buttons_mask & Btn::Button::Home) != 0;
        const bool c_p = (vis.buttons_mask & Btn::Button::C) != 0;
        const qreal hs = r.width() * 0.085;
        DrawLabeledCircleButton(p, QPointF(r.left() + r.width() * 0.28, r.top() + r.height() * 0.74),
                                hs, QString{}, home_p, active_accent);
        const qreal cs = r.width() * 0.16;
        const QRectF c_rect(r.left() + r.width() * 0.20, r.top() + r.height() * 0.82, cs, cs);
        p.setPen(QPen(c_p ? active_accent : QColor(0xff, 0xff, 0xff, 0x24), 1.0));
        p.setBrush(ButtonFill(c_p, active_accent));
        p.drawRoundedRect(c_rect, 2.5, 2.5);
        QFont cf = p.font();
        cf.setPixelSize(std::max(7, static_cast<int>(std::round(cs * 0.72))));
        cf.setWeight(QFont::DemiBold);
        p.setFont(cf);
        p.setPen(c_p ? QColor(0xff, 0xff, 0xff) : QColor(0xff, 0xff, 0xff, 0xaa));
        p.drawText(c_rect, Qt::AlignCenter, QStringLiteral("C"));
    }

    // Quiet L / R badge below shell
    QFont label_font = p.font();
    label_font.setPixelSize(11);
    label_font.setWeight(QFont::DemiBold);
    p.setFont(label_font);
    p.setPen(is_connected ? Spotlight::Color::Success() : Spotlight::Color::TextMuted());
    p.drawText(QRectF(r.left() - 12, r.bottom() + 4, r.width() + 24, 16), Qt::AlignCenter,
               is_left ? tr("Left") : tr("Right"));

    p.restore();
}

void JoyCon2HeroWidget::PaintEdgeReveal(QPainter& p, const QRectF& bounds, bool is_left) {
    // Smooth horizontal foreshortening turn from front shell into inner magnetic rail edge.
    const qreal t = std::clamp(turn_progress, 0.0, 1.0);
    const QColor side_tint = is_left ? LeftTint() : RightTint();
    const QColor accent = Spotlight::Color::Accent();
    const HeroHandVisual& active_vis = is_left ? left_vis : right_vis;
    const HeroHandVisual& other_vis = is_left ? right_vis : left_vis;

    // Ghosted companion silhouette on the opposite side so context stays anchored
    const qreal h = std::min(bounds.height() - 28.0, 188.0);
    const qreal ghost_w = h * (112.0 / 274.0) * 0.88;
    const QRectF ghost_rect(
        is_left ? bounds.center().x() + 68.0 : bounds.center().x() - 68.0 - ghost_w,
        bounds.center().y() - h * 0.44, ghost_w, h * 0.88);
    HeroHandVisual ghost = other_vis;
    ghost.emphasized = false;
    PaintFrontController(p, ghost_rect, !is_left, ghost);

    // Focused inner rail edge body
    const qreal rail_w = std::max(34.0, h * (56.0 / 284.0) * (0.65 + 0.35 * t));
    const qreal cx = bounds.center().x() + (is_left ? -38.0 : 38.0);
    const QRectF rail(cx - rail_w * 0.5, bounds.center().y() - h * 0.5, rail_w, h);

    p.save();
    // Subtle outer glow
    p.setPen(Qt::NoPen);
    p.setBrush(Spotlight::Color::WithAlpha(side_tint, 0x26));
    p.drawRoundedRect(rail.adjusted(-6, -6, 6, 6), 14, 14);

    // Colored Switch 2 rail shell
    p.setPen(QPen(Spotlight::Color::WithAlpha(side_tint, 0xd8), 1.6));
    p.setBrush(ShellInner());
    p.drawRoundedRect(rail, 10, 10);

    // Magnetic lip rim highlight
    const QRectF inner_channel = rail.adjusted(4, 6, -4, -6);
    p.setPen(QPen(Spotlight::Color::WithAlpha(side_tint, 0x66), 1.0));
    p.setBrush(QColor(0x13, 0x15, 0x1c));
    p.drawRoundedRect(inner_channel, 7, 7);

    // SL and SR edge buttons
    const bool sl_pressed =
        (active_vis.buttons_mask & (is_left ? Btn::Button::SL_L : Btn::Button::SL_R)) != 0;
    const bool sr_pressed =
        (active_vis.buttons_mask & (is_left ? Btn::Button::SR_L : Btn::Button::SR_R)) != 0;
    const qreal side_btn_h = h * 0.16;
    const QRectF sl_rect(inner_channel.left() + 3, inner_channel.top() + h * 0.10,
                         inner_channel.width() - 6, side_btn_h);
    const QRectF sr_rect(inner_channel.left() + 3, inner_channel.bottom() - h * 0.10 - side_btn_h,
                         inner_channel.width() - 6, side_btn_h);
    p.setPen(QPen(QColor(0xff, 0xff, 0xff, 0x26), 1.0));
    p.setBrush(ButtonFill(sl_pressed, accent));
    p.drawRoundedRect(sl_rect, 4, 4);
    p.setBrush(ButtonFill(sr_pressed, accent));
    p.drawRoundedRect(sr_rect, 4, 4);

    // 4-dot player LED lip (120 ms per-LED ping-pong sweep while searching)
    const qreal led_y0 = rail.center().y() - 28.0;
    const qreal led_step_px = 9.0;
    qreal active_led = -1.0;
    if (search_cue_active) {
        if (use_fixed_phase) {
            active_led = fixed_led_step;
        } else if (reduced_motion) {
            active_led = 1.5;
        } else {
            // 6-step ping-pong (0,1,2,3,2,1) at 120 ms per step
            constexpr std::array<int, 6> seq{0, 1, 2, 3, 2, 1};
            const qint64 step = (clock.elapsed() / 120) % static_cast<qint64>(seq.size());
            active_led = static_cast<qreal>(seq[static_cast<std::size_t>(step)]);
        }
    }
    for (int i = 0; i < 4; ++i) {
        const QPointF dot(rail.center().x(), led_y0 + i * led_step_px);
        const bool lit =
            search_cue_active &&
            (reduced_motion ? true : std::abs(static_cast<qreal>(i) - active_led) < 0.6);
        if (lit) {
            p.setPen(Qt::NoPen);
            p.setBrush(Spotlight::Color::WithAlpha(Spotlight::Color::Success(), 0x55));
            p.drawEllipse(dot, 5.2, 5.2);
            p.setBrush(Spotlight::Color::Success());
            p.drawEllipse(dot, 2.4, 2.4);
        } else {
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0xff, 0xff, 0xff, 0x26));
            p.drawEllipse(dot, 2.1, 2.1);
        }
    }

    // Recessed round SYNC button + 1200 ms expanding radial ring pulse
    const QPointF sync_center(rail.center().x(), rail.center().y() + 24.0);
    if (search_cue_active) {
        qreal pulse = 0.35;
        if (use_fixed_phase) {
            pulse = std::clamp(fixed_pulse_phase, 0.0, 1.0);
        } else if (!reduced_motion) {
            pulse = static_cast<qreal>(clock.elapsed() % 1200) / 1200.0;
        }
        const qreal ring_r = 7.0 + pulse * 17.0;
        const int ring_alpha =
            reduced_motion ? 0xa0 : static_cast<int>(std::round((1.0 - pulse) * 210.0));
        p.setPen(QPen(Spotlight::Color::WithAlpha(accent, std::clamp(ring_alpha, 0, 255)), 2.0));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(sync_center, ring_r, ring_r);
    }

    p.setPen(QPen(accent, 1.6));
    p.setBrush(QColor(0x1f, 0x22, 0x2c));
    p.drawEllipse(sync_center, 5.8, 5.8);
    p.setPen(Qt::NoPen);
    p.setBrush(accent);
    p.drawEllipse(sync_center, 2.2, 2.2);

    // Crisp SYNC callout tag with leader line
    const qreal tag_w = 56.0;
    const qreal tag_h = 22.0;
    const qreal tag_x = is_left ? rail.left() - tag_w - 22.0 : rail.right() + 22.0;
    const QRectF tag_rect(tag_x, sync_center.y() - tag_h * 0.5, tag_w, tag_h);
    p.setPen(QPen(Spotlight::Color::WithAlpha(accent, 0xc0), 1.4));
    p.drawLine(QPointF(is_left ? tag_rect.right() : tag_rect.left(), sync_center.y()),
               QPointF(is_left ? sync_center.x() - 7.0 : sync_center.x() + 7.0, sync_center.y()));
    p.setBrush(Spotlight::Color::AccentSoft());
    p.drawRoundedRect(tag_rect, 11, 11);
    QFont tf = p.font();
    tf.setPixelSize(11);
    tf.setWeight(QFont::DemiBold);
    p.setFont(tf);
    p.setPen(accent);
    p.drawText(tag_rect, Qt::AlignCenter, QStringLiteral("SYNC"));

    p.restore();
}

void JoyCon2HeroWidget::PaintSideways(QPainter& p, const QRectF& bounds, bool is_left) {
    const HeroHandVisual& vis = is_left ? left_vis : right_vis;
    const QColor side_tint = is_left ? LeftTint() : RightTint();
    const QColor accent = Spotlight::Color::Accent();
    const bool sl_pressed =
        (vis.buttons_mask & (is_left ? Btn::Button::SL_L : Btn::Button::SL_R)) != 0;
    const bool sr_pressed =
        (vis.buttons_mask & (is_left ? Btn::Button::SR_L : Btn::Button::SR_R)) != 0;

    const qreal w = std::min(bounds.width() - 80.0, 236.0);
    const qreal h = w * (104.0 / 264.0);
    const QRectF body(bounds.center().x() - w * 0.5, bounds.center().y() - h * 0.5 + 8.0, w, h);

    p.save();
    // Top rail SL / SR shoulder pills
    const QRectF sl_rect(body.left() + w * 0.14, body.top() - 9.0, w * 0.22, 9.0);
    const QRectF sr_rect(body.right() - w * 0.36, body.top() - 9.0, w * 0.22, 9.0);
    p.setPen(QPen(sl_pressed ? accent : Spotlight::Color::Stroke(), 1.2));
    p.setBrush(ButtonFill(sl_pressed, accent));
    p.drawRoundedRect(sl_rect, 4, 4);
    p.setPen(QPen(sr_pressed ? accent : Spotlight::Color::Stroke(), 1.2));
    p.setBrush(ButtonFill(sr_pressed, accent));
    p.drawRoundedRect(sr_rect, 4, 4);

    QFont tag_font = p.font();
    tag_font.setPixelSize(11);
    tag_font.setWeight(QFont::DemiBold);
    p.setFont(tag_font);
    p.setPen(sl_pressed ? accent : Spotlight::Color::TextSecondary());
    p.drawText(QRectF(sl_rect.left(), sl_rect.top() - 18, sl_rect.width(), 16), Qt::AlignCenter,
               QStringLiteral("SL"));
    p.setPen(sr_pressed ? accent : Spotlight::Color::TextSecondary());
    p.drawText(QRectF(sr_rect.left(), sr_rect.top() - 18, sr_rect.width(), 16), Qt::AlignCenter,
               QStringLiteral("SR"));

    // Horizontal shell body
    p.setPen(QPen(Spotlight::Color::WithAlpha(side_tint, 0xd0), 1.8));
    p.setBrush(ShellFill(true, false));
    p.drawRoundedRect(body, h * 0.44, h * 0.44);

    // Stick + 4-button cluster rotated horizontally
    const qreal stick_r = h * 0.24;
    DrawStick(p, QPointF(body.left() + w * 0.27, body.center().y()), stick_r, vis.stick_x,
              vis.stick_y, false, side_tint, accent);

    const QPointF bcenter(body.right() - w * 0.27, body.center().y());
    const qreal spread = h * 0.24;
    const qreal br = h * 0.105;
    DrawLabeledCircleButton(p, bcenter + QPointF(0, -spread), br, {}, false, accent);
    DrawLabeledCircleButton(p, bcenter + QPointF(0, spread), br, {}, false, accent);
    DrawLabeledCircleButton(p, bcenter + QPointF(-spread, 0), br, {}, false, accent);
    DrawLabeledCircleButton(p, bcenter + QPointF(spread, 0), br, {}, false, accent);

    p.setPen(Spotlight::Color::TextMuted());
    p.drawText(QRectF(body.left(), body.bottom() + 8, body.width(), 18), Qt::AlignCenter,
               is_left ? tr("Left Joy-Con 2 · Sideways") : tr("Right Joy-Con 2 · Sideways"));
    p.restore();
}

// -----------------------------------------------------------------------------
// JoyCon2TiltDial
// -----------------------------------------------------------------------------

JoyCon2TiltDial::JoyCon2TiltDial(InputCommon::Switch2::JoyCon2Side side_, QWidget* parent)
    : QWidget(parent), side{side_} {
    setFixedSize(64, 64);
}

void JoyCon2TiltDial::SetMotionState(JoyCon2MotionStatus status, f32 roll, f32 pitch, f32 prog,
                                     bool global_motion) {
    motion_status = status;
    roll_deg = std::clamp(roll, -45.0f, 45.0f);
    pitch_deg = std::clamp(pitch, -45.0f, 45.0f);
    progress = std::clamp(prog, 0.0f, 1.0f);
    global_motion_enabled = global_motion;
    update();
}

QSize JoyCon2TiltDial::sizeHint() const {
    return {64, 64};
}

QSize JoyCon2TiltDial::minimumSizeHint() const {
    return {64, 64};
}

void JoyCon2TiltDial::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const QRectF ring = rect().adjusted(5, 5, -5, -5);
    const QPointF center = ring.center();
    const bool live = global_motion_enabled &&
                      (motion_status == JoyCon2MotionStatus::Live ||
                       motion_status == JoyCon2MotionStatus::Verified);
    const bool verified = global_motion_enabled && motion_status == JoyCon2MotionStatus::Verified;

    // Dial base surface
    p.setPen(QPen(Spotlight::Color::Stroke(), 2.0));
    p.setBrush(Spotlight::Color::Fill());
    p.drawEllipse(ring);

    // Progress arc (only for real IMU progress)
    if (live && progress > 0.01f) {
        const QColor arc_color =
            verified ? Spotlight::Color::Success() : Spotlight::Color::Accent();
        p.setPen(QPen(arc_color, 3.0, Qt::SolidLine, Qt::RoundCap));
        p.setBrush(Qt::NoBrush);
        const int span = static_cast<int>(std::round(-progress * 360.0 * 16.0));
        p.drawArc(ring, 90 * 16, span);
    }

    if (!live) {
        // Honest static unavailable / off state (never simulates tilt)
        QFont f = p.font();
        f.setPixelSize(11);
        f.setWeight(QFont::DemiBold);
        p.setFont(f);
        p.setPen(Spotlight::Color::TextMuted());
        p.drawText(ring, Qt::AlignCenter, global_motion_enabled ? QStringLiteral("—") : tr("Off"));
        return;
    }

    // Subtle crosshair
    p.setPen(QPen(Spotlight::Color::StrokeSubtle(), 1.0));
    p.drawLine(QPointF(center.x() - 14, center.y()), QPointF(center.x() + 14, center.y()));
    p.drawLine(QPointF(center.x(), center.y() - 14), QPointF(center.x(), center.y() + 14));

    // Tilting capsule driven by real roll & pitch degrees from this hand's own IMU
    p.save();
    const qreal pitch_shift = std::clamp(static_cast<qreal>(pitch_deg) / 45.0, -1.0, 1.0) * 6.0;
    p.translate(center.x(), center.y() + pitch_shift);
    p.rotate(static_cast<qreal>(roll_deg));
    const QColor tint =
        verified ? Spotlight::Color::Success()
                 : (side == InputCommon::Switch2::JoyCon2Side::Left ? LeftTint() : RightTint());
    p.setPen(QPen(tint, 1.8));
    p.setBrush(Spotlight::Color::WithAlpha(tint, 0x38));
    p.drawRoundedRect(QRectF(-7, -15, 14, 30), 6, 6);
    p.restore();
}

} // namespace JoyCon2UI
