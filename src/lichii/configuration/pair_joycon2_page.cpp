// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QFrame>
#include <QHBoxLayout>
#include <QMetaObject>
#include <QPainter>
#include <QSignalBlocker>
#include <QVBoxLayout>

#include "lichii/configuration/pair_joycon2_page.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace JoyCon2UI {

namespace {

using InputCommon::BluetoothAvailability;
using InputCommon::JoyCon2HandStatus;
using InputCommon::JoyCon2MotionStatus;
using InputCommon::Switch2::JoyCon2Side;

class SurfaceCard : public QFrame {
public:
    explicit SurfaceCard(QWidget* parent = nullptr) : QFrame(parent) {
        setAttribute(Qt::WA_StyledBackground, false);
        setProperty("spotlightTransparent", true);
    }

    void SetAccentBorder(bool active) {
        if (accent_border != active) {
            accent_border = active;
            update();
        }
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        p.setPen(QPen(accent_border ? Spotlight::Color::Accent() : Spotlight::Color::Stroke(),
                      accent_border ? 1.5 : 1.0));
        p.setBrush(accent_border ? Spotlight::Color::AccentSoft() : Spotlight::Color::Fill());
        p.drawRoundedRect(r, 12, 12);
    }

private:
    bool accent_border{false};
};

bool HandIsLive(JoyCon2HandStatus status) {
    return status == JoyCon2HandStatus::Connected || status == JoyCon2HandStatus::Configuring;
}

QString HandStatusLabel(const InputCommon::JoyCon2HandSnapshot& hand, bool is_candidate) {
    switch (hand.status) {
    case JoyCon2HandStatus::NotConnected:
        return is_candidate ? QObject::tr("Found nearby — waiting for confirmation")
                            : QObject::tr("Not connected");
    case JoyCon2HandStatus::Connecting:
        return QObject::tr("Connecting over Bluetooth…");
    case JoyCon2HandStatus::Configuring:
        return QObject::tr("Connected · Finishing setup…");
    case JoyCon2HandStatus::Connected:
        switch (hand.motion_status) {
        case JoyCon2MotionStatus::Verified:
            return QObject::tr("Connected · Buttons & motion verified");
        case JoyCon2MotionStatus::Live:
            return QObject::tr("Connected · Buttons & motion live");
        case JoyCon2MotionStatus::ButtonsOnly:
            return QObject::tr("Connected · Buttons & stick live (motion unavailable)");
        case JoyCon2MotionStatus::Waiting:
        case JoyCon2MotionStatus::Unavailable:
        default:
            return QObject::tr("Connected · Buttons & stick live");
        }
    case JoyCon2HandStatus::Error:
        return hand.error_message.empty() ? QObject::tr("Connection lost")
                                          : QString::fromStdString(hand.error_message);
    }
    return QObject::tr("Not connected");
}

} // namespace

PairJoyCon2Page::PairJoyCon2Page(InputCommon::JoyCon2Ble* driver_, PairJoyCon2Callbacks callbacks_,
                                 QWidget* parent)
    : QWidget(parent), driver{driver_}, callbacks{std::move(callbacks_)} {
    setProperty("spotlightTransparent", true);
    BuildUi();

    live_poll_timer.setInterval(33);
    connect(&live_poll_timer, &QTimer::timeout, this, &PairJoyCon2Page::RefreshFromBackend);
    SetStep(Step::GetReady);
}

PairJoyCon2Page::~PairJoyCon2Page() {
    OnPageDeactivated();
}

void PairJoyCon2Page::SetTargetPlayer(int player_index) {
    target_player = std::clamp(player_index, 0, 7);
    if (player_combo) {
        const QSignalBlocker blocker(player_combo);
        player_combo->setCurrentIndex(target_player);
    }
    RefreshFromBackend();
}

void PairJoyCon2Page::OnPageActivated() {
    auto_advanced_to_check = false;
    single_hand_chosen = false;
    if (driver) {
        QPointer<PairJoyCon2Page> self(this);
        driver->SetStateCallback([self] {
            if (!self) {
                return;
            }
            QMetaObject::invokeMethod(self.data(), &PairJoyCon2Page::RefreshFromBackend,
                                      Qt::QueuedConnection);
        });
        driver->RefreshBluetoothAvailability();
    }
    const auto snap = driver ? driver->GetSnapshot() : InputCommon::JoyCon2BleSnapshot{};
    const bool any_live = HandIsLive(snap.left.status) || HandIsLive(snap.right.status);
    SetStep(any_live ? Step::Connect : Step::GetReady);
    RefreshFromBackend();
}

void PairJoyCon2Page::OnPageDeactivated() {
    live_poll_timer.stop();
    if (driver) {
        driver->SetStateCallback({});
        driver->StopDiscovery();
    }
}

void PairJoyCon2Page::hideEvent(QHideEvent* event) {
    live_poll_timer.stop();
    if (driver) {
        driver->StopDiscovery();
    }
    QWidget::hideEvent(event);
}

