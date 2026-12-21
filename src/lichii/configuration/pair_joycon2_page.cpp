// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/configuration/pair_joycon2_page.h"

#include <QFrame>
#include <QHBoxLayout>
#include <QMetaObject>
#include <QPointer>
#include <QVBoxLayout>

#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace JoyCon2UI {

namespace {

using InputCommon::BluetoothAvailability;
using InputCommon::JoyCon2HandStatus;
using InputCommon::JoyCon2MotionStatus;
using InputCommon::Switch2::JoyCon2Side;

bool HandIsLive(JoyCon2HandStatus status) {
    return status == JoyCon2HandStatus::Connected;
}

bool HandIsBusy(JoyCon2HandStatus status) {
    return status == JoyCon2HandStatus::Connecting || status == JoyCon2HandStatus::Configuring;
}

bool NeedsSyncCue(const InputCommon::JoyCon2BleSnapshot& snap) {
    return snap.scanning && !snap.pending_candidate && !HandIsBusy(snap.left.status) &&
           !HandIsBusy(snap.right.status) && snap.left.status != JoyCon2HandStatus::Error &&
           snap.right.status != JoyCon2HandStatus::Error &&
           !(HandIsLive(snap.left.status) && HandIsLive(snap.right.status));
}

void StyleCardFrame(QWidget* frame, bool accent_border = false) {
    frame->setObjectName(QStringLiteral("jc2Card"));
    const QColor bg = accent_border ? Spotlight::Color::AccentSoft() : Spotlight::Color::Fill();
    const QColor border = accent_border ? Spotlight::Color::Accent() : Spotlight::Color::StrokeSubtle();
    frame->setStyleSheet(QStringLiteral("QWidget#jc2Card {"
                                        "  background-color: %1;"
                                        "  border: 1px solid %2;"
                                        "  border-radius: 14px;"
                                        "}")
                             .arg(Spotlight::CssColor(bg), Spotlight::CssColor(border)));
}

} // namespace

PairJoyCon2Page::PairJoyCon2Page(InputCommon::JoyCon2Ble* driver_, PairJoyCon2Callbacks callbacks_,
                                 QWidget* parent)
    : QWidget(parent), driver{driver_}, callbacks{std::move(callbacks_)} {
    setProperty("spotlightTransparent", true);
    BuildUi();

    if (driver) {
        QPointer<PairJoyCon2Page> self(this);
        driver->SetStateCallback([self]() {
            if (!self) {
                return;
            }
            QMetaObject::invokeMethod(
                self,
                [self]() {
                    if (self) {
                        self->RefreshFromBackend();
                    }
                },
                Qt::QueuedConnection);
        });
    }

    live_poll_timer.setInterval(50);
    connect(&live_poll_timer, &QTimer::timeout, this, &PairJoyCon2Page::RefreshFromBackend);
}

PairJoyCon2Page::~PairJoyCon2Page() {
    live_poll_timer.stop();
    if (driver) {
        driver->SetStateCallback({});
        driver->StopDiscovery();
    }
}

void PairJoyCon2Page::SetTargetPlayer(int player_index) {
    target_player = std::clamp(player_index, 0, 7);
    assignment_error.clear();
    if (player_combo && player_combo->currentIndex() != target_player) {
        player_combo->blockSignals(true);
        player_combo->setCurrentIndex(target_player);
        player_combo->blockSignals(false);
    }
    RefreshFromBackend();
}

void PairJoyCon2Page::OnPageActivated() {
    single_hand_chosen = false;
    buttons_only_consented = false;
    skip_tilt_consented = false;
    auto_advanced_to_check = false;
    assignment_error.clear();
    if (driver) {
        const auto avail = driver->RefreshBluetoothAvailability();
        const auto snap = driver->GetSnapshot();
        const bool left_live = HandIsLive(snap.left.status);
        const bool right_live = HandIsLive(snap.right.status);
        if (left_live && right_live) {
            SetStep(Step::Check);
        } else if (left_live || right_live) {
            SetStep(Step::Connect);
            if (!snap.direct_conflict && avail == BluetoothAvailability::Ready) {
                driver->ClearIgnoredCandidates();
                driver->StartDiscovery();
            }
        } else {
            SetStep(Step::GetReady);
        }
    } else {
        SetStep(Step::GetReady);
    }
    live_poll_timer.start();
    RefreshFromBackend();
}

void PairJoyCon2Page::OnPageDeactivated() {
    live_poll_timer.stop();
    if (driver) {
        driver->StopDiscovery();
    }
}

void PairJoyCon2Page::hideEvent(QHideEvent* event) {
    OnPageDeactivated();
    QWidget::hideEvent(event);
}

bool PairJoyCon2Page::CanContinueToReady() const {
    const auto snap = driver ? driver->GetSnapshot() : InputCommon::JoyCon2BleSnapshot{};
    return CanContinueFromCheck(snap);
}

void PairJoyCon2Page::BuildUi() {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(14);

    root->addWidget(BuildStepStrip());

    hero = new JoyCon2HeroWidget(this);
    root->addWidget(hero);

    recovery_banner = new Spotlight::StatusBanner();
    root->addWidget(recovery_banner);

    recovery_actions_bar = new QWidget(this);
    recovery_actions_bar->setProperty("spotlightTransparent", true);
    auto* rec_row = new QHBoxLayout(recovery_actions_bar);
    rec_row->setContentsMargins(0, 0, 0, 0);
    rec_row->setSpacing(10);

    open_bt_settings_btn = new Spotlight::PillButton(
        tr("Open Bluetooth settings"), QStringLiteral("arrow-square-out"),
        Spotlight::PillButton::Kind::Control, 34, recovery_actions_bar);
    connect(open_bt_settings_btn, &QAbstractButton::clicked, this, [this] {
        if (driver) {
            driver->OpenOsBluetoothSettings();
        }
    });

    recheck_bt_btn = new Spotlight::PillButton(
        tr("Check again"), QStringLiteral("arrow-clockwise"),
        Spotlight::PillButton::Kind::Accent, 34, recovery_actions_bar);
    connect(recheck_bt_btn, &QAbstractButton::clicked, this, [this] {
        if (driver) {
            const auto avail = driver->RefreshBluetoothAvailability();
            const auto snap = driver->GetSnapshot();
            if (current_step == Step::Connect && !snap.direct_conflict &&
                avail == BluetoothAvailability::Ready) {
                driver->StartDiscovery();
            }
            RefreshFromBackend();
        }
    });

    rec_row->addWidget(open_bt_settings_btn);
    rec_row->addWidget(recheck_bt_btn);
    rec_row->addStretch(1);
    recovery_actions_bar->hide();
    root->addWidget(recovery_actions_bar);

    panes = new QStackedWidget(this);
    panes->setProperty("spotlightTransparent", true);
    panes->addWidget(BuildGetReadyPane());
    panes->addWidget(BuildConnectPane());
    panes->addWidget(BuildCheckPane());
    panes->addWidget(BuildReadyPane());
    root->addWidget(panes, 1);

    UpdateStepStrip();
}

