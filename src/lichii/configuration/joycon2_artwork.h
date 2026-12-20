// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QElapsedTimer>
#include <QTimer>
#include <QVariantAnimation>
#include <QWidget>

#include "input_common/drivers/joycon2_ble.h"

namespace JoyCon2UI {

enum class HeroPose {
    FrontPair,
    EdgeLeft,
    EdgeRight,
    SidewaysLeft,
    SidewaysRight,
};

struct HeroHandVisual {
    InputCommon::JoyCon2HandStatus status{InputCommon::JoyCon2HandStatus::NotConnected};
    InputCommon::JoyCon2MotionStatus motion_status{InputCommon::JoyCon2MotionStatus::Unavailable};
    bool is_candidate{};
    bool emphasized{true};
    u32 buttons_mask{};
    f32 stick_x{};
    f32 stick_y{};
    f32 tilt_roll_deg{};
};

/// Original vector Joy-Con 2 artwork rendered via QPainter following the EGLA-774 geometry:
/// - Front pair (200x560) with coloured inner rail strip and 4 front-lip player lights.
/// - Front + projected enlarged attachment edge (84x560): high-contrast coloured edge face,
///   SL/SR long buttons, black mouse sensor above the long black magnet connector, 4 player
///   lights on the front lip, and small round SYNC button directly below the magnet.
/// - Sideways single-hand view with SL/SR on the top rail.
/// - 120 ms LED sweep, 1200 ms SYNC pulse, turn-to-edge transition, live button/stick/tilt
///   highlights, and reduced-motion support.
class JoyCon2HeroWidget final : public QWidget {
    Q_OBJECT

public:
    explicit JoyCon2HeroWidget(QWidget* parent = nullptr);

    void SetPose(HeroPose pose, bool animate = true);
    HeroPose Pose() const { return current_pose; }

    void SetHands(const HeroHandVisual& left, const HeroHandVisual& right);
    /// Controls the animated LED sweep cue on the edge/lip lights.
    void SetSearchCueActive(bool active);
    /// Controls the concentric SYNC pulse cue (active while searching; settled once found).
    void SetSyncPulseActive(bool active);
    void SetReducedMotion(bool reduced);
    void SetAnimationPhaseForTest(qreal led_step_index, qreal pulse_phase);

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    void UpdateAnimationTimer();
    void PaintFrontPair(QPainter& p, const QRectF& bounds);
    void PaintFrontController(QPainter& p, const QRectF& rect, bool is_left,
                              const HeroHandVisual& vis, const std::array<qreal, 4>& led_levels,
                              bool show_shoulder_badge);
    void PaintAttachmentEdge(QPainter& p, const QRectF& rect, bool is_left,
                             const std::array<qreal, 4>& led_levels, qreal pulse_phase,
                             bool show_sync_pulse);
    void PaintEdgeReveal(QPainter& p, const QRectF& bounds, bool is_left);
    void PaintSideways(QPainter& p, const QRectF& bounds, bool is_left);
    std::array<qreal, 4> CurrentLedLevels(bool active_cue) const;
    qreal CurrentPulsePhase() const;

    HeroPose current_pose{HeroPose::FrontPair};
    HeroHandVisual left_vis{};
    HeroHandVisual right_vis{};
    bool search_cue_active{};
    bool sync_pulse_active{};
    bool reduced_motion{};
    bool use_fixed_phase{};
    qreal fixed_led_step{0.0};
    qreal fixed_pulse_phase{0.0};

    qreal turn_progress{1.0};
    QVariantAnimation turn_anim;
    QTimer frame_timer;
    QElapsedTimer clock;
};

/// Independent semicircular tilt dial for a single Joy-Con 2 hand.
/// Reflects real decoded roll orientation and motion verification state.
class JoyCon2TiltDial final : public QWidget {
    Q_OBJECT

public:
    explicit JoyCon2TiltDial(InputCommon::Switch2::JoyCon2Side side, QWidget* parent = nullptr);

    void SetMotionState(InputCommon::JoyCon2MotionStatus status, f32 roll_deg, f32 pitch_deg,
                        f32 progress, bool global_motion_enabled);

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    InputCommon::Switch2::JoyCon2Side side;
    InputCommon::JoyCon2MotionStatus motion_status{InputCommon::JoyCon2MotionStatus::Unavailable};
    f32 roll_deg{};
    f32 pitch_deg{};
    f32 progress{};
    bool global_motion_enabled{true};
};

} // namespace JoyCon2UI