void PairJoyCon2Page::BuildUi() {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(14);

    root->addWidget(BuildStepStrip());

    recovery_banner = new Spotlight::StatusBanner;
    root->addWidget(recovery_banner);

    recovery_actions_bar = new QWidget(this);
    recovery_actions_bar->setProperty("spotlightTransparent", true);
    auto* rec_layout = new QHBoxLayout(recovery_actions_bar);
    rec_layout->setContentsMargins(0, 0, 0, 0);
    rec_layout->setSpacing(8);
    open_bt_settings_btn = new Spotlight::PillButton(
        tr("Open Bluetooth settings"), {}, Spotlight::PillButton::Kind::Accent, 34, this);
    recheck_bt_btn = new Spotlight::PillButton(
        tr("Check again"), QStringLiteral("arrow-clockwise"), Spotlight::PillButton::Kind::Control,
        34, this);
    connect(open_bt_settings_btn, &QAbstractButton::clicked, this, [this] {
        if (driver) {
            driver->OpenOsBluetoothSettings();
        }
    });
    connect(recheck_bt_btn, &QAbstractButton::clicked, this, [this] {
        if (driver) {
            driver->RefreshBluetoothAvailability();
            if (current_step == Step::Connect) {
                driver->StartDiscovery();
            }
        }
        RefreshFromBackend();
    });
    rec_layout->addWidget(open_bt_settings_btn);
    rec_layout->addWidget(recheck_bt_btn);
    rec_layout->addStretch();
    recovery_actions_bar->hide();
    root->addWidget(recovery_actions_bar);

    hero = new JoyCon2HeroWidget(this);
    root->addWidget(hero);

    panes = new QStackedWidget(this);
    panes->setProperty("spotlightTransparent", true);
    panes->addWidget(BuildGetReadyPane());
    panes->addWidget(BuildConnectPane());
    panes->addWidget(BuildCheckPane());
    panes->addWidget(BuildReadyPane());
    root->addWidget(panes);
    root->addStretch();
}

QWidget* PairJoyCon2Page::BuildStepStrip() {
    auto* bar = new QWidget(this);
    bar->setProperty("spotlightTransparent", true);
    auto* layout = new QHBoxLayout(bar);
    layout->setContentsMargins(0, 0, 0, 2);
    layout->setSpacing(14);

    const std::array<QString, 4> names{
        tr("1. Get ready"),
        tr("2. Connect"),
        tr("3. Check"),
        tr("4. Ready"),
    };
    for (std::size_t i = 0; i < names.size(); ++i) {
        auto* label = Spotlight::SettingsPage::Text(names[i], 12, 600);
        step_labels[i] = label;
        layout->addWidget(label);
    }
    layout->addStretch();
    return bar;
}

PairJoyCon2Page::HandCardWidgets PairJoyCon2Page::BuildHandCard(const QString& side_title,
                                                                JoyCon2Side side) {
    auto* card = new SurfaceCard(this);
    auto* layout = new QVBoxLayout(card);
    layout->setContentsMargins(14, 12, 14, 12);
    layout->setSpacing(6);

    auto* header = new QHBoxLayout;
    header->setSpacing(8);
    auto* title = Spotlight::SettingsPage::Text(side_title, 13, 600);
    auto* motion_badge = Spotlight::SettingsPage::Text({}, 11, 600);
    header->addWidget(title);
    header->addStretch();
    header->addWidget(motion_badge);
    layout->addLayout(header);

    auto* status = Spotlight::SettingsPage::Text(tr("Not connected"), 12, 400);
    status->setWordWrap(true);
    Spotlight::SetTextColor(status, Spotlight::Color::TextSecondary());
    layout->addWidget(status);

    auto* action_btn =
        new Spotlight::PillButton(tr("Disconnect"), {}, Spotlight::PillButton::Kind::Control, 30);
    action_btn->hide();
    connect(action_btn, &QAbstractButton::clicked, this, [this, side] {
        if (!driver) {
            return;
        }
        const auto snap = driver->GetSnapshot();
        const auto& hand = side == JoyCon2Side::Left ? snap.left : snap.right;
        if (hand.status == JoyCon2HandStatus::Error) {
            driver->ClearIgnoredCandidates();
            driver->StartDiscovery();
        } else {
            driver->DisconnectHand(side);
        }
        RefreshFromBackend();
    });
    layout->addWidget(action_btn, 0, Qt::AlignLeft);

    return HandCardWidgets{
        .card = card,
        .title = title,
        .status = status,
        .motion_badge = motion_badge,
        .action_btn = action_btn,
    };
}

PairJoyCon2Page::CheckRowWidgets PairJoyCon2Page::BuildCheckRow(const QString& side_title,
                                                                JoyCon2Side side) {
    auto* card = new SurfaceCard(this);
    auto* layout = new QHBoxLayout(card);
    layout->setContentsMargins(14, 12, 14, 12);
    layout->setSpacing(12);

    auto* dial = new JoyCon2TiltDial(side, card);
    layout->addWidget(dial, 0, Qt::AlignVCenter);

    auto* text_col = new QVBoxLayout;
    text_col->setSpacing(4);
    auto* title = Spotlight::SettingsPage::Text(side_title, 13, 600);
    auto* btn_status = Spotlight::SettingsPage::Text({}, 12, 500);
    auto* mot_status = Spotlight::SettingsPage::Text({}, 12, 400);
    mot_status->setWordWrap(true);
    text_col->addWidget(title);
    text_col->addWidget(btn_status);
    text_col->addWidget(mot_status);
    layout->addLayout(text_col, 1);

    return CheckRowWidgets{
        .row = card,
        .title = title,
        .button_status = btn_status,
        .motion_status = mot_status,
        .dial = dial,
    };
}

