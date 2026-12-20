// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <functional>

#include <QComboBox>
#include <QLabel>
#include <QPointer>
#include <QStackedWidget>
#include <QTimer>
#include <QWidget>

#include "input_common/drivers/joycon2_ble.h"
#include "lichii/configuration/joycon2_artwork.h"

namespace Spotlight {
class PillButton;
class StatusBanner;
} // namespace Spotlight

namespace JoyCon2UI {

struct PairJoyCon2Callbacks {
    std::function<QString(int player_index)> current_player_summary;
    std::function<bool()> is_global_motion_enabled;
    std::function<void()> enable_global_motion;
    /// pad_mode: 0 = Left only, 1 = Right only, 2 = Dual pair (L + R)
    std::function<bool(int player_index, int pad_mode)> assign_to_player;
    std::function<void()> close_page;
};

/// Guided full-page Joy-Con 2 Bluetooth setup flow hosted inside Settings -> Controls.
class PairJoyCon2Page final : public QWidget {
    Q_OBJECT

public:
    enum class Step : int {
        GetReady = 0,
        Connect = 1,
        Check = 2,
        Ready = 3,
    };

    explicit PairJoyCon2Page(InputCommon::JoyCon2Ble* driver, PairJoyCon2Callbacks callbacks,
                             QWidget* parent = nullptr);
    ~PairJoyCon2Page() override;

    void SetTargetPlayer(int player_index);
    int TargetPlayer() const { return target_player; }

    void OnPageActivated();
    void OnPageDeactivated();

    Step CurrentStep() const { return current_step; }
    JoyCon2HeroWidget* HeroWidget() const { return hero; }
    bool CanContinueToReady() const;
    bool IsButtonsOnlyConsented() const { return buttons_only_consented; }

    /// Public trigger helpers (also invoked by UI buttons) so tests can drive exact user actions.
    void RefreshFromBackend();
    void StartSearching();
    void ConfirmPendingCandidate();
    void RejectPendingCandidate();
    void ContinueSingleHand();
    void RetryUnverifiedMotion();
    void AcceptButtonsOnly();
    void AcceptSkipTilt();
    void GoBackToConnect();
    void GoToCheck();
    void GoToReady();
    void ApplyAssignment();
    void CancelFlow();

protected:
    void hideEvent(QHideEvent* event) override;

private:
    struct HandCardWidgets {
        QWidget* card{};
        QLabel* title{};
        QLabel* status{};
        QLabel* detail{};
        Spotlight::PillButton* action_btn{};
    };

    struct CheckRowWidgets {
        QWidget* row{};
        QLabel* title{};
        QLabel* button_status{};
        QLabel* motion_status{};
        JoyCon2TiltDial* dial{};
    };

    void BuildUi();
    QWidget* BuildStepStrip();
    HandCardWidgets BuildHandCard(const QString& side_title,
                                  InputCommon::Switch2::JoyCon2Side side);
    CheckRowWidgets BuildCheckRow(const QString& side_title,
                                  InputCommon::Switch2::JoyCon2Side side);
    QWidget* BuildGetReadyPane();
    QWidget* BuildConnectPane();
    QWidget* BuildCheckPane();
    QWidget* BuildReadyPane();

    void SetStep(Step step);
    void UpdateStepStrip();
    void UpdateHeroVisuals(const InputCommon::JoyCon2BleSnapshot& snap);
    void UpdateRecoveryBanner(const InputCommon::JoyCon2BleSnapshot& snap);
    void UpdateConnectPane(const InputCommon::JoyCon2BleSnapshot& snap);
    void UpdateCheckPane(const InputCommon::JoyCon2BleSnapshot& snap);
    void UpdateReadyPane(const InputCommon::JoyCon2BleSnapshot& snap);
    bool CanContinueFromCheck(const InputCommon::JoyCon2BleSnapshot& snap) const;
    int ActivePadMode(const InputCommon::JoyCon2BleSnapshot& snap) const;
    static QString SignalProximityText(s16 rssi);
    static QString OsBluetoothGuidance(const QString& platform,
                                       InputCommon::BluetoothAvailability avail);

    InputCommon::JoyCon2Ble* driver{};
    PairJoyCon2Callbacks callbacks;
    int target_player{0};
    Step current_step{Step::GetReady};
    bool single_hand_chosen{};
    bool buttons_only_consented{};
    bool skip_tilt_consented{};
    std::string pending_candidate_handle;
    bool auto_advanced_to_check{};
    QString assignment_error;

    std::array<QLabel*, 4> step_labels{};
    JoyCon2HeroWidget* hero{};
    Spotlight::StatusBanner* recovery_banner{};
    QWidget* recovery_actions_bar{};
    Spotlight::PillButton* open_bt_settings_btn{};
    Spotlight::PillButton* recheck_bt_btn{};
    QStackedWidget* panes{};

    // Step 1: Get ready
    Spotlight::PillButton* start_search_btn{};
    Spotlight::PillButton* ready_cancel_btn{};

    // Step 2: Connect
    QLabel* connect_heading{};
    QLabel* connect_instruction{};
    QWidget* candidate_card{};
    QLabel* candidate_title{};
    QLabel* candidate_detail{};
    Spotlight::PillButton* candidate_confirm_btn{};
    Spotlight::PillButton* candidate_reject_btn{};
    HandCardWidgets left_card{};
    HandCardWidgets right_card{};
    QLabel* connect_hint{};
    Spotlight::PillButton* rescan_btn{};
    Spotlight::PillButton* single_hand_btn{};
    Spotlight::PillButton* to_check_btn{};
    Spotlight::PillButton* connect_cancel_btn{};

    // Step 3: Check
    QLabel* check_heading{};
    QLabel* check_instruction{};
    Spotlight::StatusBanner* global_motion_banner{};
    QWidget* global_motion_actions{};
    Spotlight::PillButton* enable_motion_btn{};
    Spotlight::PillButton* skip_tilt_btn{};
    CheckRowWidgets left_check{};
    CheckRowWidgets right_check{};
    QWidget* motion_fallback_bar{};
    QLabel* motion_fallback_label{};
    Spotlight::PillButton* retry_motion_btn{};
    Spotlight::PillButton* use_buttons_only_btn{};
    Spotlight::PillButton* back_to_connect_btn{};
    Spotlight::PillButton* to_ready_btn{};

    // Step 4: Ready
    QLabel* ready_title{};
    QLabel* ready_capabilities{};
    QComboBox* player_combo{};
    QLabel* replacement_preview{};
    Spotlight::PillButton* back_to_check_btn{};
    Spotlight::PillButton* assign_btn{};
    Spotlight::PillButton* final_cancel_btn{};

    QTimer live_poll_timer;
};

/// Compact inline Controls row control displaying real Joy-Con 2 Bluetooth status and opening the
/// guided setup page for that player slot.
class JoyCon2EntryControl final : public QWidget {
    Q_OBJECT

public:
    explicit JoyCon2EntryControl(InputCommon::JoyCon2Ble* driver, std::function<void()> on_open,
                                 QWidget* parent = nullptr);
    ~JoyCon2EntryControl() override;

    void Refresh();

private:
    InputCommon::JoyCon2Ble* driver{};
    QLabel* status_label{};
    Spotlight::PillButton* open_btn{};
    QTimer refresh_timer;
};

} // namespace JoyCon2UI