QWidget* PairJoyCon2Page::BuildStepStrip() {
    auto* strip = new QWidget(this);
    strip->setProperty("spotlightTransparent", true);
    auto* row = new QHBoxLayout(strip);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(16);

    const std::array<QString, 4> names{{
        tr("1. Get ready"),
        tr("2. Connect"),
        tr("3. Check"),
        tr("4. Ready"),
    }};

    for (std::size_t i = 0; i < names.size(); ++i) {
        auto* lbl = Spotlight::SettingsPage::Text(names[i], 12, 600);
        step_labels[i] = lbl;
        row->addWidget(lbl);
    }
    row->addStretch(1);
    return strip;
}

PairJoyCon2Page::HandCardWidgets PairJoyCon2Page::BuildHandCard(const QString& side_title,
                                                                JoyCon2Side side) {
    HandCardWidgets out{};
    out.card = new QWidget(this);
    StyleCardFrame(out.card, false);
    auto* box = new QVBoxLayout(out.card);
    box->setContentsMargins(14, 12, 14, 12);
    box->setSpacing(6);

    auto* top_row = new QHBoxLayout();
    top_row->setContentsMargins(0, 0, 0, 0);
    top_row->setSpacing(8);

    out.title = Spotlight::SettingsPage::Text(side_title, 13, 600);
    out.status = Spotlight::SettingsPage::Text(tr("Waiting"), 12, 600);
    top_row->addWidget(out.title);
    top_row->addStretch(1);
    top_row->addWidget(out.status);
    box->addLayout(top_row);

    out.detail = Spotlight::SettingsPage::Text(tr("Not connected"), 12, 400);
    Spotlight::SetTextColor(out.detail, Spotlight::Color::TextSecondary());
    out.detail->setWordWrap(true);
    box->addWidget(out.detail);

    auto* btn_row = new QHBoxLayout();
    btn_row->setContentsMargins(0, 2, 0, 0);
    out.action_btn = new Spotlight::PillButton(
        tr("Disconnect"), QString(), Spotlight::PillButton::Kind::Control, 30, out.card);
    connect(out.action_btn, &QAbstractButton::clicked, this, [this, side] {
        if (!driver) {
            return;
        }
        const auto snap = driver->GetSnapshot();
        const auto& hand = side == JoyCon2Side::Left ? snap.left : snap.right;
        driver->DisconnectHand(side);
        if (hand.status == JoyCon2HandStatus::Error && !snap.scanning) {
            driver->ClearIgnoredCandidates();
            driver->StartDiscovery();
        }
        RefreshFromBackend();
    });
    out.action_btn->hide();
    btn_row->addWidget(out.action_btn);
    btn_row->addStretch(1);
    box->addLayout(btn_row);

    return out;
}

PairJoyCon2Page::CheckRowWidgets PairJoyCon2Page::BuildCheckRow(const QString& side_title,
                                                                JoyCon2Side side) {
    CheckRowWidgets out{};
    out.row = new QWidget(this);
    StyleCardFrame(out.row, false);
    auto* h = new QHBoxLayout(out.row);
    h->setContentsMargins(14, 12, 14, 12);
    h->setSpacing(14);

    out.dial = new JoyCon2TiltDial(side, out.row);
    h->addWidget(out.dial, 0, Qt::AlignVCenter);

    auto* text_col = new QVBoxLayout();
    text_col->setContentsMargins(0, 0, 0, 0);
    text_col->setSpacing(4);

    out.title = Spotlight::SettingsPage::Text(side_title, 13, 600);
    out.button_status = Spotlight::SettingsPage::Text({}, 12, 500);
    out.button_status->setWordWrap(true);
    out.motion_status = Spotlight::SettingsPage::Text({}, 12, 500);
    out.motion_status->setWordWrap(true);

    text_col->addWidget(out.title);
    text_col->addWidget(out.button_status);
    text_col->addWidget(out.motion_status);
    h->addLayout(text_col, 1);

    return out;
}

QWidget* PairJoyCon2Page::BuildGetReadyPane() {
    auto* pane = new QWidget(this);
    pane->setProperty("spotlightTransparent", true);
    auto* layout = new QVBoxLayout(pane);
    layout->setContentsMargins(0, 4, 0, 0);
    layout->setSpacing(12);

    auto* heading = Spotlight::SettingsPage::Text(tr("Get both Joy-Con ready"), 16, 600);
    auto* body = Spotlight::SettingsPage::Text(
        tr("Lichii connects to them directly while it runs. Skip system Bluetooth pairing; "
           "detach both controllers from the console, grip, or straps, and close other apps using "
           "them. You confirm each controller before Lichii connects."),
        13, 400);
    body->setWordWrap(true);
    Spotlight::SetTextColor(body, Spotlight::Color::TextSoft());

    auto* session_note = Spotlight::SettingsPage::Note(
        tr("Direct session connection: controllers stay connected while Lichii stays open and do "
           "not change your system Bluetooth pairings or other players."));

    layout->addWidget(heading);
    layout->addWidget(body);
    layout->addWidget(session_note);

    auto* actions = new QHBoxLayout();
    actions->setContentsMargins(0, 6, 0, 0);
    actions->setSpacing(10);

    start_search_btn = new Spotlight::PillButton(
        tr("Start search"), QStringLiteral("game-controller"),
        Spotlight::PillButton::Kind::Accent, 38, pane);
    connect(start_search_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::StartSearching);

    ready_cancel_btn = new Spotlight::PillButton(
        tr("Cancel"), QString(), Spotlight::PillButton::Kind::Control, 38, pane);
    connect(ready_cancel_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::CancelFlow);

    actions->addWidget(start_search_btn);
    actions->addWidget(ready_cancel_btn);
    actions->addStretch(1);
    layout->addLayout(actions);
    layout->addStretch(1);

    return pane;
}