QWidget* PairJoyCon2Page::BuildGetReadyPane() {
    auto* pane = new QWidget(this);
    pane->setProperty("spotlightTransparent", true);
    auto* layout = new QVBoxLayout(pane);
    layout->setContentsMargins(0, 4, 0, 0);
    layout->setSpacing(10);

    auto* heading = Spotlight::SettingsPage::Text(
        tr("Connect Joy-Con 2 directly over Bluetooth"), 16, 600);
    auto* body = Spotlight::SettingsPage::Text(
        tr("Connect one Joy-Con 2 or both in any order. You confirm each controller before Lichii "
           "connects to it, and nothing is assigned to a player until the final step."),
        13, 400);
    body->setWordWrap(true);
    Spotlight::SetTextColor(body, Spotlight::Color::TextSecondary());

    auto* session_note = Spotlight::SettingsPage::Note(
        tr("Direct session connection: controllers stay connected while Lichii stays open and do "
           "not change your system Bluetooth pairings."));

    layout->addWidget(heading);
    layout->addWidget(body);
    layout->addWidget(session_note);

    start_search_btn = new Spotlight::PillButton(
        tr("Start searching"), QStringLiteral("game-controller"),
        Spotlight::PillButton::Kind::Accent, 38, pane);
    ready_cancel_btn = new Spotlight::PillButton(
        tr("Cancel"), {}, Spotlight::PillButton::Kind::Control, 38, pane);
    connect(start_search_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::StartSearching);
    connect(ready_cancel_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::CancelFlow);

    auto* actions = new QHBoxLayout;
    actions->setSpacing(10);
    actions->addWidget(start_search_btn);
    actions->addWidget(ready_cancel_btn);
    actions->addStretch();
    layout->addSpacing(4);
    layout->addLayout(actions);
    return pane;
}

QWidget* PairJoyCon2Page::BuildConnectPane() {
    auto* pane = new QWidget(this);
    pane->setProperty("spotlightTransparent", true);
    auto* layout = new QVBoxLayout(pane);
    layout->setContentsMargins(0, 4, 0, 0);
    layout->setSpacing(12);

    connect_instruction = Spotlight::SettingsPage::Text(
        tr("Hold the small SYNC button on the inner rail until the side lights sweep."), 14, 600);
    connect_instruction->setWordWrap(true);
    layout->addWidget(connect_instruction);

    // Explicit confirmation card when a pairing-mode Joy-Con 2 advertisement is found
    auto* cand_surface = new SurfaceCard(pane);
    cand_surface->SetAccentBorder(true);
    candidate_card = cand_surface;
    auto* cand_layout = new QHBoxLayout(candidate_card);
    cand_layout->setContentsMargins(14, 12, 14, 12);
    cand_layout->setSpacing(12);

    auto* cand_text = new QVBoxLayout;
    cand_text->setSpacing(2);
    candidate_title = Spotlight::SettingsPage::Text({}, 14, 600);
    candidate_detail = Spotlight::SettingsPage::Text({}, 12, 400);
    Spotlight::SetTextColor(candidate_detail, Spotlight::Color::TextSecondary());
    cand_text->addWidget(candidate_title);
    cand_text->addWidget(candidate_detail);
    cand_layout->addLayout(cand_text, 1);

    candidate_confirm_btn = new Spotlight::PillButton(
        tr("Connect"), QStringLiteral("check"), Spotlight::PillButton::Kind::Accent, 34, pane);
    candidate_reject_btn = new Spotlight::PillButton(
        tr("Not mine"), QStringLiteral("x"), Spotlight::PillButton::Kind::Control, 34, pane);
    connect(candidate_confirm_btn, &QAbstractButton::clicked, this,
            &PairJoyCon2Page::ConfirmPendingCandidate);
    connect(candidate_reject_btn, &QAbstractButton::clicked, this,
            &PairJoyCon2Page::RejectPendingCandidate);
    cand_layout->addWidget(candidate_confirm_btn);
    cand_layout->addWidget(candidate_reject_btn);
    candidate_card->hide();
    layout->addWidget(candidate_card);

    // Independent Left & Right live status cards
    auto* cards_row = new QHBoxLayout;
    cards_row->setSpacing(10);
    left_card = BuildHandCard(tr("Left Joy-Con 2"), JoyCon2Side::Left);
    right_card = BuildHandCard(tr("Right Joy-Con 2"), JoyCon2Side::Right);
    cards_row->addWidget(left_card.card, 1);
    cards_row->addWidget(right_card.card, 1);
    layout->addLayout(cards_row);

    // Bottom navigation actions
    single_hand_btn = new Spotlight::PillButton(
        tr("Use one hand only"), {}, Spotlight::PillButton::Kind::Control, 36, pane);
    single_hand_btn->hide();
    to_check_btn = new Spotlight::PillButton(
        tr("Continue to check"), QStringLiteral("caret-right"),
        Spotlight::PillButton::Kind::Accent, 36, pane);
    to_check_btn->hide();
    connect_cancel_btn = new Spotlight::PillButton(
        tr("Cancel"), {}, Spotlight::PillButton::Kind::Control, 36, pane);

    connect(single_hand_btn, &QAbstractButton::clicked, this,
            &PairJoyCon2Page::ContinueSingleHand);
    connect(to_check_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::GoToCheck);
    connect(connect_cancel_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::CancelFlow);

    auto* footer = new QHBoxLayout;
    footer->setSpacing(10);
    footer->addWidget(to_check_btn);
    footer->addWidget(single_hand_btn);
    footer->addStretch();
    footer->addWidget(connect_cancel_btn);
    layout->addLayout(footer);
    return pane;
}

