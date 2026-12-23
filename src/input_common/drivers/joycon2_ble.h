// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/common_types.h"
#include "common/param_package.h"
#include "input_common/drivers/joycon2_ble_transport.h"
#include "input_common/helpers/joycon2_rumble.h"
#include "input_common/helpers/switch2_protocol.h"
#include "input_common/input_engine.h"

namespace InputCommon {

enum class JoyCon2HandStatus : u8 {
    NotConnected,
    Connecting,
    Configuring,
    Connected,
    Error,
};

enum class JoyCon2MotionStatus : u8 {
    Unavailable,
    Waiting,
    ButtonsOnly,
    Live,
    Verified,
};

struct JoyCon2HandSnapshot {
    Switch2::JoyCon2Side side{Switch2::JoyCon2Side::Left};
    JoyCon2HandStatus status{JoyCon2HandStatus::NotConnected};
    JoyCon2MotionStatus motion_status{JoyCon2MotionStatus::Unavailable};
    std::string handle;
    std::string error_message;
    u32 buttons_mask{};
    f32 stick_x{};
    f32 stick_y{};
    f32 tilt_roll_deg{};
    f32 tilt_pitch_deg{};
    f32 motion_progress{};
    bool button_check_passed{};
    bool sl_check_passed{};
    bool sr_check_passed{};
    u64 report_count{};
    u16 battery_mv{};
};

struct JoyCon2BleSnapshot {
    BluetoothAvailability availability{BluetoothAvailability::Unknown};
    std::string availability_detail;
    std::string platform_name;
    bool scanning{};
    bool direct_conflict{};
    std::optional<JoyCon2BleCandidate> pending_candidate;
    JoyCon2HandSnapshot left{Switch2::JoyCon2Side::Left};
    JoyCon2HandSnapshot right{Switch2::JoyCon2Side::Right};
};

class JoyCon2Ble final : public InputEngine {
public:
    static constexpr int GripLeftButtonId = 0x100;
    static constexpr int GripRightButtonId = 0x101;
    static constexpr int ButtonCId = 0x102;

    explicit JoyCon2Ble(std::string engine);
    JoyCon2Ble(std::string engine, std::unique_ptr<JoyCon2BleTransport> transport,
               std::chrono::milliseconds stale_timeout = std::chrono::milliseconds{1800},
               std::chrono::milliseconds candidate_ttl = std::chrono::milliseconds{8000},
               std::chrono::milliseconds imu_fallback_timeout = std::chrono::milliseconds{1800});
    ~JoyCon2Ble() override;

    JoyCon2Ble(const JoyCon2Ble&) = delete;
    JoyCon2Ble& operator=(const JoyCon2Ble&) = delete;

    // InputEngine overrides
    std::vector<Common::ParamPackage> GetInputDevices() const override;
    ButtonMapping GetButtonMappingForDevice(const Common::ParamPackage& params) override;
    AnalogMapping GetAnalogMappingForDevice(const Common::ParamPackage& params) override;
    MotionMapping GetMotionMappingForDevice(const Common::ParamPackage& params) override;
    Common::Input::ButtonNames GetUIName(const Common::ParamPackage& params) const override;
    Common::Input::DriverResult SetVibration(
        const PadIdentifier& identifier, const Common::Input::VibrationStatus& vibration) override;
    bool IsVibrationEnabled(const PadIdentifier& identifier) override;
    bool IsVibrationStreamed(const PadIdentifier& identifier) override;
    bool HoldsVibration(const PadIdentifier& identifier,
                        Common::Input::VibrationSide side) override;

    // Session & guided pairing controls (safe to call from Qt UI thread)
    BluetoothAvailability RefreshBluetoothAvailability();
    bool StartDiscovery();
    void StopDiscovery();
    bool ConfirmCandidate(const std::string& handle);
    void RejectCandidate(const std::string& handle);
    void ClearIgnoredCandidates();
    void DisconnectHand(Switch2::JoyCon2Side side);
    void DisconnectAll();
    void ResetChecks();
    bool RetryMotion(Switch2::JoyCon2Side side);
    void SetPlayerLedIndex(int player_index);
    bool OpenOsBluetoothSettings();

    // Device parameter helpers for explicit Controls assignment
    Common::ParamPackage DeviceParamForSide(Switch2::JoyCon2Side side) const;
    Common::ParamPackage DeviceParamForPair() const;
    static PadIdentifier IdentifierForSide(Switch2::JoyCon2Side side);

    JoyCon2BleSnapshot GetSnapshot() const;
    void SetStateCallback(std::function<void()> callback);

    // Deterministic maintenance tick (also invoked automatically by background maintenance loop)
    void Tick();

private:
    using Clock = std::chrono::steady_clock;

    enum class HandshakeStage : u8 {
        None,
        ReadFactoryStick,
        ReadUserStick,
        ReadGyroBias,
        SetFeatureMask,
        EnableFeatures,
        SetMouseMask,
        EnableMouse,
        SetPlayerLed,
        Done,
    };

    /// Measures how often reports really arrive, to tell a slow controller from a lossy link.
    struct LinkCadence {
        void Add(Clock::time_point now, u32 counter, Switch2::JoyCon2Side side);