QWidget* PairJoyCon2Page::BuildConnectPane() {
    auto* pane = new QWidget(this);
    pane->setProperty("spotlightTransparent", true);
    auto* layout = new QVBoxLayout(pane);
    layout->setContentsMargins(0, 4, 0, 0);
    layout->setSpacing(10);

    connect_heading =
        Spotlight::SettingsPage::Text(tr("Hold SYNC on the left Joy-Con"), 15, 600);
    connect_heading->setWordWrap(true);
    layout->addWidget(connect_heading);

    connect_instruction = Spotlight::SettingsPage::Text(
        tr("Find the tiny round button just below the black magnet on the flat edge. Hold it "
           "until the four lights flash in sequence."),
        13, 400);
    connect_instruction->setWordWrap(true);
    Spotlight::SetTextColor(connect_instruction, Spotlight::Color::TextSoft());
    layout->addWidget(connect_instruction);

    // Explicit confirmation card shown whenever a nearby Joy-Con 2 pairing offer is detected
    candidate_card = new QWidget(pane);
    StyleCardFrame(candidate_card, true);
    auto* cand_row = new QHBoxLayout(candidate_card);
    cand_row->setContentsMargins(14, 12, 14, 12);
    cand_row->setSpacing(10);

    auto* cand_text = new QVBoxLayout();
    cand_text->setContentsMargins(0, 0, 0, 0);
    cand_text->setSpacing(2);
    candidate_title = Spotlight::SettingsPage::Text({}, 14, 600);
    candidate_detail = Spotlight::SettingsPage::Text({}, 12, 400);
    Spotlight::SetTextColor(candidate_detail, Spotlight::Color::TextSoft());
    cand_text->addWidget(candidate_title);
    cand_text->addWidget(candidate_detail);

    candidate_confirm_btn = new Spotlight::PillButton(
        tr("Connect"), QStringLiteral("check"), Spotlight::PillButton::Kind::Accent, 34,
        candidate_card);
    connect(candidate_confirm_btn, &QAbstractButton::clicked, this,
            &PairJoyCon2Page::ConfirmPendingCandidate);

    candidate_reject_btn = new Spotlight::PillButton(
        tr("Not mine, scan again"), QStringLiteral("x"), Spotlight::PillButton::Kind::Control, 34,
        candidate_card);
    connect(candidate_reject_btn, &QAbstractButton::clicked, this,
            &PairJoyCon2Page::RejectPendingCandidate);

    cand_row->addLayout(cand_text, 1);
    cand_row->addWidget(candidate_confirm_btn);
    cand_row->addWidget(candidate_reject_btn);
    candidate_card->hide();
    layout->addWidget(candidate_card);

    auto* cards_row = new QHBoxLayout();
    cards_row->setContentsMargins(0, 0, 0, 0);
    cards_row->setSpacing(12);
    left_card = BuildHandCard(tr("Left Joy-Con 2"), JoyCon2Side::Left);
    right_card = BuildHandCard(tr("Right Joy-Con 2"), JoyCon2Side::Right);
    cards_row->addWidget(left_card.card, 1);
    cards_row->addWidget(right_card.card, 1);
    layout->addLayout(cards_row);

    auto* actions = new QHBoxLayout();
    actions->setContentsMargins(0, 4, 0, 0);
    actions->setSpacing(10);

    connect_hint = Spotlight::SettingsPage::Text(tr("Either hand can go first"), 12, 500);
    Spotlight::SetTextColor(connect_hint, Spotlight::Color::TextMuted());

    rescan_btn = new Spotlight::PillButton(
        tr("Search again"), QStringLiteral("arrow-clockwise"),
        Spotlight::PillButton::Kind::Control, 36, pane);
    connect(rescan_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::StartSearching);
    rescan_btn->hide();

    single_hand_btn = new Spotlight::PillButton(
        tr("Use Left only"), QString(), Spotlight::PillButton::Kind::Control, 36, pane);
    connect(single_hand_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::ContinueSingleHand);
    single_hand_btn->hide();

    to_check_btn = new Spotlight::PillButton(
        tr("Continue to Check"), QStringLiteral("caret-right"),
        Spotlight::PillButton::Kind::Accent, 36, pane);
    connect(to_check_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::GoToCheck);
    to_check_btn->hide();

    connect_cancel_btn = new Spotlight::PillButton(
        tr("Cancel"), QString(), Spotlight::PillButton::Kind::Control, 36, pane);
    connect(connect_cancel_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::CancelFlow);

    actions->addWidget(connect_hint);
    actions->addWidget(rescan_btn);
    actions->addWidget(single_hand_btn);
    actions->addWidget(to_check_btn);
    actions->addStretch(1);
    actions->addWidget(connect_cancel_btn);
    layout->addLayout(actions);
    layout->addStretch(1);

    return pane;
}