QWidget* PairJoyCon2Page::BuildCheckPane() {
    auto* pane = new QWidget(this);
    pane->setProperty("spotlightTransparent", true);
    auto* layout = new QVBoxLayout(pane);
    layout->setContentsMargins(0, 4, 0, 0);
    layout->setSpacing(12);

    auto* heading = Spotlight::SettingsPage::Text(
        tr("Verify buttons and motion on each hand"), 14, 600);
    layout->addWidget(heading);

    // Inline recovery if global Motion controls are disabled in Settings
    auto* motion_warn_row = new QHBoxLayout;
    motion_warn_row->setSpacing(8);
    global_motion_banner = new Spotlight::StatusBanner;
    enable_motion_btn = new Spotlight::PillButton(
        tr("Turn on motion"), {}, Spotlight::PillButton::Kind::Accent, 32, pane);
    enable_motion_btn->hide();
    connect(enable_motion_btn, &QAbstractButton::clicked, this, [this] {
        if (callbacks.enable_global_motion) {
            callbacks.enable_global_motion();
        }
        RefreshFromBackend();
    });
    motion_warn_row->addWidget(global_motion_banner, 1);
    motion_warn_row->addWidget(enable_motion_btn);
    layout->addLayout(motion_warn_row);

    auto* rows = new QHBoxLayout;
    rows->setSpacing(10);
    left_check = BuildCheckRow(tr("Left Joy-Con 2"), JoyCon2Side::Left);
    right_check = BuildCheckRow(tr("Right Joy-Con 2"), JoyCon2Side::Right);
    rows->addWidget(left_check.row, 1);
    rows->addWidget(right_check.row, 1);
    layout->addLayout(rows);

    back_to_connect_btn = new Spotlight::PillButton(
        tr("Back to Connect"), QStringLiteral("arrow-left"),
        Spotlight::PillButton::Kind::Control, 36, pane);
    to_ready_btn = new Spotlight::PillButton(
        tr("Continue"), QStringLiteral("caret-right"), Spotlight::PillButton::Kind::Accent, 36,
        pane);

    connect(back_to_connect_btn, &QAbstractButton::clicked, this, [this] {
        single_hand_chosen = false;
        auto_advanced_to_check = false;
        SetStep(Step::Connect);
        if (driver) {
            driver->StartDiscovery();
        }
        RefreshFromBackend();
    });
    connect(to_ready_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::GoToReady);

    auto* footer = new QHBoxLayout;
    footer->setSpacing(10);
    footer->addWidget(back_to_connect_btn);
    footer->addStretch();
    footer->addWidget(to_ready_btn);
    layout->addLayout(footer);
    return pane;
}

QWidget* PairJoyCon2Page::BuildReadyPane() {
    auto* pane = new QWidget(this);
    pane->setProperty("spotlightTransparent", true);
    auto* layout = new QVBoxLayout(pane);
    layout->setContentsMargins(0, 4, 0, 0);
    layout->setSpacing(12);

    auto* summary_card = new SurfaceCard(pane);
    auto* sum_layout = new QVBoxLayout(summary_card);
    sum_layout->setContentsMargins(16, 14, 16, 14);
    sum_layout->setSpacing(8);

    ready_title = Spotlight::SettingsPage::Text(tr("Joy-Con 2 ready"), 16, 600);
    ready_capabilities = Spotlight::SettingsPage::Text({}, 13, 400);
    ready_capabilities->setWordWrap(true);
    Spotlight::SetTextColor(ready_capabilities, Spotlight::Color::TextSecondary());
    sum_layout->addWidget(ready_title);
    sum_layout->addWidget(ready_capabilities);

    auto* slot_row = new QHBoxLayout;
    slot_row->setSpacing(10);
    auto* slot_label = Spotlight::SettingsPage::Text(tr("Assign to player"), 13, 600);
    player_combo = new QComboBox(summary_card);
    for (int i = 0; i < 8; ++i) {
        player_combo->addItem(tr("Player %1").arg(i + 1));
    }
    player_combo->setCurrentIndex(target_player);
    connect(player_combo, &QComboBox::currentIndexChanged, this, [this](int idx) {
        target_player = std::clamp(idx, 0, 7);
        RefreshFromBackend();
    });
    slot_row->addWidget(slot_label);
    slot_row->addWidget(player_combo);
    slot_row->addStretch();
    sum_layout->addLayout(slot_row);

    replacement_preview = Spotlight::SettingsPage::Text({}, 12, 500);
    replacement_preview->setWordWrap(true);
    Spotlight::SetTextColor(replacement_preview, Spotlight::Color::TextSoft());
    sum_layout->addWidget(replacement_preview);

    layout->addWidget(summary_card);

    auto* note = Spotlight::SettingsPage::Note(
        tr("Other players, saved controller profiles, and system Bluetooth settings are not "
           "changed. Reconnect here on your next session."));
    layout->addWidget(note);

    back_to_check_btn = new Spotlight::PillButton(
        tr("Back"), QStringLiteral("arrow-left"), Spotlight::PillButton::Kind::Control, 36, pane);
    assign_btn = new Spotlight::PillButton(
        tr("Use for Player 1"), QStringLiteral("check-circle"),
        Spotlight::PillButton::Kind::Accent, 38, pane);
    final_cancel_btn = new Spotlight::PillButton(
        tr("Cancel"), {}, Spotlight::PillButton::Kind::Control, 36, pane);

    connect(back_to_check_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::GoToCheck);
    connect(assign_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::ApplyAssignment);
    connect(final_cancel_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::CancelFlow);

    auto* footer = new QHBoxLayout;
    footer->setSpacing(10);
    footer->addWidget(assign_btn);
    footer->addWidget(back_to_check_btn);
    footer->addStretch();
    footer->addWidget(final_cancel_btn);
    layout->addLayout(footer);
    return pane;
}

void PairJoyCon2Page::SetStep(Step step) {
    current_step = step;
    if (panes) {
        panes->setCurrentIndex(static_cast<int>(step));
    }
    if (step == Step::Check) {
        if (!live_poll_timer.isActive()) {
            live_poll_timer.start();
        }
    } else {
        live_poll_timer.stop();
    }
    UpdateStepStrip();
}

void PairJoyCon2Page::UpdateStepStrip() {
    const int active = static_cast<int>(current_step);
    for (int i = 0; i < static_cast<int>(step_labels.size()); ++i) {
        if (!step_labels[static_cast<std::size_t>(i)]) {
            continue;
        }
        if (i == active) {
            Spotlight::SetTextColor(step_labels[static_cast<std::size_t>(i)],
                                    Spotlight::Color::Accent());
        } else if (i < active) {
            Spotlight::SetTextColor(step_labels[static_cast<std::size_t>(i)],
                                    Spotlight::Color::Success());
        } else {
            Spotlight::SetTextColor(step_labels[static_cast<std::size_t>(i)],
                                    Spotlight::Color::TextMuted());
        }
    }
}