        Clock::time_point window_start{};
        Clock::time_point last{};
        std::chrono::seconds window{5};
        u32 last_counter{};
        u32 reports{};
        Clock::duration longest_wait{};
        std::array<u16, 256> counter_steps{};
    };

    struct HandSession {
        Switch2::JoyCon2Side side{Switch2::JoyCon2Side::Left};
        JoyCon2HandStatus status{JoyCon2HandStatus::NotConnected};
        JoyCon2MotionStatus motion_status{JoyCon2MotionStatus::Unavailable};
        std::string handle;
        std::string error_message;

        Switch2::StickCalibration stick_cal{};
        std::array<f32, 3> gyro_bias{};
        Switch2::ImuTimebase timebase{};

        HandshakeStage handshake{HandshakeStage::None};
        bool mouse_enabled{};
        Clock::time_point stage_sent_at{};
        int stage_retries{};
        u64 session_generation{};
        Clock::time_point connected_at{};
        Clock::time_point ready_at{};
        Clock::time_point motion_attempt_at{};
        Clock::time_point last_report_at{};
        bool received_any_report{};

        bool has_last_imu_timestamp{};
        u32 last_imu_timestamp{};
        u64 imu_measure_ticks{};
        Clock::time_point imu_measure_start{};
        bool imu_timebase_measured{};
        u64 zero_imu_reports{};
        u64 nonzero_imu_reports{};
        bool has_baseline_accel{};
        std::array<f32, 3> baseline_accel_unit{};
        f32 accumulated_gyro_deg{};
        f32 tilt_roll_deg{};
        f32 tilt_pitch_deg{};
        f32 motion_progress{};

        u32 buttons_mask{};
        f32 stick_x{};
        f32 stick_y{};
        bool button_check_passed{};
        bool sl_check_passed{};
        bool sr_check_passed{};
        u64 report_count{};
        u16 battery_mv{};
        LinkCadence cadence;
        Switch2::JoyCon2RumbleStream rumble;
    };

    /// A hand that dropped and may return without asking again (Eglantine#1320's recovery scan).
    struct Recovery {
        std::string handle;
        Clock::time_point until{};
    };

    struct TrackedCandidate {
        JoyCon2BleCandidate info;
        Clock::time_point last_seen{};
    };

    static std::size_t SideIndex(Switch2::JoyCon2Side side) noexcept {
        return static_cast<std::size_t>(side);
    }

    Common::ParamPackage BindingForSide(Switch2::JoyCon2Side side) const;
    void NotifyStateChanged();
    void MaintenanceLoop();

    // Transport callbacks
    void OnAvailability(BluetoothAvailability avail, std::string detail);
    void OnCandidate(const JoyCon2BleCandidate& candidate);
    void OnConnected(const std::string& handle, Switch2::JoyCon2Side side);
    void OnConnectFailed(const std::string& handle, std::string reason);
    void OnDisconnected(const std::string& handle, std::string reason);
    void OnInputReport(const std::string& handle, std::span<const u8> data);
    void OnCommandResponse(const std::string& handle, std::span<const u8> data);

    // Must be called with state_mutex held; returns optional outgoing command to send after unlock
    struct PendingWrite {
        std::string handle;
        std::vector<u8> payload;
    };
    std::optional<PendingWrite> BuildStageCommandLocked(HandSession& hand, Clock::time_point now);
    void AdvanceHandshakeLocked(HandSession& hand, std::vector<PendingWrite>& writes,
                                Clock::time_point now);
    void ResetHandStateLocked(HandSession& hand, JoyCon2HandStatus new_status,
                              std::string error_msg);
    void NeutralizeHand(Switch2::JoyCon2Side side);
    HandSession* HandForLocked(const PadIdentifier& identifier);
    /// Returns text for the player: how to bring the hand back, if it can come back.
    const char* BeginRecoveryLocked(const HandSession& hand);
    void UpdateRecovery();
    /// Returns true while a hand still has rumble to play or stop.
    bool SendRumble();

    std::unique_ptr<JoyCon2BleTransport> transport;
    std::chrono::milliseconds stale_timeout;
    std::chrono::milliseconds candidate_ttl;
    std::chrono::milliseconds imu_fallback_timeout;

    // Lock ordering: publish_mutex[side] -> state_mutex (never reversed).
    std::array<std::mutex, 2> publish_mutex;
    mutable std::mutex state_mutex;
    BluetoothAvailability availability{BluetoothAvailability::Unknown};
    std::string availability_detail;
    bool scanning{};
    std::array<std::optional<Recovery>, 2> recoveries;
    bool recovery_scanning{};
    Clock::time_point recovery_retry_at{};
    int player_led_index{0};
    std::array<HandSession, 2> hands{};
    std::unordered_map<std::string, TrackedCandidate> candidates;
    std::unordered_set<std::string> ignored_handles;

    std::mutex callback_mutex;
    std::function<void()> state_callback;

    std::mutex thread_mutex;
    std::condition_variable thread_cv;
    bool stopping{};
    bool rumble_requested{};
    std::thread maintenance_thread;
};

} // namespace InputCommon