QWidget* PairJoyCon2Page::BuildCheckPane() {
    auto* pane = new QWidget(this);
    pane->setProperty("spotlightTransparent", true);
    auto* layout = new QVBoxLayout(pane);
    layout->setContentsMargins(0, 4, 0, 0);
    layout->setSpacing(10);

    check_heading = Spotlight::SettingsPage::Text(tr("Check each hand"), 15, 600);
    check_heading->setWordWrap(true);
    layout->addWidget(check_heading);

    check_instruction = Spotlight::SettingsPage::Text(
        tr("Press L on the left and R on the right, then tilt each hand on its own."), 13, 400);
    check_instruction->setWordWrap(true);
    Spotlight::SetTextColor(check_instruction, Spotlight::Color::TextSoft());
    layout->addWidget(check_instruction);

    global_motion_banner = new Spotlight::StatusBanner();
    layout->addWidget(global_motion_banner);

    global_motion_actions = new QWidget(pane);
    global_motion_actions->setProperty("spotlightTransparent", true);
    auto* gm_row = new QHBoxLayout(global_motion_actions);
    gm_row->setContentsMargins(0, 0, 0, 0);
    gm_row->setSpacing(10);

    enable_motion_btn = new Spotlight::PillButton(
        tr("Turn on Motion"), QStringLiteral("check-circle"), Spotlight::PillButton::Kind::Accent,
        34, global_motion_actions);
    connect(enable_motion_btn, &QAbstractButton::clicked, this, [this] {
        if (callbacks.enable_global_motion) {
            callbacks.enable_global_motion();
        }
        skip_tilt_consented = false;
        RefreshFromBackend();
    });

    skip_tilt_btn = new Spotlight::PillButton(
        tr("Skip tilt"), QString(), Spotlight::PillButton::Kind::Control, 34,
        global_motion_actions);
    connect(skip_tilt_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::AcceptSkipTilt);

    gm_row->addWidget(enable_motion_btn);
    gm_row->addWidget(skip_tilt_btn);
    gm_row->addStretch(1);
    global_motion_actions->hide();
    layout->addWidget(global_motion_actions);

    auto* rows = new QHBoxLayout();
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(12);
    left_check = BuildCheckRow(tr("Left Joy-Con 2"), JoyCon2Side::Left);
    right_check = BuildCheckRow(tr("Right Joy-Con 2"), JoyCon2Side::Right);
    rows->addWidget(left_check.row, 1);
    rows->addWidget(right_check.row, 1);
    layout->addLayout(rows);

    // Independent motion fallback bar (Retry motion / explicit Use buttons only consent)
    motion_fallback_bar = new QWidget(pane);
    StyleCardFrame(motion_fallback_bar, false);
    auto* fb_row = new QHBoxLayout(motion_fallback_bar);
    fb_row->setContentsMargins(12, 8, 12, 8);
    fb_row->setSpacing(10);

    motion_fallback_label =
        Spotlight::SettingsPage::Text(tr("Motion not responding?"), 12, 600);
    motion_fallback_label->setWordWrap(true);
    Spotlight::SetTextColor(motion_fallback_label, Spotlight::Color::TextSecondary());

    retry_motion_btn = new Spotlight::PillButton(
        tr("Retry motion"), QStringLiteral("arrow-clockwise"),
        Spotlight::PillButton::Kind::Control, 32, motion_fallback_bar);
    connect(retry_motion_btn, &QAbstractButton::clicked, this,
            &PairJoyCon2Page::RetryUnverifiedMotion);

    use_buttons_only_btn = new Spotlight::PillButton(
        tr("Use buttons only"), QString(), Spotlight::PillButton::Kind::Control, 32,
        motion_fallback_bar);
    connect(use_buttons_only_btn, &QAbstractButton::clicked, this,
            &PairJoyCon2Page::AcceptButtonsOnly);

    fb_row->addWidget(motion_fallback_label, 1);
    fb_row->addWidget(retry_motion_btn);
    fb_row->addWidget(use_buttons_only_btn);
    motion_fallback_bar->hide();
    layout->addWidget(motion_fallback_bar);

    auto* actions = new QHBoxLayout();
    actions->setContentsMargins(0, 4, 0, 0);
    actions->setSpacing(10);

    back_to_connect_btn = new Spotlight::PillButton(
        tr("Back to Connect"), QStringLiteral("arrow-left"), Spotlight::PillButton::Kind::Control,
        36, pane);
    connect(back_to_connect_btn, &QAbstractButton::clicked, this,
            &PairJoyCon2Page::GoBackToConnect);

    to_ready_btn = new Spotlight::PillButton(
        tr("Continue"), QStringLiteral("caret-right"), Spotlight::PillButton::Kind::Accent, 36,
        pane);
    connect(to_ready_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::GoToReady);

    actions->addWidget(back_to_connect_btn);
    actions->addStretch(1);
    actions->addWidget(to_ready_btn);
    layout->addLayout(actions);
    layout->addStretch(1);

    return pane;
}

QWidget* PairJoyCon2Page::BuildReadyPane() {
    auto* pane = new QWidget(this);
    pane->setProperty("spotlightTransparent", true);
    auto* layout = new QVBoxLayout(pane);
    layout->setContentsMargins(0, 4, 0, 0);
    layout->setSpacing(12);

    auto* summary_card = new QWidget(pane);
    StyleCardFrame(summary_card, false);
    auto* box = new QVBoxLayout(summary_card);
    box->setContentsMargins(16, 14, 16, 14);
    box->setSpacing(8);

    ready_title = Spotlight::SettingsPage::Text(tr("Ready to assign"), 15, 600);
    ready_capabilities = Spotlight::SettingsPage::Text({}, 12, 500);
    Spotlight::SetTextColor(ready_capabilities, Spotlight::Color::TextSecondary());
    ready_capabilities->setWordWrap(true);

    auto* slot_row = new QHBoxLayout();
    slot_row->setContentsMargins(0, 4, 0, 0);
    slot_row->setSpacing(10);
    auto* slot_lbl = Spotlight::SettingsPage::Text(tr("Assign to player"), 13, 600);
    player_combo = new QComboBox(summary_card);
    for (int i = 0; i < 8; ++i) {
        player_combo->addItem(tr("Player %1").arg(i + 1));
    }
    player_combo->setCurrentIndex(target_player);
    connect(player_combo, &QComboBox::currentIndexChanged, this, [this](int idx) {
        target_player = std::clamp(idx, 0, 7);
        RefreshFromBackend();
    });
    slot_row->addWidget(slot_lbl);
    slot_row->addWidget(player_combo);
    slot_row->addStretch(1);

    replacement_preview = Spotlight::SettingsPage::Text({}, 12, 400);
    replacement_preview->setWordWrap(true);
    Spotlight::SetTextColor(replacement_preview, Spotlight::Color::TextSoft());

    box->addWidget(ready_title);
    box->addWidget(ready_capabilities);
    box->addLayout(slot_row);
    box->addWidget(replacement_preview);
    layout->addWidget(summary_card);

    auto* session_hint = Spotlight::SettingsPage::Note(
        tr("Saved controller profiles and system Bluetooth settings are not changed (assigning a "
           "later player slot may also connect preceding slots). Cancel keeps this player as it "
           "is."));
    layout->addWidget(session_hint);

    auto* actions = new QHBoxLayout();
    actions->setContentsMargins(0, 4, 0, 0);
    actions->setSpacing(10);

    assign_btn = new Spotlight::PillButton(
        tr("Use for Player 1"), QStringLiteral("check-circle"),
        Spotlight::PillButton::Kind::Accent, 38, pane);
    connect(assign_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::ApplyAssignment);

    back_to_check_btn = new Spotlight::PillButton(
        tr("Back"), QStringLiteral("arrow-left"), Spotlight::PillButton::Kind::Control, 38, pane);
    connect(back_to_check_btn, &QAbstractButton::clicked, this, [this] {
        assignment_error.clear();
        SetStep(Step::Check);
        RefreshFromBackend();
    });

    final_cancel_btn = new Spotlight::PillButton(
        tr("Cancel"), QString(), Spotlight::PillButton::Kind::Control, 38, pane);
    connect(final_cancel_btn, &QAbstractButton::clicked, this, &PairJoyCon2Page::CancelFlow);

    actions->addWidget(assign_btn);
    actions->addWidget(back_to_check_btn);
    actions->addStretch(1);
    actions->addWidget(final_cancel_btn);
    layout->addLayout(actions);
    layout->addStretch(1);

    return pane;
}