void PairJoyCon2Page::StartSearching() {
    if (!driver) {
        return;
    }
    driver->ClearIgnoredCandidates();
    const auto avail = driver->RefreshBluetoothAvailability();
    const auto snap = driver->GetSnapshot();
    if (snap.direct_conflict || avail != BluetoothAvailability::Ready) {
        SetStep(Step::Connect);
        RefreshFromBackend();
        return;
    }
    driver->StartDiscovery();
    SetStep(Step::Connect);
    RefreshFromBackend();
}

void PairJoyCon2Page::ConfirmPendingCandidate() {
    if (!driver || pending_candidate_handle.empty()) {
        return;
    }
    driver->ConfirmCandidate(pending_candidate_handle);
    pending_candidate_handle.clear();
    RefreshFromBackend();
}

void PairJoyCon2Page::RejectPendingCandidate() {
    if (!driver || pending_candidate_handle.empty()) {
        return;
    }
    driver->RejectCandidate(pending_candidate_handle);
    pending_candidate_handle.clear();
    RefreshFromBackend();
}

void PairJoyCon2Page::ContinueSingleHand() {
    single_hand_chosen = true;
    GoToCheck();
}

void PairJoyCon2Page::GoToCheck() {
    if (driver) {
        driver->StopDiscovery();
        driver->ResetChecks();
    }
    SetStep(Step::Check);
    RefreshFromBackend();
}

void PairJoyCon2Page::GoToReady() {
    if (driver) {
        driver->StopDiscovery();
    }
    SetStep(Step::Ready);
    RefreshFromBackend();
}

void PairJoyCon2Page::ApplyAssignment() {
    if (!driver) {
        return;
    }
    const auto snap = driver->GetSnapshot();
    const int pad_mode = ActivePadMode(snap);
    if (pad_mode < 0) {
        return;
    }
    driver->StopDiscovery();
    driver->SetPlayerLedIndex(target_player);
    if (callbacks.assign_to_player) {
        callbacks.assign_to_player(target_player, pad_mode);
    }
    if (callbacks.close_page) {
        callbacks.close_page();
    }
}

void PairJoyCon2Page::CancelFlow() {
    if (driver) {
        driver->StopDiscovery();
    }
    if (callbacks.close_page) {
        callbacks.close_page();
    }
}

int PairJoyCon2Page::ActivePadMode(const InputCommon::JoyCon2BleSnapshot& snap) const {
    const bool left_live = HandIsLive(snap.left.status);
    const bool right_live = HandIsLive(snap.right.status);
    if (left_live && right_live && !single_hand_chosen) {
        return 2;
    }
    if (left_live) {
        return 0;
    }
    if (right_live) {
        return 1;
    }
    return -1;
}

QString PairJoyCon2Page::SignalProximityText(s16 rssi) {
    if (rssi >= -55) {
        return tr("Very close");
    }
    if (rssi >= -72) {
        return tr("Nearby");
    }
    return tr("In range");
}

QString PairJoyCon2Page::OsBluetoothGuidance(const QString& platform,
                                             BluetoothAvailability avail) {
    if (avail == BluetoothAvailability::PoweredOff) {
        if (platform == QLatin1String("Windows")) {
            return tr("Bluetooth is turned off. Turn it on in Windows Settings > Bluetooth & "
                      "devices, then select Check again.");
        }
        if (platform == QLatin1String("macOS")) {
            return tr("Bluetooth is turned off. Turn it on in System Settings > Bluetooth, then "
                      "select Check again.");
        }
        return tr("Bluetooth is turned off. Turn on your Bluetooth adapter in system settings "
                  "(or bluetoothctl power on), then select Check again.");
    }
    if (avail == BluetoothAvailability::PermissionDenied) {
        if (platform == QLatin1String("macOS")) {
            return tr("macOS denied Bluetooth access. Enable Lichii in System Settings > Privacy "
                      "& Security > Bluetooth, then select Check again.");
        }
        if (platform == QLatin1String("Linux")) {
            return tr("Linux BlueZ denied Bluetooth access over D-Bus. Check your desktop or "
                      "Flatpak Bluetooth permissions, then select Check again.");
        }
        return tr("Windows denied Bluetooth access. Allow Lichii in Privacy & security > "
                  "Bluetooth, then select Check again.");
    }
    return tr("No usable Bluetooth Low Energy adapter was detected on this machine. Other "
              "controllers (USB, SDL, or JoyCon2Link Direct) continue to work normally.");
}

void PairJoyCon2Page::RefreshFromBackend() {
    const auto snap = driver ? driver->GetSnapshot() : InputCommon::JoyCon2BleSnapshot{};
    const bool left_live = HandIsLive(snap.left.status);
    const bool right_live = HandIsLive(snap.right.status);

    // Auto-advance smoothly from Connect to Check once both hands are connected and ready
    if (current_step == Step::Connect && left_live && right_live && !auto_advanced_to_check) {
        auto_advanced_to_check = true;
        if (driver) {
            driver->StopDiscovery();
        }
        SetStep(Step::Check);
    }

    UpdateRecoveryBanner(snap);
    UpdateHeroVisuals(snap);
    UpdateConnectPane(snap);
    UpdateCheckPane(snap);
    UpdateReadyPane(snap);
}

void PairJoyCon2Page::UpdateRecoveryBanner(const InputCommon::JoyCon2BleSnapshot& snap) {
    if (snap.direct_conflict) {
        recovery_banner->Set(
            tr("JoyCon2Link Direct is active. Turn off Controls > Advanced > JoyCon2Link Direct "
               "and restart Lichii before using native Bluetooth so inputs are not duplicated."),
            Spotlight::StatusBanner::Tone::Warning);
        recovery_actions_bar->hide();
        start_search_btn->setEnabled(false);
        return;
    }

    if (snap.availability == BluetoothAvailability::PoweredOff ||
        snap.availability == BluetoothAvailability::PermissionDenied ||
        snap.availability == BluetoothAvailability::Unavailable) {
        const auto platform = QString::fromStdString(snap.platform_name);
        const QString guidance = OsBluetoothGuidance(platform, snap.availability);
        const auto tone = snap.availability == BluetoothAvailability::Unavailable
                              ? Spotlight::StatusBanner::Tone::Error
                              : Spotlight::StatusBanner::Tone::Warning;
        recovery_banner->Set(guidance, tone);
        open_bt_settings_btn->setVisible(snap.availability != BluetoothAvailability::Unavailable);
        recovery_actions_bar->show();
        start_search_btn->setEnabled(false);
        return;
    }

    recovery_banner->Set({}, Spotlight::StatusBanner::Tone::Info);
    recovery_actions_bar->hide();
    start_search_btn->setEnabled(true);
}

void PairJoyCon2Page::UpdateHeroVisuals(const InputCommon::JoyCon2BleSnapshot& snap) {
    const bool left_cand =
        snap.pending_candidate && snap.pending_candidate->side == JoyCon2Side::Left;
    const bool right_cand =
        snap.pending_candidate && snap.pending_candidate->side == JoyCon2Side::Right;
    const bool left_live = HandIsLive(snap.left.status);
    const bool right_live = HandIsLive(snap.right.status);

    HeroHandVisual lvis{
        .status = snap.left.status,
        .motion_status = snap.left.motion_status,
        .is_candidate = left_cand,
        .emphasized = true,
        .buttons_mask = snap.left.buttons_mask,
        .stick_x = snap.left.stick_x,
        .stick_y = snap.left.stick_y,
    };
    HeroHandVisual rvis{
        .status = snap.right.status,
        .motion_status = snap.right.motion_status,
        .is_candidate = right_cand,
        .emphasized = true,
        .buttons_mask = snap.right.buttons_mask,
        .stick_x = snap.right.stick_x,
        .stick_y = snap.right.stick_y,
    };

    if (current_step == Step::Connect) {
        if (snap.pending_candidate) {
            lvis.emphasized = left_cand || left_live;
            rvis.emphasized = right_cand || right_live;
            hero->SetPose(HeroPose::FrontPair, false);
            hero->SetSearchCueActive(false);
        } else if (snap.scanning && !(left_live && right_live)) {
            hero->SetPose(left_live ? HeroPose::EdgeRight : HeroPose::EdgeLeft, true);
            hero->SetSearchCueActive(true);
        } else {
            hero->SetPose(HeroPose::FrontPair, false);
            hero->SetSearchCueActive(false);
        }
    } else if (current_step == Step::Check) {
        const int mode = ActivePadMode(snap);
        if (mode == 0) {
            hero->SetPose(HeroPose::SidewaysLeft, false);
        } else if (mode == 1) {
            hero->SetPose(HeroPose::SidewaysRight, false);
        } else {
            hero->SetPose(HeroPose::FrontPair, false);
        }
        hero->SetSearchCueActive(false);
    } else {
        lvis.emphasized = (current_step == Step::GetReady) || left_live;
        rvis.emphasized = (current_step == Step::GetReady) || right_live;
        hero->SetPose(HeroPose::FrontPair, false);
        hero->SetSearchCueActive(false);
    }

    hero->SetHands(lvis, rvis);
}

void PairJoyCon2Page::UpdateConnectPane(const InputCommon::JoyCon2BleSnapshot& snap) {
    const bool left_live = HandIsLive(snap.left.status);
    const bool right_live = HandIsLive(snap.right.status);
    const bool left_cand =
        snap.pending_candidate && snap.pending_candidate->side == JoyCon2Side::Left;
    const bool right_cand =
        snap.pending_candidate && snap.pending_candidate->side == JoyCon2Side::Right;

    if (snap.pending_candidate) {
        pending_candidate_handle = snap.pending_candidate->handle;
        const bool is_left = snap.pending_candidate->side == JoyCon2Side::Left;
        candidate_title->setText(is_left ? tr("Found a Left Joy-Con 2")
                                         : tr("Found a Right Joy-Con 2"));
        candidate_detail->setText(
            tr("%1 · Confirm before connecting").arg(SignalProximityText(snap.pending_candidate->rssi)));
        candidate_confirm_btn->setText(is_left ? tr("Connect Left") : tr("Connect Right"));
        candidate_card->show();
    } else {
        pending_candidate_handle.clear();
        candidate_card->hide();
    }

    if (left_live && right_live) {
        connect_instruction->setText(tr("Both Joy-Con 2 controllers are connected."));
    } else if (left_live) {
        connect_instruction->setText(
            tr("Left Joy-Con 2 is connected. Hold SYNC on your Right Joy-Con 2 to pair both, or "
               "continue with Left only."));
    } else if (right_live) {
        connect_instruction->setText(
            tr("Right Joy-Con 2 is connected. Hold SYNC on your Left Joy-Con 2 to pair both, or "
               "continue with Right only."));
    } else {
        connect_instruction->setText(
            tr("Hold the small SYNC button on the inner rail until the side lights sweep."));
    }

    const auto update_card = [](HandCardWidgets& widgets,
                                const InputCommon::JoyCon2HandSnapshot& hand, bool is_cand) {
        widgets.status->setText(HandStatusLabel(hand, is_cand));
        const bool live = HandIsLive(hand.status);
        const bool err = hand.status == JoyCon2HandStatus::Error;
        if (live) {
            Spotlight::SetTextColor(widgets.status, Spotlight::Color::Success());
            widgets.motion_badge->setText(
                hand.motion_status == JoyCon2MotionStatus::ButtonsOnly ? tr("Buttons only")
                                                                       : tr("Live"));
            Spotlight::SetTextColor(
                widgets.motion_badge,
                hand.motion_status == JoyCon2MotionStatus::ButtonsOnly
                    ? Spotlight::Color::Warning()
                    : Spotlight::Color::Success());
            widgets.action_btn->setText(tr("Disconnect"));
            widgets.action_btn->show();
        } else if (err) {
            Spotlight::SetTextColor(widgets.status, Spotlight::Color::Warning());
            widgets.motion_badge->setText(tr("Needs retry"));
            Spotlight::SetTextColor(widgets.motion_badge, Spotlight::Color::Warning());
            widgets.action_btn->setText(tr("Try again"));
            widgets.action_btn->show();
        } else if (hand.status == JoyCon2HandStatus::Connecting) {
            Spotlight::SetTextColor(widgets.status, Spotlight::Color::Info());
            widgets.motion_badge->setText(tr("Connecting"));
            Spotlight::SetTextColor(widgets.motion_badge, Spotlight::Color::Info());
            widgets.action_btn->setText(tr("Cancel"));
            widgets.action_btn->show();
        } else {
            Spotlight::SetTextColor(widgets.status, Spotlight::Color::TextSecondary());
            widgets.motion_badge->setText({});
            widgets.action_btn->hide();
        }
    };

    update_card(left_card, snap.left, left_cand);
    update_card(right_card, snap.right, right_cand);

    const bool exactly_one_live = (left_live != right_live);
    single_hand_btn->setVisible(exactly_one_live);
    if (exactly_one_live) {
        single_hand_btn->setText(left_live ? tr("Use Left only") : tr("Use Right only"));
    }
    to_check_btn->setVisible(left_live && right_live);
}