void PairJoyCon2Page::SetStep(Step step) {
    current_step = step;
    if (panes) {
        panes->setCurrentIndex(static_cast<int>(step));
    }
    UpdateStepStrip();
}

void PairJoyCon2Page::UpdateStepStrip() {
    const int active = static_cast<int>(current_step);
    for (int i = 0; i < 4; ++i) {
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

void PairJoyCon2Page::RetryUnverifiedMotion() {
    if (!driver) {
        return;
    }
    buttons_only_consented = false;
    const auto snap = driver->GetSnapshot();
    const int mode = ActivePadMode(snap);
    if ((mode == 2 || mode == 0) && HandIsLive(snap.left.status) &&
        snap.left.motion_status != JoyCon2MotionStatus::Verified) {
        driver->RetryMotion(JoyCon2Side::Left);
    }
    if ((mode == 2 || mode == 1) && HandIsLive(snap.right.status) &&
        snap.right.motion_status != JoyCon2MotionStatus::Verified) {
        driver->RetryMotion(JoyCon2Side::Right);
    }
    RefreshFromBackend();
}

void PairJoyCon2Page::AcceptButtonsOnly() {
    buttons_only_consented = true;
    RefreshFromBackend();
}

void PairJoyCon2Page::AcceptSkipTilt() {
    skip_tilt_consented = true;
    RefreshFromBackend();
}

void PairJoyCon2Page::GoBackToConnect() {
    single_hand_chosen = false;
    buttons_only_consented = false;
    skip_tilt_consented = false;
    assignment_error.clear();
    // Suppress automatic return to Check so users can reach per-hand Disconnect actions.
    auto_advanced_to_check = true;
    SetStep(Step::Connect);
    if (driver) {
        const auto snap = driver->GetSnapshot();
        if (!snap.direct_conflict && snap.availability == BluetoothAvailability::Ready &&
            !(HandIsLive(snap.left.status) && HandIsLive(snap.right.status))) {
            driver->StartDiscovery();
        }
    }
    RefreshFromBackend();
}

void PairJoyCon2Page::GoToCheck() {
    buttons_only_consented = false;
    skip_tilt_consented = false;
    if (driver) {
        driver->StopDiscovery();
        driver->ResetChecks();
    }
    SetStep(Step::Check);
    RefreshFromBackend();
}

void PairJoyCon2Page::GoToReady() {
    const auto snap = driver ? driver->GetSnapshot() : InputCommon::JoyCon2BleSnapshot{};
    if (!CanContinueFromCheck(snap)) {
        return;
    }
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
    const bool assigned =
        !callbacks.assign_to_player || callbacks.assign_to_player(target_player, pad_mode);
    if (!assigned) {
        assignment_error =
            tr("Could not assign Joy-Con 2 to Player %1. Choose another player slot or verify "
               "the controller style in Controls.")
                .arg(target_player + 1);
        RefreshFromBackend();
        return;
    }
    assignment_error.clear();
    driver->SetPlayerLedIndex(target_player);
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

bool PairJoyCon2Page::CanContinueFromCheck(const InputCommon::JoyCon2BleSnapshot& snap) const {
    const int mode = ActivePadMode(snap);
    if (mode < 0) {
        return false;
    }
    const bool global_motion =
        callbacks.is_global_motion_enabled ? callbacks.is_global_motion_enabled() : true;
    const bool sideways = (mode == 0 || mode == 1);

    const auto hand_ready = [&](const InputCommon::JoyCon2HandSnapshot& hand) {
        if (!HandIsLive(hand.status)) {
            return false;
        }
        const bool btn_ok =
            sideways ? (hand.sl_check_passed && hand.sr_check_passed) : hand.button_check_passed;
        if (!btn_ok) {
            return false;
        }
        if (!global_motion) {
            return skip_tilt_consented;
        }
        if (hand.motion_status == JoyCon2MotionStatus::Verified) {
            return true;
        }
        return buttons_only_consented;
    };

    if (mode == 2) {
        return hand_ready(snap.left) && hand_ready(snap.right);
    }
    if (mode == 0) {
        return hand_ready(snap.left);
    }
    return hand_ready(snap.right);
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
            return tr("Bluetooth is off. Turn it on in Windows Settings > Bluetooth & devices, "
                      "then select Check again.");
        }
        if (platform == QLatin1String("macOS")) {
            return tr("Bluetooth is off. Turn it on in System Settings > Bluetooth, then select "
                      "Check again.");
        }
        return tr("Bluetooth is off. Turn on your Bluetooth adapter in system settings "
                  "(or bluetoothctl power on), then select Check again.");
    }
    if (avail == BluetoothAvailability::PermissionDenied) {
        if (platform == QLatin1String("macOS")) {
            return tr("Lichii can't use Bluetooth. Enable Lichii in System Settings > Privacy & "
                      "Security > Bluetooth, then select Check again.");
        }
        if (platform == QLatin1String("Linux")) {
            return tr("Lichii can't use Bluetooth over BlueZ D-Bus. Check your desktop or Flatpak "
                      "Bluetooth permissions, then select Check again.");
        }
        return tr("Lichii can't use Bluetooth. Allow Lichii in Windows Privacy & security > "
                  "Bluetooth, then select Check again.");
    }
    return tr("No usable Bluetooth Low Energy adapter was detected on this machine. Other "
              "controllers (USB, SDL, or JoyCon2Link Direct) continue to work normally.");
}

void PairJoyCon2Page::RefreshFromBackend() {
    const auto snap = driver ? driver->GetSnapshot() : InputCommon::JoyCon2BleSnapshot{};
    const bool left_live = HandIsLive(snap.left.status);
    const bool right_live = HandIsLive(snap.right.status);

    // Re-arm auto-advance whenever fewer than two hands are connected so a newly completed
    // pair still advances smoothly, while an explicit Back to Connect stays on Connect.
    if (!(left_live && right_live)) {
        auto_advanced_to_check = false;
    }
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

    if (!assignment_error.isEmpty()) {
        recovery_banner->Set(assignment_error, Spotlight::StatusBanner::Tone::Warning);
        recovery_actions_bar->hide();
        start_search_btn->setEnabled(true);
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
        .tilt_roll_deg = snap.left.tilt_roll_deg,
    };
    HeroHandVisual rvis{
        .status = snap.right.status,
        .motion_status = snap.right.motion_status,
        .is_candidate = right_cand,
        .emphasized = true,
        .buttons_mask = snap.right.buttons_mask,
        .stick_x = snap.right.stick_x,
        .stick_y = snap.right.stick_y,
        .tilt_roll_deg = snap.right.tilt_roll_deg,
    };

    if (current_step == Step::Connect) {
        if (snap.pending_candidate) {
            // Keep the front + enlarged edge view visible so the player can compare the flashing
            // lip lights in their hand, while settling the SYNC press pulse.
            hero->SetPose(left_cand ? HeroPose::EdgeLeft : HeroPose::EdgeRight, false);
            hero->SetSearchCueActive(true);
            hero->SetSyncPulseActive(false);
        } else if (NeedsSyncCue(snap)) {
            hero->SetPose(left_live ? HeroPose::EdgeRight : HeroPose::EdgeLeft, true);
            hero->SetSearchCueActive(true);
            hero->SetSyncPulseActive(true);
        } else {
            hero->SetPose(HeroPose::FrontPair, false);
            hero->SetSearchCueActive(false);
            hero->SetSyncPulseActive(false);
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
        hero->SetSyncPulseActive(false);
    } else {
        lvis.emphasized = (current_step == Step::GetReady) || left_live;
        rvis.emphasized = (current_step == Step::GetReady) || right_live;
        hero->SetPose(HeroPose::FrontPair, false);
        hero->SetSearchCueActive(false);
        hero->SetSyncPulseActive(false);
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
    const bool bt_ready =
        !snap.direct_conflict && snap.availability == BluetoothAvailability::Ready;
    const bool left_busy = HandIsBusy(snap.left.status);
    const bool right_busy = HandIsBusy(snap.right.status);
    const bool left_error = snap.left.status == JoyCon2HandStatus::Error;
    const bool right_error = snap.right.status == JoyCon2HandStatus::Error;

    if (snap.pending_candidate) {
        pending_candidate_handle = snap.pending_candidate->handle;
        const bool is_left = snap.pending_candidate->side == JoyCon2Side::Left;
        connect_heading->setText(is_left ? tr("Is this your left Joy-Con?")
                                         : tr("Is this your right Joy-Con?"));
        connect_instruction->setText(
            is_left
                ? tr("Lichii found a left Joy-Con 2 nearby. Connect it if its lights are flashing "
                     "in your hand.")
                : tr("Lichii found a right Joy-Con 2 nearby. Connect it if its lights are flashing "
                     "in your hand."));
        candidate_title->setText(is_left ? tr("Joy-Con 2 (L)") : tr("Joy-Con 2 (R)"));
        candidate_detail->setText(
            tr("%1 · check the lights · not connected yet")
                .arg(SignalProximityText(snap.pending_candidate->rssi)));
        candidate_confirm_btn->setText(tr("Connect"));
        candidate_card->show();
    } else {
        pending_candidate_handle.clear();
        candidate_card->hide();

        if (left_busy || right_busy) {
            connect_heading->setText(left_busy && right_busy ? tr("Connecting both Joy-Con")
                                     : left_busy             ? tr("Connecting the left Joy-Con")
                                                             : tr("Connecting the right Joy-Con"));
            connect_instruction->setText(
                tr("Keep the controller nearby. No need to press SYNC again during setup."));
        } else if (left_error || right_error) {
            connect_heading->setText(left_error && right_error ? tr("Both Joy-Con connections failed")
                                     : left_error ? tr("Left Joy-Con connection failed")
                                                  : tr("Right Joy-Con connection failed"));
            connect_instruction->setText(
                tr("Select Try again on the controller below to search for it again."));
        } else if (left_live && right_live) {
            connect_heading->setText(tr("Both Joy-Con 2 controllers are connected"));
            connect_instruction->setText(
                tr("Continue to check buttons and independent motion on each hand."));
        } else if (left_live) {
            connect_heading->setText(tr("Now hold SYNC on the right Joy-Con"));
            connect_instruction->setText(
                tr("Same tiny button below the black magnet, this time above SL. Your left "
                   "Joy-Con stays connected meanwhile."));
        } else if (right_live) {
            connect_heading->setText(tr("Now hold SYNC on the left Joy-Con"));
            connect_instruction->setText(
                tr("Same tiny button below the black magnet, this time above SR. Your right "
                   "Joy-Con stays connected meanwhile."));
        } else {
            connect_heading->setText(tr("Hold SYNC on the left Joy-Con"));
            connect_instruction->setText(
                tr("Find the tiny round button just below the black magnet on the flat edge. Hold "
                   "it until the four lights flash in sequence."));
        }
    }

    // Determine which unconnected hand is the primary active search target
    const bool show_sync = NeedsSyncCue(snap);
    const bool searching_left = show_sync && !left_live;
    const bool searching_right = show_sync && left_live;

    const auto update_card = [&](HandCardWidgets& widgets,
                                 const InputCommon::JoyCon2HandSnapshot& hand, bool is_cand,
                                 bool is_primary_target, bool other_is_cand) {
        const bool live = HandIsLive(hand.status);
        const bool err = hand.status == JoyCon2HandStatus::Error;
        if (live) {
            const bool btn_only = hand.motion_status == JoyCon2MotionStatus::ButtonsOnly;
            widgets.status->setText(btn_only ? tr("Buttons only") : tr("Receiving input"));
            Spotlight::SetTextColor(
                widgets.status,
                btn_only ? Spotlight::Color::Warning() : Spotlight::Color::Success());
            widgets.detail->setText(btn_only ? tr("Connected · buttons & stick live")
                                             : tr("Connected · receiving input"));
            widgets.action_btn->setText(tr("Disconnect"));
            widgets.action_btn->show();
        } else if (is_cand) {
            widgets.status->setText(tr("Found"));
            Spotlight::SetTextColor(widgets.status, Spotlight::Color::Info());
            widgets.detail->setText(tr("Found · not connected yet"));
            widgets.action_btn->hide();
        } else if (hand.status == JoyCon2HandStatus::Connecting) {
            widgets.status->setText(tr("Connecting…"));
            Spotlight::SetTextColor(widgets.status, Spotlight::Color::Info());
            widgets.detail->setText(tr("Setting up direct Bluetooth session"));
            widgets.action_btn->setText(tr("Cancel"));
            widgets.action_btn->show();
        } else if (hand.status == JoyCon2HandStatus::Configuring) {
            widgets.status->setText(tr("Setting up…"));
            Spotlight::SetTextColor(widgets.status, Spotlight::Color::Info());
            widgets.detail->setText(tr("Finishing controller setup"));
            widgets.action_btn->setText(tr("Cancel"));
            widgets.action_btn->show();
        } else if (err) {
            widgets.status->setText(tr("Lost"));
            Spotlight::SetTextColor(widgets.status, Spotlight::Color::Warning());
            widgets.detail->setText(hand.error_message.empty()
                                        ? tr("Connection lost · buttons were released")
                                        : QString::fromStdString(hand.error_message));
            widgets.action_btn->setText(tr("Try again"));
            widgets.action_btn->show();
        } else if (is_primary_target) {
            widgets.status->setText(tr("Searching"));
            Spotlight::SetTextColor(widgets.status, Spotlight::Color::Info());
            widgets.detail->setText(tr("Looking for nearby controllers"));
            widgets.action_btn->hide();
        } else if (snap.scanning || other_is_cand) {
            widgets.status->setText(tr("Up next"));
            Spotlight::SetTextColor(widgets.status, Spotlight::Color::TextMuted());
            widgets.detail->setText(other_is_cand ? tr("Next")
                                                  : tr("Next, or start with this one"));
            widgets.action_btn->hide();
        } else {
            widgets.status->setText(tr("Paused"));
            Spotlight::SetTextColor(widgets.status, Spotlight::Color::TextMuted());
            widgets.detail->setText(bt_ready ? tr("Select Search again to scan")
                                             : tr("Waiting for Bluetooth"));
            widgets.action_btn->hide();
        }
    };

    update_card(left_card, snap.left, left_cand, searching_left, right_cand);
    update_card(right_card, snap.right, right_cand, searching_right, left_cand);

    const bool exactly_one_live = (left_live != right_live);
    const bool missing_a_hand = !(left_live && right_live);
    connect_hint->setVisible(!left_live && !right_live && show_sync);
    rescan_btn->setVisible(bt_ready && missing_a_hand && !snap.scanning && !snap.pending_candidate);
    single_hand_btn->setVisible(exactly_one_live && !snap.pending_candidate);
    if (exactly_one_live) {
        single_hand_btn->setText(left_live ? tr("Use left only") : tr("Use right only"));
    }
    to_check_btn->setVisible(left_live && right_live);
}

void PairJoyCon2Page::UpdateCheckPane(const InputCommon::JoyCon2BleSnapshot& snap) {
    const int mode = ActivePadMode(snap);
    const bool global_motion =
        callbacks.is_global_motion_enabled ? callbacks.is_global_motion_enabled() : true;
    const bool sideways = (mode == 0 || mode == 1);

    if (mode == 0) {
        check_heading->setText(tr("Left only: turn it sideways"));
        check_instruction->setText(
            tr("Press SL and SR on the top edge, then tilt it to verify motion. Some games need "
               "both hands."));
    } else if (mode == 1) {
        check_heading->setText(tr("Right only: turn it sideways"));
        check_instruction->setText(
            tr("Press SL and SR on the top edge, then tilt it to verify motion. Some games need "
               "both hands."));
    } else {
        check_heading->setText(tr("Check each hand"));
        check_instruction->setText(
            tr("Press L on the left and R on the right, then tilt each hand on its own."));
    }

    if (!global_motion) {
        global_motion_banner->Set(
            tr("Motion is off in Lichii. Tilt can't be checked while Motion is off. Your Joy-Con "
               "aren't at fault."),
            Spotlight::StatusBanner::Tone::Warning);
        global_motion_actions->show();
        skip_tilt_btn->setEnabled(!skip_tilt_consented);
        skip_tilt_btn->setText(skip_tilt_consented ? tr("Tilt skipped") : tr("Skip tilt"));
    } else {
        global_motion_banner->Set({}, Spotlight::StatusBanner::Tone::Info);
        global_motion_actions->hide();
    }

    const bool show_left = (mode == 2 || mode == 0);
    const bool show_right = (mode == 2 || mode == 1);

    left_check.row->setVisible(show_left);
    right_check.row->setVisible(show_right);

    const auto update_row = [&](CheckRowWidgets& widgets,
                                const InputCommon::JoyCon2HandSnapshot& hand,
                                const QString& pair_prompt, const QString& pair_verified) {
        const bool btn_ok =
            sideways ? (hand.sl_check_passed && hand.sr_check_passed) : hand.button_check_passed;
        if (!HandIsLive(hand.status)) {
            widgets.button_status->setText(tr("Disconnected — return to Connect to retry"));
            Spotlight::SetTextColor(widgets.button_status, Spotlight::Color::Warning());
            widgets.motion_status->setText(tr("Its buttons were released"));
            Spotlight::SetTextColor(widgets.motion_status, Spotlight::Color::TextMuted());
            widgets.dial->SetMotionState(JoyCon2MotionStatus::Unavailable, 0.0f, 0.0f, 0.0f,
                                         global_motion);
            return;
        }

        if (sideways) {
            if (hand.sl_check_passed && hand.sr_check_passed) {
                widgets.button_status->setText(tr("✓ SL and SR verified"));
                Spotlight::SetTextColor(widgets.button_status, Spotlight::Color::Success());
            } else if (hand.sl_check_passed) {
                widgets.button_status->setText(tr("✓ SL verified · Press SR on the top edge"));
                Spotlight::SetTextColor(widgets.button_status, Spotlight::Color::Info());
            } else if (hand.sr_check_passed) {
                widgets.button_status->setText(tr("✓ SR verified · Press SL on the top edge"));
                Spotlight::SetTextColor(widgets.button_status, Spotlight::Color::Info());
            } else {
                widgets.button_status->setText(tr("Press SL and SR on the top edge"));
                Spotlight::SetTextColor(widgets.button_status, Spotlight::Color::TextSoft());
            }
        } else if (btn_ok) {
            widgets.button_status->setText(pair_verified);
            Spotlight::SetTextColor(widgets.button_status, Spotlight::Color::Success());
        } else {
            widgets.button_status->setText(pair_prompt);
            Spotlight::SetTextColor(widgets.button_status, Spotlight::Color::TextSoft());
        }

        if (!global_motion) {
            widgets.motion_status->setText(
                skip_tilt_consented ? tr("Tilt skipped (Motion off in Lichii)")
                                    : tr("Motion is off in Lichii"));
            Spotlight::SetTextColor(widgets.motion_status, Spotlight::Color::Warning());
        } else {
            switch (hand.motion_status) {
            case JoyCon2MotionStatus::Verified:
                widgets.motion_status->setText(tr("✓ Verified by movement"));
                Spotlight::SetTextColor(widgets.motion_status, Spotlight::Color::Success());
                break;
            case JoyCon2MotionStatus::Live:
                widgets.motion_status->setText(
                    buttons_only_consented ? tr("Receiving · using buttons only")
                                           : tr("Receiving · tilt it"));
                Spotlight::SetTextColor(widgets.motion_status,
                                        buttons_only_consented ? Spotlight::Color::Warning()
                                                               : Spotlight::Color::Info());
                break;
            case JoyCon2MotionStatus::ButtonsOnly:
                widgets.motion_status->setText(
                    tr("Tilt isn't changing · buttons only available"));
                Spotlight::SetTextColor(widgets.motion_status, Spotlight::Color::Warning());
                break;
            case JoyCon2MotionStatus::Waiting:
            case JoyCon2MotionStatus::Unavailable:
            default:
                widgets.motion_status->setText(
                    buttons_only_consented ? tr("No motion · using buttons only") : tr("Waiting"));
                Spotlight::SetTextColor(widgets.motion_status,
                                        buttons_only_consented ? Spotlight::Color::Warning()
                                                               : Spotlight::Color::TextMuted());
                break;
            }
        }
        widgets.dial->SetMotionState(hand.motion_status, hand.tilt_roll_deg, hand.tilt_pitch_deg,
                                     hand.motion_progress, global_motion);
    };

    if (show_left) {
        update_row(left_check, snap.left, tr("Press L on the left"), tr("✓ L shoulder verified"));
    }
    if (show_right) {
        update_row(right_check, snap.right, tr("Press R on the right"),
                   tr("✓ R shoulder verified"));
    }

    // Show independent motion fallback bar whenever global motion is on and any active hand's
    // tilt is not yet verified.
    const bool left_unverified =
        show_left && HandIsLive(snap.left.status) &&
        snap.left.motion_status != JoyCon2MotionStatus::Verified;
    const bool right_unverified =
        show_right && HandIsLive(snap.right.status) &&
        snap.right.motion_status != JoyCon2MotionStatus::Verified;
    const bool any_unverified = global_motion && (left_unverified || right_unverified);

    motion_fallback_bar->setVisible(any_unverified);
    if (any_unverified) {
        const bool any_stuck =
            (left_unverified && snap.left.motion_status == JoyCon2MotionStatus::ButtonsOnly) ||
            (right_unverified && snap.right.motion_status == JoyCon2MotionStatus::ButtonsOnly);
        if (buttons_only_consented) {
            if (left_unverified && right_unverified) {
                motion_fallback_label->setText(
                    tr("NO MOTION · BOTH HANDS — Some games need motion to play."));
            } else if (left_unverified) {
                motion_fallback_label->setText(
                    tr("NO MOTION · LEFT HAND — Some games need motion on both hands."));
            } else {
                motion_fallback_label->setText(
                    tr("NO MOTION · RIGHT HAND — Some games need motion on both hands."));
            }
            Spotlight::SetTextColor(motion_fallback_label, Spotlight::Color::Warning());
            use_buttons_only_btn->setEnabled(false);
            use_buttons_only_btn->setText(tr("Using buttons only"));
        } else {
            if (any_stuck) {
                motion_fallback_label->setText(
                    tr("Tilt isn't changing. Retry motion, or explicitly choose Use buttons only."));
                Spotlight::SetTextColor(motion_fallback_label, Spotlight::Color::Warning());
            } else {
                motion_fallback_label->setText(
                    tr("Motion not responding? Tilt each hand, retry motion, or use buttons only."));
                Spotlight::SetTextColor(motion_fallback_label, Spotlight::Color::TextSecondary());
            }
            use_buttons_only_btn->setEnabled(true);
            use_buttons_only_btn->setText(tr("Use buttons only"));
        }
    }

    to_ready_btn->setEnabled(CanContinueFromCheck(snap));
}

void PairJoyCon2Page::UpdateReadyPane(const InputCommon::JoyCon2BleSnapshot& snap) {
    const int mode = ActivePadMode(snap);
    const bool global_motion =
        callbacks.is_global_motion_enabled ? callbacks.is_global_motion_enabled() : true;

    QString target_layout;
    QStringList caps;
    caps.append(tr("Buttons & sticks"));

    const bool l_verified = snap.left.motion_status == JoyCon2MotionStatus::Verified;
    const bool r_verified = snap.right.motion_status == JoyCon2MotionStatus::Verified;

    if (mode == 2) {
        ready_title->setText(tr("Ready for Player %1").arg(target_player + 1));
        target_layout = tr("Dual Joy-Con · Joy-Con 2 pair (L + R) (Bluetooth)");
        if (!global_motion) {
            caps.append(tr("Motion off in Controls"));
        } else if (l_verified && r_verified) {
            caps.append(tr("Independent Left + Right motion"));
        } else if (l_verified && !r_verified) {
            caps.append(tr("No motion · right hand"));
        } else if (!l_verified && r_verified) {
            caps.append(tr("No motion · left hand"));
        } else {
            caps.append(tr("Buttons & sticks only (no motion)"));
        }
    } else if (mode == 0) {
        ready_title->setText(tr("Ready for Player %1 (Left sideways)").arg(target_player + 1));
        target_layout = tr("Left Joy-Con · Joy-Con 2 (L) (Bluetooth)");
        caps.append(!global_motion ? tr("Motion off in Controls")
                    : l_verified   ? tr("Single-hand motion")
                                   : tr("Buttons & stick only (no motion)"));
    } else if (mode == 1) {
        ready_title->setText(tr("Ready for Player %1 (Right sideways)").arg(target_player + 1));
        target_layout = tr("Right Joy-Con · Joy-Con 2 (R) (Bluetooth)");
        caps.append(!global_motion ? tr("Motion off in Controls")
                    : r_verified   ? tr("Single-hand motion")
                                   : tr("Buttons & stick only (no motion)"));
    } else {
        ready_title->setText(tr("No Joy-Con 2 connected"));
        target_layout = tr("Reconnect at least one controller");
    }
    caps.append(tr("Connected to Lichii for this session"));
    ready_capabilities->setText(caps.join(QStringLiteral(" · ")));

    const QString current = callbacks.current_player_summary
                                ? callbacks.current_player_summary(target_player)
                                : tr("Current assignment");
    replacement_preview->setText(
        tr("Now (Player %1): %2\nAfter: %3")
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
        tr("Pair Joy-Con 2"), QStringLiteral("game-controller"),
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
        open_btn->setText(tr("Pair Joy-Con 2"));
    }
}

} // namespace JoyCon2UI