void PairJoyCon2Page::UpdateCheckPane(const InputCommon::JoyCon2BleSnapshot& snap) {
    const int mode = ActivePadMode(snap);
    const bool global_motion =
        callbacks.is_global_motion_enabled ? callbacks.is_global_motion_enabled() : true;

    if (!global_motion) {
        global_motion_banner->Set(
            tr("Motion controls are turned off in Controls settings. Turn on motion to test and "
               "use gyro aiming."),
            Spotlight::StatusBanner::Tone::Warning);
        enable_motion_btn->show();
    } else {
        global_motion_banner->Set({}, Spotlight::StatusBanner::Tone::Info);
        enable_motion_btn->hide();
    }

    const bool show_left = (mode == 2 || mode == 0);
    const bool show_right = (mode == 2 || mode == 1);
    const bool sideways = (mode == 0 || mode == 1);

    left_check.row->setVisible(show_left);
    right_check.row->setVisible(show_right);

    const auto update_row = [&](CheckRowWidgets& widgets,
                                const InputCommon::JoyCon2HandSnapshot& hand,
                                const QString& pair_prompt) {
        const bool btn_ok = sideways ? hand.sl_sr_check_passed : hand.button_check_passed;
        if (!HandIsLive(hand.status)) {
            widgets.button_status->setText(tr("Disconnected — return to Connect to retry"));
            Spotlight::SetTextColor(widgets.button_status, Spotlight::Color::Warning());
            widgets.motion_status->setText(tr("Input paused for this hand"));
            Spotlight::SetTextColor(widgets.motion_status, Spotlight::Color::TextMuted());
            widgets.dial->SetMotionState(JoyCon2MotionStatus::Unavailable, 0.0f, 0.0f, 0.0f,
                                         global_motion);
            return;
        }

        if (btn_ok) {
            widgets.button_status->setText(sideways ? tr("✓ SL / SR button verified")
                                                    : tr("✓ Shoulder button verified"));
            Spotlight::SetTextColor(widgets.button_status, Spotlight::Color::Success());
        } else {
            widgets.button_status->setText(sideways ? tr("Press SL or SR on the inner edge")
                                                    : pair_prompt);
            Spotlight::SetTextColor(widgets.button_status, Spotlight::Color::TextSoft());
        }

        if (!global_motion) {
            widgets.motion_status->setText(tr("Motion off globally"));
            Spotlight::SetTextColor(widgets.motion_status, Spotlight::Color::Warning());
        } else {
            switch (hand.motion_status) {
            case JoyCon2MotionStatus::Verified:
                widgets.motion_status->setText(tr("✓ Independent tilt verified"));
                Spotlight::SetTextColor(widgets.motion_status, Spotlight::Color::Success());
                break;
            case JoyCon2MotionStatus::Live:
                widgets.motion_status->setText(tr("Tilt this hand to verify motion"));
                Spotlight::SetTextColor(widgets.motion_status, Spotlight::Color::Info());
                break;
            case JoyCon2MotionStatus::ButtonsOnly:
                widgets.motion_status->setText(
                    tr("Buttons & stick live · Motion unavailable on this controller"));
                Spotlight::SetTextColor(widgets.motion_status, Spotlight::Color::Warning());
                break;
            case JoyCon2MotionStatus::Waiting:
            case JoyCon2MotionStatus::Unavailable:
            default:
                widgets.motion_status->setText(tr("Waiting for motion sensor…"));
                Spotlight::SetTextColor(widgets.motion_status, Spotlight::Color::TextMuted());
                break;
            }
        }
        widgets.dial->SetMotionState(hand.motion_status, hand.tilt_roll_deg, hand.tilt_pitch_deg,
                                     hand.motion_progress, global_motion);
    };

    if (show_left) {
        update_row(left_check, snap.left, tr("Press L or ZL"));
    }
    if (show_right) {
        update_row(right_check, snap.right, tr("Press R or ZR"));
    }

    to_ready_btn->setEnabled(mode >= 0);
}

void PairJoyCon2Page::UpdateReadyPane(const InputCommon::JoyCon2BleSnapshot& snap) {
    const int mode = ActivePadMode(snap);
    const bool global_motion =
        callbacks.is_global_motion_enabled ? callbacks.is_global_motion_enabled() : true;

    QString target_layout;
    QStringList caps;
    caps.append(tr("Buttons & sticks"));

    if (mode == 2) {
        ready_title->setText(tr("Joy-Con 2 Pair (L + R) ready"));
        target_layout = tr("Dual Joy-Con · Joy-Con 2 Pair (L + R) (Bluetooth)");
        const bool l_mot = snap.left.motion_status == JoyCon2MotionStatus::Live ||
                           snap.left.motion_status == JoyCon2MotionStatus::Verified;
        const bool r_mot = snap.right.motion_status == JoyCon2MotionStatus::Live ||
                           snap.right.motion_status == JoyCon2MotionStatus::Verified;
        if (!global_motion) {
            caps.append(tr("Motion off in Controls"));
        } else if (l_mot && r_mot) {
            caps.append(tr("Independent Left + Right motion"));
        } else if (l_mot || r_mot) {
            caps.append(tr("Motion on one hand only"));
        } else {
            caps.append(tr("Buttons & sticks only (motion unavailable)"));
        }
    } else if (mode == 0) {
        ready_title->setText(tr("Left Joy-Con 2 (sideways) ready"));
        target_layout = tr("Left Joy-Con · Joy-Con 2 (L) (Bluetooth)");
        const bool l_mot = snap.left.motion_status == JoyCon2MotionStatus::Live ||
                           snap.left.motion_status == JoyCon2MotionStatus::Verified;
        caps.append(!global_motion ? tr("Motion off in Controls")
                    : l_mot        ? tr("Single-hand motion")
                                   : tr("Buttons & stick only"));
    } else if (mode == 1) {
        ready_title->setText(tr("Right Joy-Con 2 (sideways) ready"));
        target_layout = tr("Right Joy-Con · Joy-Con 2 (R) (Bluetooth)");
        const bool r_mot = snap.right.motion_status == JoyCon2MotionStatus::Live ||
                           snap.right.motion_status == JoyCon2MotionStatus::Verified;
        caps.append(!global_motion ? tr("Motion off in Controls")
                    : r_mot        ? tr("Single-hand motion")
                                   : tr("Buttons & stick only"));
    } else {
        ready_title->setText(tr("No Joy-Con 2 connected"));
        target_layout = tr("Reconnect at least one controller");
    }
    caps.append(tr("This session only"));
    ready_capabilities->setText(caps.join(QStringLiteral(" · ")));

    const QString current = callbacks.current_player_summary
                                ? callbacks.current_player_summary(target_player)
                                : tr("Current assignment");
    replacement_preview->setText(
        tr("Player %1 currently uses: %2\nWill switch to: %3")
            .arg(target_player + 1)
            .arg(current, target_layout));
    assign_btn->setText(tr("Use for Player %1").arg(target_player + 1));
    assign_btn->setEnabled(mode >= 0);
}

// -----------------------------------------------------------------------------
// JoyCon2EntryControl
// -----------------------------------------------------------------------------

JoyCon2EntryControl::JoyCon2EntryControl(InputCommon::JoyCon2Ble* driver_,
                                         std::function<void()> on_open, QWidget* parent)
    : QWidget(parent), driver{driver_} {
    setProperty("spotlightTransparent", true);
    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(10);

    status_label = Spotlight::SettingsPage::Text(tr("Not connected"), 12, 500);
    Spotlight::SetTextColor(status_label, Spotlight::Color::TextMuted());

    open_btn = new Spotlight::PillButton(
        tr("Set up Joy-Con 2"), QStringLiteral("game-controller"),
        Spotlight::PillButton::Kind::Control, 34, this);
    connect(open_btn, &QAbstractButton::clicked, this, [cb = std::move(on_open)] {
        if (cb) {
            cb();
        }
    });

    layout->addWidget(status_label);
    layout->addWidget(open_btn);

    refresh_timer.setInterval(1000);
    connect(&refresh_timer, &QTimer::timeout, this, &JoyCon2EntryControl::Refresh);
    refresh_timer.start();
    Refresh();
}

JoyCon2EntryControl::~JoyCon2EntryControl() = default;

void JoyCon2EntryControl::Refresh() {
    if (!driver) {
        status_label->setText(tr("Unavailable"));
        open_btn->setEnabled(false);
        return;
    }
    const auto snap = driver->GetSnapshot();
    const bool l = HandIsLive(snap.left.status);
    const bool r = HandIsLive(snap.right.status);
    if (l && r) {
        status_label->setText(tr("Left + Right live"));
        Spotlight::SetTextColor(status_label, Spotlight::Color::Success());
        open_btn->setText(tr("Manage Joy-Con 2"));
    } else if (l) {
        status_label->setText(tr("Left live"));
        Spotlight::SetTextColor(status_label, Spotlight::Color::Success());
        open_btn->setText(tr("Manage Joy-Con 2"));
    } else if (r) {
        status_label->setText(tr("Right live"));
        Spotlight::SetTextColor(status_label, Spotlight::Color::Success());
        open_btn->setText(tr("Manage Joy-Con 2"));
    } else {
        status_label->setText(tr("Not connected"));
        Spotlight::SetTextColor(status_label, Spotlight::Color::TextMuted());
        open_btn->setText(tr("Set up Joy-Con 2"));
    }
}

} // namespace JoyCon2UI
