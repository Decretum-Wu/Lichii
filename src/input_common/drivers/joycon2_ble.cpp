// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/joycon2_optical_trace.h"
#include "common/joycon2link_optical.h"
#include "common/logging.h"
#include "common/settings_input.h"
#include "input_common/drivers/joycon2_ble.h"
#include "input_common/drivers/joycon2link.h"

namespace InputCommon {

namespace {

namespace Optical = Common::JoyCon2LinkOptical;

using Settings::NativeButton::Values;

struct ButtonBinding {
    Values button;
    u32 mask;
};

constexpr std::array LeftButtons{
    ButtonBinding{Values::Minus, Switch2::Button::Minus},
    ButtonBinding{Values::LStick, Switch2::Button::LeftStick},
    ButtonBinding{Values::Screenshot, Switch2::Button::Capture},
    ButtonBinding{Values::DDown, Switch2::Button::Down},
    ButtonBinding{Values::DUp, Switch2::Button::Up},
    ButtonBinding{Values::DRight, Switch2::Button::Right},
    ButtonBinding{Values::DLeft, Switch2::Button::Left},
    ButtonBinding{Values::SRLeft, Switch2::Button::SR_L},
    ButtonBinding{Values::SLLeft, Switch2::Button::SL_L},
    ButtonBinding{Values::L, Switch2::Button::L},
    ButtonBinding{Values::ZL, Switch2::Button::ZL},
};

constexpr std::array RightButtons{
    ButtonBinding{Values::Y, Switch2::Button::Y},
    ButtonBinding{Values::X, Switch2::Button::X},
    ButtonBinding{Values::B, Switch2::Button::B},
    ButtonBinding{Values::A, Switch2::Button::A},
    ButtonBinding{Values::SRRight, Switch2::Button::SR_R},
    ButtonBinding{Values::SLRight, Switch2::Button::SL_R},
    ButtonBinding{Values::R, Switch2::Button::R},
    ButtonBinding{Values::ZR, Switch2::Button::ZR},
    ButtonBinding{Values::Plus, Switch2::Button::Plus},
    ButtonBinding{Values::RStick, Switch2::Button::RightStick},
    ButtonBinding{Values::Home, Switch2::Button::Home},
};

constexpr std::chrono::milliseconds TickInterval{50};
constexpr std::chrono::microseconds RumbleInterval{Switch2::JoyCon2RumbleStream::PacketUs};
constexpr std::chrono::seconds RecoveryTime{45};
constexpr std::chrono::seconds RecoveryScanRetry{5};
constexpr std::chrono::milliseconds StageTimeout{450};
constexpr int MaxStageRetries = 2;
constexpr u64 MaxMotionDeltaUs = 250'000;
constexpr f32 RadToDeg = 180.0f / std::numbers::pi_v<f32>;

std::span<const ButtonBinding> ButtonsForSide(Switch2::JoyCon2Side side) {
    return side == Switch2::JoyCon2Side::Left ? std::span<const ButtonBinding>{LeftButtons}
                                              : std::span<const ButtonBinding>{RightButtons};
}

u16 ProductIdForSide(Switch2::JoyCon2Side side) {
    return side == Switch2::JoyCon2Side::Left ? Switch2::JoyCon2LeftProductId
                                              : Switch2::JoyCon2RightProductId;
}

Switch2::StickCalibration DefaultStickCalibration() {
    return Switch2::StickCalibration{
        .x = {.neutral = 0x800, .max = 0x600, .min = 0x600},
        .y = {.neutral = 0x800, .max = 0x600, .min = 0x600},
    };
}

u64 MicrosecondsOf(std::chrono::steady_clock::time_point time) {
    return static_cast<u64>(
        std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count());
}

bool Normalize3(const std::array<f32, 3>& v, std::array<f32, 3>& out) {
    const f32 mag = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (mag < 0.2f) {
        return false;
    }
    out = {v[0] / mag, v[1] / mag, v[2] / mag};
    return true;
}

} // namespace

PadIdentifier JoyCon2Ble::IdentifierForSide(Switch2::JoyCon2Side side) {
    const auto guid = side == Switch2::JoyCon2Side::Left
                          ? Common::UUID{"4a32424c-0000-0000-0000-000000000001"}
                          : Common::UUID{"4a32424c-0000-0000-0000-000000000002"};
    return {.guid = guid, .port = 0, .pad = SideIndex(side)};
}

JoyCon2Ble::JoyCon2Ble(std::string engine)
    : JoyCon2Ble(std::move(engine), CreateNativeJoyCon2BleTransport()) {}

JoyCon2Ble::JoyCon2Ble(std::string engine, std::unique_ptr<JoyCon2BleTransport> transport_,
                       std::chrono::milliseconds stale_timeout_,
                       std::chrono::milliseconds candidate_ttl_,
                       std::chrono::milliseconds imu_fallback_timeout_)
    : InputEngine(std::move(engine)), transport{std::move(transport_)},
      stale_timeout{stale_timeout_}, candidate_ttl{candidate_ttl_},
      imu_fallback_timeout{imu_fallback_timeout_} {
    hands[0].side = Switch2::JoyCon2Side::Left;
    hands[0].stick_cal = DefaultStickCalibration();
    hands[1].side = Switch2::JoyCon2Side::Right;
    hands[1].stick_cal = DefaultStickCalibration();

    for (const auto side : {Switch2::JoyCon2Side::Left, Switch2::JoyCon2Side::Right}) {
        const auto id = IdentifierForSide(side);
        PreSetController(id);
        for (const auto& binding : ButtonsForSide(side)) {
            PreSetButton(id, static_cast<int>(binding.button));
        }
        if (side == Switch2::JoyCon2Side::Left) {
            PreSetButton(id, GripLeftButtonId);
        } else {
            PreSetButton(id, GripRightButtonId);
            PreSetButton(id, ButtonCId);
        }
        PreSetAxis(id, 0);
        PreSetAxis(id, 1);
        PreSetMotion(id, 0);
    }

    if (transport) {
        transport->SetCallbacks(JoyCon2BleTransportCallbacks{
            .on_availability =
                [this](BluetoothAvailability avail, std::string detail) {
                    OnAvailability(avail, std::move(detail));
                },
            .on_candidate =
                [this](const JoyCon2BleCandidate& candidate) { OnCandidate(candidate); },
            .on_connected =
                [this](const std::string& handle, Switch2::JoyCon2Side side) {
                    OnConnected(handle, side);
                },
            .on_input_report =
                [this](const std::string& handle, std::span<const u8> data) {
                    OnInputReport(handle, data);
                },
            .on_command_response =
                [this](const std::string& handle, std::span<const u8> data) {
                    OnCommandResponse(handle, data);
                },
            .on_disconnected =
                [this](const std::string& handle, std::string reason) {
                    OnDisconnected(handle, std::move(reason));
                },
            .on_connect_failed =
                [this](const std::string& handle, std::string reason) {
                    OnConnectFailed(handle, std::move(reason));
                },
        });
    }

    maintenance_thread = std::thread([this] { MaintenanceLoop(); });
}

JoyCon2Ble::~JoyCon2Ble() {
    {
        std::scoped_lock lock{thread_mutex};
        stopping = true;
    }
    thread_cv.notify_all();
    if (maintenance_thread.joinable()) {
        maintenance_thread.join();
    }
    if (transport) {
        transport->SetCallbacks({});
        transport->StopScan();
        std::array<std::string, 2> handles;
        {
            std::scoped_lock lock{state_mutex};
            handles[0] = hands[0].handle;
            handles[1] = hands[1].handle;
        }
        for (const auto& h : handles) {
            if (!h.empty()) {
                transport->Disconnect(h);
            }
        }
        transport.reset();
    }
    for (const auto& hand : hands) {
        Optical::Clear(SideIndex(hand.side), Optical::Source::Native);
    }
}

Common::ParamPackage JoyCon2Ble::BindingForSide(Switch2::JoyCon2Side side) const {
    return {
        {"engine", GetEngineName()},
        {"guid", IdentifierForSide(side).guid.RawString()},
        {"port", "0"},
        {"pad", std::to_string(SideIndex(side))},
    };
}

Common::ParamPackage JoyCon2Ble::DeviceParamForSide(Switch2::JoyCon2Side side) const {
    auto param = BindingForSide(side);
    param.Set("display", side == Switch2::JoyCon2Side::Left ? "Joy-Con 2 (L) (Bluetooth)"
                                                            : "Joy-Con 2 (R) (Bluetooth)");
    return param;
}

Common::ParamPackage JoyCon2Ble::DeviceParamForPair() const {
    auto pair = BindingForSide(Switch2::JoyCon2Side::Left);
    pair.Set("pad", 2);
    pair.Set("guid2", IdentifierForSide(Switch2::JoyCon2Side::Right).guid.RawString());
    pair.Set("display", "Joy-Con 2 Pair (L + R) (Bluetooth)");
    return pair;
}

std::vector<Common::ParamPackage> JoyCon2Ble::GetInputDevices() const {
    bool left_live{};
    bool right_live{};
    {
        std::scoped_lock lock{state_mutex};
        left_live = hands[0].status == JoyCon2HandStatus::Connected ||
                    hands[0].status == JoyCon2HandStatus::Configuring;
        right_live = hands[1].status == JoyCon2HandStatus::Connected ||
                     hands[1].status == JoyCon2HandStatus::Configuring;
    }
    std::vector<Common::ParamPackage> devices;
    if (left_live && right_live) {
        devices.push_back(DeviceParamForPair());
    }
    if (left_live) {
        devices.push_back(DeviceParamForSide(Switch2::JoyCon2Side::Left));
    }
    if (right_live) {
        devices.push_back(DeviceParamForSide(Switch2::JoyCon2Side::Right));
    }
    return devices;
}

ButtonMapping JoyCon2Ble::GetButtonMappingForDevice(const Common::ParamPackage& params) {
    const int side = params.Get("pad", -1);
    if (side < 0 || side > 2) {
        return {};
    }
    ButtonMapping mapping;
    for (const auto hand : {Switch2::JoyCon2Side::Left, Switch2::JoyCon2Side::Right}) {
        const int idx = static_cast<int>(SideIndex(hand));
        if (side != 2 && side != idx) {
            continue;
        }
        for (const auto& binding : ButtonsForSide(hand)) {
            auto param = BindingForSide(hand);
            param.Set("button", static_cast<int>(binding.button));
            mapping.emplace(binding.button, std::move(param));
        }
    }
    return mapping;
}

AnalogMapping JoyCon2Ble::GetAnalogMappingForDevice(const Common::ParamPackage& params) {
    const int side = params.Get("pad", -1);
    if (side < 0 || side > 2) {
        return {};
    }
    AnalogMapping mapping;
    for (const auto hand : {Switch2::JoyCon2Side::Left, Switch2::JoyCon2Side::Right}) {
        const int idx = static_cast<int>(SideIndex(hand));
        if (side == 2 || side == idx) {
            auto param = BindingForSide(hand);
            param.Set("axis_x", 0);
            param.Set("axis_y", 1);
            mapping.emplace(hand == Switch2::JoyCon2Side::Left ? Settings::NativeAnalog::LStick
                                                               : Settings::NativeAnalog::RStick,
                            std::move(param));
        }
    }
    return mapping;
}

MotionMapping JoyCon2Ble::GetMotionMappingForDevice(const Common::ParamPackage& params) {
    const int side = params.Get("pad", -1);
    if (side < 0 || side > 2) {
        return {};
    }
    MotionMapping mapping;
    for (const auto hand : {Switch2::JoyCon2Side::Left, Switch2::JoyCon2Side::Right}) {
        const int idx = static_cast<int>(SideIndex(hand));
        if (side == 2 || side == idx) {
            auto param = BindingForSide(hand);
            param.Set("motion", 0);
            mapping.emplace(hand == Switch2::JoyCon2Side::Left
                                ? Settings::NativeMotion::MotionLeft
                                : Settings::NativeMotion::MotionRight,
                            std::move(param));
        }
    }
    return mapping;
}

Common::Input::ButtonNames JoyCon2Ble::GetUIName(const Common::ParamPackage& params) const {
    using Common::Input::ButtonNames;
    const int button = params.Get("button", -1);
    if (button == GripLeftButtonId) {
        return ButtonNames::ButtonGL;
    }
    if (button == GripRightButtonId) {
        return ButtonNames::ButtonGR;
    }
    if (button == ButtonCId) {
        return ButtonNames::ButtonC;
    }
    return InputEngine::GetUIName(params);
}

JoyCon2Ble::HandSession* JoyCon2Ble::HandForLocked(const PadIdentifier& identifier) {
    for (auto& hand : hands) {
        if (identifier == IdentifierForSide(hand.side)) {
            return &hand;
        }
    }
    return nullptr;
}

Common::Input::DriverResult JoyCon2Ble::SetVibration(
    const PadIdentifier& identifier, const Common::Input::VibrationStatus& vibration) {
    const auto sample = Switch2::EncodeJoyCon2Rumble(
        vibration.low_amplitude, vibration.low_frequency, vibration.high_amplitude,
        vibration.high_frequency, vibration.nx2_mode2);
    bool has_work = false;
    {
        std::scoped_lock lock{state_mutex};
        auto* hand = HandForLocked(identifier);
        if (!hand) {
            return Common::Input::DriverResult::InvalidHandle;
        }
        if (hand->status != JoyCon2HandStatus::Connected) {
            return Common::Input::DriverResult::Success;
        }
        hand->rumble.Push(MicrosecondsOf(Clock::now()), sample);
        has_work = hand->rumble.HasWork();
    }
    if (has_work) {
        {
            std::scoped_lock lock{thread_mutex};
            rumble_requested = true;
        }
        thread_cv.notify_all();
    }
    return Common::Input::DriverResult::Success;
}

bool JoyCon2Ble::IsVibrationEnabled(const PadIdentifier& identifier) {
    std::scoped_lock lock{state_mutex};
    const auto* hand = HandForLocked(identifier);
    return hand && hand->status == JoyCon2HandStatus::Connected;
}

bool JoyCon2Ble::IsVibrationStreamed(const PadIdentifier&) {
    return true;
}

bool JoyCon2Ble::HoldsVibration(const PadIdentifier& identifier, Common::Input::VibrationSide) {
    std::scoped_lock lock{state_mutex};
    const auto* hand = HandForLocked(identifier);
    return hand && hand->rumble.Holds(MicrosecondsOf(Clock::now()));
}

bool JoyCon2Ble::SendRumble() {
    std::vector<std::pair<std::string, Switch2::JoyCon2RumblePacket>> packets;
    bool more = false;
    {
        std::scoped_lock lock{state_mutex};
        const u64 now = MicrosecondsOf(Clock::now());
        for (auto& hand : hands) {
            if (hand.status != JoyCon2HandStatus::Connected || !hand.rumble.HasWork()) {
                continue;
            }
            if (const auto packet = hand.rumble.NextPacket(now)) {
                packets.emplace_back(hand.handle, *packet);
            }
            more |= hand.rumble.HasWork();
        }
    }
    if (transport) {
        for (const auto& [handle, packet] : packets) {
            transport->WriteRumble(handle, packet);
        }
    }
    return more;
}

void JoyCon2Ble::LinkCadence::Add(Clock::time_point now, u32 counter, Switch2::JoyCon2Side side) {
    if (window_start == Clock::time_point{}) {
        window_start = last = now;
        last_counter = counter;
        return;
    }
    ++reports;
    ++counter_steps[std::min<u32>(counter - last_counter, 255)];
    longest_wait = std::max(longest_wait, now - last);
    last = now;
    last_counter = counter;
    const auto elapsed = now - window_start;
    if (elapsed < window) {
        return;
    }
    const auto usual = std::ranges::max_element(counter_steps) - counter_steps.begin();
    const auto largest = std::ranges::find_if(counter_steps.rbegin(), counter_steps.rend(),
                                              [](u16 seen) { return seen != 0; });
    LOG_INFO(Input,
             "Joy-Con 2 link {}: {:.1f} reports/s, longest wait {} ms, controller clock step "
             "usually {}, largest {}",
             side == Switch2::JoyCon2Side::Left ? "left" : "right",
             static_cast<f64>(reports) / std::chrono::duration<f64>(elapsed).count(),
             std::chrono::duration_cast<std::chrono::milliseconds>(longest_wait).count(), usual,
             counter_steps.rend() - largest - 1);
    *this = {.window_start = now,
             .last = now,
             .window = std::chrono::seconds{60},
             .last_counter = counter};
}

BluetoothAvailability JoyCon2Ble::RefreshBluetoothAvailability() {
    if (!transport) {
        return BluetoothAvailability::Unavailable;
    }
    const auto avail = transport->CheckAvailability();
    {
        std::scoped_lock lock{state_mutex};
        availability = avail;
    }
    NotifyStateChanged();
    return avail;
}

bool JoyCon2Ble::StartDiscovery() {
    if (!transport) {
        return false;
    }
    if (JoyCon2LinkDirectListening()) {
        NotifyStateChanged();
        return false;
    }
    const bool ok = transport->StartScan();
    {
        std::scoped_lock lock{state_mutex};
        scanning = ok;
    }
    NotifyStateChanged();
    return ok;
}

void JoyCon2Ble::StopDiscovery() {
    if (transport) {
        transport->StopScan();
    }
    {
        std::scoped_lock lock{state_mutex};
        scanning = false;
        recovery_scanning = false;
        candidates.clear();
    }
    NotifyStateChanged();
}

const char* JoyCon2Ble::BeginRecoveryLocked(const HandSession& hand) {
    if (hand.status != JoyCon2HandStatus::Connected) {
        return "";
    }
    recoveries[SideIndex(hand.side)] = Recovery{hand.handle, Clock::now() + RecoveryTime};
    LOG_INFO(Input, "Joy-Con 2 {} dropped, waiting {} s for its SYNC button",
             hand.side == Switch2::JoyCon2Side::Left ? "left" : "right", RecoveryTime.count());
    return " Hold SYNC on it to reconnect.";
}

void JoyCon2Ble::UpdateRecovery() {
    if (!transport) {
        return;
    }
    bool start = false;
    bool stop = false;
    {
        std::scoped_lock lock{state_mutex};
        const auto now = Clock::now();
        bool wanted = false;
        for (auto& recovery : recoveries) {
            if (recovery && now >= recovery->until) {
                recovery.reset();
            }
            wanted |= recovery.has_value();
        }
        wanted &= !JoyCon2LinkDirectListening();
        if (wanted && !scanning && !recovery_scanning && now >= recovery_retry_at) {
            start = recovery_scanning = true;
        } else if (!wanted && recovery_scanning) {
            recovery_scanning = false;
            stop = !scanning;
        }
    }
    if (start && !transport->StartScan()) {
        std::scoped_lock lock{state_mutex};
        recovery_scanning = false;
        recovery_retry_at = Clock::now() + RecoveryScanRetry;
    } else if (stop) {
        transport->StopScan();
    }
}

bool JoyCon2Ble::ConfirmCandidate(const std::string& handle) {
    if (!transport || JoyCon2LinkDirectListening()) {
        return false;
    }
    Switch2::JoyCon2Side side{};
    {
        std::scoped_lock lock{state_mutex};
        const auto it = candidates.find(handle);
        if (it == candidates.end()) {
            return false;
        }
        side = it->second.info.side;
        auto& hand = hands[SideIndex(side)];
        // Refuse duplicate connection on a side that is already connecting or live.
        if (hand.status == JoyCon2HandStatus::Connecting ||
            hand.status == JoyCon2HandStatus::Configuring ||
            hand.status == JoyCon2HandStatus::Connected) {
            return false;
        }
        const auto& other = hands[1 - SideIndex(side)];
        if (!other.handle.empty() && other.handle == handle) {
            return false;
        }
        ResetHandStateLocked(hand, JoyCon2HandStatus::Connecting, {});
        hand.handle = handle;
        candidates.erase(it);
    }
    NotifyStateChanged();

    if (!transport->Connect(handle, side)) {
        {
            std::scoped_lock lock{state_mutex};
            auto& hand = hands[SideIndex(side)];
            if (hand.handle == handle) {
                ResetHandStateLocked(hand, JoyCon2HandStatus::Error,
                                     "Could not start a Bluetooth connection to this controller.");
            }
        }
        NotifyStateChanged();
        return false;
    }
    return true;
}

void JoyCon2Ble::RejectCandidate(const std::string& handle) {
    {
        std::scoped_lock lock{state_mutex};
        ignored_handles.insert(handle);
        candidates.erase(handle);
    }
    NotifyStateChanged();
}

void JoyCon2Ble::ClearIgnoredCandidates() {
    {
        std::scoped_lock lock{state_mutex};
        ignored_handles.clear();
    }
    NotifyStateChanged();
}

void JoyCon2Ble::DisconnectHand(Switch2::JoyCon2Side side) {
    std::string handle_to_drop;
    {
        std::scoped_lock lock{state_mutex};
        auto& hand = hands[SideIndex(side)];
        recoveries[SideIndex(side)].reset();
        handle_to_drop = hand.handle;
        ResetHandStateLocked(hand, JoyCon2HandStatus::NotConnected, {});
    }
    NeutralizeHand(side);
    if (transport && !handle_to_drop.empty()) {
        transport->Disconnect(handle_to_drop);
    }
    NotifyStateChanged();
}

void JoyCon2Ble::DisconnectAll() {
    {
        std::scoped_lock lock{state_mutex};
        recoveries = {};
    }
    StopDiscovery();
    DisconnectHand(Switch2::JoyCon2Side::Left);
    DisconnectHand(Switch2::JoyCon2Side::Right);
}

void JoyCon2Ble::ResetChecks() {
    {
        std::scoped_lock lock{state_mutex};
        for (auto& hand : hands) {
            hand.button_check_passed = false;
            hand.sl_check_passed = false;
            hand.sr_check_passed = false;
            hand.has_baseline_accel = false;
            hand.accumulated_gyro_deg = 0.0f;
            hand.motion_progress = 0.0f;
            if (hand.motion_status == JoyCon2MotionStatus::Verified) {
                hand.motion_status = JoyCon2MotionStatus::Live;
            }
        }
    }
    NotifyStateChanged();
}

bool JoyCon2Ble::RetryMotion(Switch2::JoyCon2Side side) {
    std::optional<PendingWrite> write;
    {
        std::scoped_lock lock{state_mutex};
        auto& hand = hands[SideIndex(side)];
        if (hand.status != JoyCon2HandStatus::Connected || hand.handle.empty()) {
            return false;
        }
        const auto now = Clock::now();
        hand.zero_imu_reports = 0;
        hand.nonzero_imu_reports = 0;
        hand.has_last_imu_timestamp = false;
        hand.imu_measure_ticks = 0;
        hand.imu_timebase_measured = false;
        hand.has_baseline_accel = false;
        hand.accumulated_gyro_deg = 0.0f;
        hand.motion_progress = 0.0f;
        hand.motion_status = JoyCon2MotionStatus::Waiting;
        hand.motion_attempt_at = now;
        hand.handshake = HandshakeStage::SetFeatureMask;
        hand.stage_retries = 0;
        write = BuildStageCommandLocked(hand, now);
    }
    bool ok = false;
    if (transport && write) {
        ok = transport->WriteCommand(write->handle, write->payload);
    }
    NotifyStateChanged();
    return ok;
}

void JoyCon2Ble::SetPlayerLedIndex(int player_index) {
    std::vector<PendingWrite> writes;
    {
        std::scoped_lock lock{state_mutex};
        player_led_index = std::clamp(player_index, 0, 7);
        for (const auto& hand : hands) {
            if (hand.status == JoyCon2HandStatus::Connected && !hand.handle.empty()) {
                writes.push_back(PendingWrite{
                    .handle = hand.handle,
                    .payload = Switch2::BuildPlayerLedCommand(player_led_index,
                                                              Switch2::Transport::Ble),
                });
            }
        }
    }
    if (transport) {
        for (const auto& w : writes) {
            transport->WriteCommand(w.handle, w.payload);
        }
    }
}

bool JoyCon2Ble::OpenOsBluetoothSettings() {
    return transport ? transport->OpenOsBluetoothSettings() : false;
}

JoyCon2BleSnapshot JoyCon2Ble::GetSnapshot() const {
    JoyCon2BleSnapshot snap;
    snap.platform_name = transport ? transport->PlatformName() : "Unsupported";
    snap.direct_conflict = JoyCon2LinkDirectListening();

    std::scoped_lock lock{state_mutex};
    snap.availability = availability;
    snap.availability_detail = availability_detail;
    snap.scanning = scanning;

    const TrackedCandidate* best = nullptr;
    for (const auto& [handle, tracked] : candidates) {
        const auto& hand = hands[SideIndex(tracked.info.side)];
        if (hand.status == JoyCon2HandStatus::Connecting ||
            hand.status == JoyCon2HandStatus::Configuring ||
            hand.status == JoyCon2HandStatus::Connected) {
            continue;
        }
        if (!best || tracked.info.rssi > best->info.rssi) {
            best = &tracked;
        }
    }
    if (best) {
        snap.pending_candidate = best->info;
    }

    const auto fill_hand = [](const HandSession& src) {
        return JoyCon2HandSnapshot{
            .side = src.side,
            .status = src.status,
            .motion_status = src.motion_status,
            .handle = src.handle,
            .error_message = src.error_message,
            .buttons_mask = src.buttons_mask,
            .stick_x = src.stick_x,
            .stick_y = src.stick_y,
            .tilt_roll_deg = src.tilt_roll_deg,
            .tilt_pitch_deg = src.tilt_pitch_deg,
            .motion_progress = src.motion_progress,
            .button_check_passed = src.button_check_passed,
            .sl_check_passed = src.sl_check_passed,
            .sr_check_passed = src.sr_check_passed,
            .report_count = src.report_count,
            .battery_mv = src.battery_mv,
        };
    };
    snap.left = fill_hand(hands[0]);
    snap.right = fill_hand(hands[1]);
    return snap;
}

void JoyCon2Ble::SetStateCallback(std::function<void()> callback) {
    std::scoped_lock lock{callback_mutex};
    state_callback = std::move(callback);
}

void JoyCon2Ble::NotifyStateChanged() {
    std::function<void()> cb;
    {
        std::scoped_lock lock{callback_mutex};
        cb = state_callback;
    }
    if (cb) {
        cb();
    }
}

void JoyCon2Ble::NeutralizeHand(Switch2::JoyCon2Side side) {
    std::scoped_lock pub_lock{publish_mutex[SideIndex(side)]};
    ResetControllerInput(IdentifierForSide(side));
}

void JoyCon2Ble::ResetHandStateLocked(HandSession& hand, JoyCon2HandStatus new_status,
                                      std::string error_msg) {
    const auto side = hand.side;
    Optical::Clear(SideIndex(side), Optical::Source::Native);
    if (auto* trace = Common::JoyCon2OpticalTrace::Get()) {
        trace->Request(SideIndex(side), false);
    }
    const u64 next_generation = hand.session_generation + 1;
    hand = HandSession{};
    hand.side = side;
    hand.session_generation = next_generation;
    hand.status = new_status;
    hand.motion_status = JoyCon2MotionStatus::Unavailable;
    hand.error_message = std::move(error_msg);
    hand.stick_cal = DefaultStickCalibration();
}

void JoyCon2Ble::OnAvailability(BluetoothAvailability avail, std::string detail) {
    {
        std::scoped_lock lock{state_mutex};
        availability = avail;
        availability_detail = std::move(detail);
        if (avail != BluetoothAvailability::Ready) {
            scanning = false;
            recovery_scanning = false;
            candidates.clear();
        }
    }
    NotifyStateChanged();
}

void JoyCon2Ble::OnCandidate(const JoyCon2BleCandidate& candidate) {
    bool changed = false;
    bool returning = false;
    {
        std::scoped_lock lock{state_mutex};
        if (candidate.handle.empty()) {
            return;
        }
        const auto& recovery = recoveries[SideIndex(candidate.side)];
        returning = recovery && recovery->handle == candidate.handle && !candidate.remembered;
        if (!scanning && !(recovery_scanning && returning)) {
            return;
        }
        if (ignored_handles.contains(candidate.handle)) {
            return;
        }
        const auto& side_hand = hands[SideIndex(candidate.side)];
        if (side_hand.status == JoyCon2HandStatus::Connecting ||
            side_hand.status == JoyCon2HandStatus::Configuring ||
            side_hand.status == JoyCon2HandStatus::Connected) {
            return;
        }
        if (hands[0].handle == candidate.handle || hands[1].handle == candidate.handle) {
            return;
        }
        const bool is_new = !candidates.contains(candidate.handle);
        candidates[candidate.handle] = TrackedCandidate{
            .info = candidate,
            .last_seen = Clock::now(),
        };
        changed = is_new;
    }
    if (returning) {
        ConfirmCandidate(candidate.handle);
    } else if (changed) {
        NotifyStateChanged();
    }
}

void JoyCon2Ble::OnConnected(const std::string& handle, Switch2::JoyCon2Side side) {
    std::vector<PendingWrite> writes;
    bool accepted = false;
    {
        std::scoped_lock lock{state_mutex};
        auto& hand = hands[SideIndex(side)];
        if (hand.handle != handle || hand.status != JoyCon2HandStatus::Connecting) {
            return;
        }
        accepted = true;
        const auto now = Clock::now();
        hand.status = JoyCon2HandStatus::Configuring;
        hand.motion_status = JoyCon2MotionStatus::Waiting;
        hand.connected_at = now;
        hand.ready_at = now;
        hand.motion_attempt_at = now;
        hand.last_report_at = now;
        hand.handshake = HandshakeStage::ReadFactoryStick;
        hand.stage_retries = 0;
        if (auto write = BuildStageCommandLocked(hand, now)) {
            writes.push_back(std::move(*write));
        }
    }
    if (accepted) {
        if (transport) {
            for (const auto& w : writes) {
                transport->WriteCommand(w.handle, w.payload);
            }
        }
        NotifyStateChanged();
    }
}

void JoyCon2Ble::OnConnectFailed(const std::string& handle, std::string reason) {
    bool changed = false;
    Switch2::JoyCon2Side failed_side{};
    {
        std::scoped_lock lock{state_mutex};
        for (auto& hand : hands) {
            if (hand.handle == handle) {
                failed_side = hand.side;
                ResetHandStateLocked(
                    hand, JoyCon2HandStatus::Error,
                    reason.empty() ? "Could not connect to the controller." : std::move(reason));
                changed = true;
                break;
            }
        }
    }
    if (changed) {
        NeutralizeHand(failed_side);
        NotifyStateChanged();
    }
}

void JoyCon2Ble::OnDisconnected(const std::string& handle, std::string reason) {
    bool changed = false;
    Switch2::JoyCon2Side dropped_side{};
    {
        std::scoped_lock lock{state_mutex};
        for (auto& hand : hands) {
            if (hand.handle == handle) {
                dropped_side = hand.side;
                if (reason.empty()) {
                    reason = "Bluetooth connection lost.";
                }
                ResetHandStateLocked(hand, JoyCon2HandStatus::Error,
                                     reason + BeginRecoveryLocked(hand));
                changed = true;
                break;
            }
        }
    }
    if (changed) {
        NeutralizeHand(dropped_side);
        NotifyStateChanged();
    }
}

std::optional<JoyCon2Ble::PendingWrite> JoyCon2Ble::BuildStageCommandLocked(
    HandSession& hand, Clock::time_point now) {
    hand.stage_sent_at = now;
    const u8 features =
        Switch2::FeatureJoyCon2Ble | (hand.mouse_enabled ? Switch2::FeatureMouse : 0);
    switch (hand.handshake) {
    case HandshakeStage::ReadFactoryStick:
        return PendingWrite{
            .handle = hand.handle,
            .payload = Switch2::BuildFlashReadCommand(
                Switch2::FactoryLeftStickAddress, Switch2::FlashBlockSize, Switch2::Transport::Ble),
        };
    case HandshakeStage::ReadUserStick:
        return PendingWrite{
            .handle = hand.handle,
            .payload = Switch2::BuildFlashReadCommand(
                Switch2::UserLeftStickAddress, Switch2::FlashBlockSize, Switch2::Transport::Ble),
        };
    case HandshakeStage::ReadGyroBias:
        return PendingWrite{
            .handle = hand.handle,
            .payload = Switch2::BuildFlashReadCommand(
                Switch2::GyroBiasAddress, Switch2::FlashBlockSize, Switch2::Transport::Ble),
        };
    case HandshakeStage::SetFeatureMask:
    case HandshakeStage::SetMouseMask:
        return PendingWrite{
            .handle = hand.handle,
            .payload = Switch2::BuildSetFeatureMaskCommand(features, Switch2::Transport::Ble),
        };
    case HandshakeStage::EnableFeatures:
    case HandshakeStage::EnableMouse:
        return PendingWrite{
            .handle = hand.handle,
            .payload = Switch2::BuildEnableFeaturesCommand(features, Switch2::Transport::Ble),
        };
    case HandshakeStage::SetPlayerLed:
        return PendingWrite{
            .handle = hand.handle,
            .payload = Switch2::BuildPlayerLedCommand(player_led_index, Switch2::Transport::Ble),
        };
    case HandshakeStage::None:
    case HandshakeStage::Done:
    default:
        return std::nullopt;
    }
}

void JoyCon2Ble::AdvanceHandshakeLocked(HandSession& hand, std::vector<PendingWrite>& writes,
                                        Clock::time_point now) {
    hand.stage_retries = 0;
    switch (hand.handshake) {
    case HandshakeStage::ReadFactoryStick:
        hand.handshake = HandshakeStage::ReadUserStick;
        break;
    case HandshakeStage::ReadUserStick:
        // Left Joy-Con 2 factory gyro bias at 0x13040 is inverted, so only read it for Right.
        hand.handshake = hand.side == Switch2::JoyCon2Side::Right ? HandshakeStage::ReadGyroBias
                                                                  : HandshakeStage::SetFeatureMask;
        break;
    case HandshakeStage::ReadGyroBias:
        hand.handshake = HandshakeStage::SetFeatureMask;
        break;
    case HandshakeStage::SetFeatureMask:
        hand.handshake = HandshakeStage::EnableFeatures;
        break;
    case HandshakeStage::EnableFeatures:
        hand.handshake = HandshakeStage::SetPlayerLed;
        break;
    case HandshakeStage::SetMouseMask:
        hand.handshake = HandshakeStage::EnableMouse;
        break;
    case HandshakeStage::EnableMouse:
        hand.handshake = HandshakeStage::Done;
        return;
    case HandshakeStage::SetPlayerLed:
        hand.handshake = HandshakeStage::Done;
        if (hand.status == JoyCon2HandStatus::Configuring) {
            hand.status = JoyCon2HandStatus::Connected;
            hand.ready_at = now;
            recoveries[SideIndex(hand.side)].reset();
            writes.push_back(
                {.handle = hand.handle,
                 .payload = Switch2::BuildEnableGripButtonsCommand(Switch2::Transport::Ble)});
        }
        return;
    case HandshakeStage::None:
    case HandshakeStage::Done:
    default:
        return;
    }
    if (auto write = BuildStageCommandLocked(hand, now)) {
        writes.push_back(std::move(*write));
    }
}

void JoyCon2Ble::OnCommandResponse(const std::string& handle, std::span<const u8> data) {
    const auto parsed = Switch2::ParseCommandResponse(data);
    if (!parsed) {
        return;
    }
    std::vector<PendingWrite> writes;
    bool notify = false;
    {
        std::scoped_lock lock{state_mutex};
        HandSession* target = nullptr;
        for (auto& hand : hands) {
            if (hand.handle == handle) {
                target = &hand;
                break;
            }
        }
        if (!target || target->handshake == HandshakeStage::None ||
            target->handshake == HandshakeStage::Done) {
            return;
        }

        const auto now = Clock::now();
        bool matched = false;
        switch (target->handshake) {
        case HandshakeStage::ReadFactoryStick:
            if (const auto block = Switch2::ParseFlashReadResponse(
                    data, Switch2::FactoryLeftStickAddress, Switch2::FlashBlockSize)) {
                target->stick_cal = Switch2::ParseFactoryStickCalibration(*block);
                matched = true;
            }
            break;
        case HandshakeStage::ReadUserStick:
            if (const auto block = Switch2::ParseFlashReadResponse(
                    data, Switch2::UserLeftStickAddress, Switch2::FlashBlockSize)) {
                if (const auto user_cal = Switch2::ParseUserStickCalibration(*block)) {
                    target->stick_cal = *user_cal;
                }
                matched = true;
            }
            break;
        case HandshakeStage::ReadGyroBias:
            if (const auto block = Switch2::ParseFlashReadResponse(
                    data, Switch2::GyroBiasAddress, Switch2::FlashBlockSize)) {
                const auto bias = Switch2::ParseGyroBias(*block);
                if (Switch2::IsGyroBiasUsableForProduct(ProductIdForSide(target->side), bias)) {
                    target->gyro_bias = bias;
                }
                matched = true;
            }
            break;
        case HandshakeStage::SetFeatureMask:
        case HandshakeStage::SetMouseMask:
            if (parsed->command == 0x0C && parsed->subcommand == 0x02) {
                matched = true;
            }
            break;
        case HandshakeStage::EnableFeatures:
        case HandshakeStage::EnableMouse:
            if (parsed->command == 0x0C && parsed->subcommand == 0x04) {
                matched = true;
            }
            break;
        case HandshakeStage::SetPlayerLed:
            if (parsed->command == 0x09) {
                matched = true;
            }
            break;
        case HandshakeStage::None:
        case HandshakeStage::Done:
            break;
        }

        if (matched) {
            if (target->handshake == HandshakeStage::SetMouseMask ||
                target->handshake == HandshakeStage::EnableMouse) {
                if (auto* trace = Common::JoyCon2OpticalTrace::Get()) {
                    trace->Reply(SideIndex(target->side),
                                 target->handshake == HandshakeStage::SetMouseMask);
                }
            }
            AdvanceHandshakeLocked(*target, writes, now);
            notify = (target->handshake == HandshakeStage::Done);
        }
    }

    if (transport) {
        for (const auto& w : writes) {
            transport->WriteCommand(w.handle, w.payload);
        }
    }
    if (notify) {
        NotifyStateChanged();
    }
}

void JoyCon2Ble::OnInputReport(const std::string& handle, std::span<const u8> data) {
    const auto parsed = Switch2::ParseInputReport(data, Switch2::Transport::Ble);
    if (!parsed) {
        return;
    }

    Switch2::JoyCon2Side side{};
    u64 published_generation{};
    f32 stick_x{};
    f32 stick_y{};
    u32 buttons{};
    std::optional<BasicMotion> motion_out;
    bool state_notable = false;

    {
        std::scoped_lock lock{state_mutex};
        HandSession* target = nullptr;
        for (auto& hand : hands) {
            if (hand.handle == handle) {
                target = &hand;
                break;
            }
        }
        if (!target || (target->status != JoyCon2HandStatus::Configuring &&
                        target->status != JoyCon2HandStatus::Connected)) {
            return;
        }

        const auto now = Clock::now();
        side = target->side;
        target->last_report_at = now;
        target->received_any_report = true;
        target->report_count++;
        target->cadence.Add(now, parsed->counter, side);
        target->battery_mv = parsed->battery_mv;
        if (target->status == JoyCon2HandStatus::Configuring &&
            target->handshake == HandshakeStage::Done) {
            target->status = JoyCon2HandStatus::Connected;
            state_notable = true;
        }

        buttons = parsed->buttons;
        const bool buttons_changed = (target->buttons_mask != buttons);
        target->buttons_mask = buttons;

        const auto raw_stick = Switch2::JoyCon2StickForSide(*parsed, side);
        stick_x = Switch2::MapStickAxisFloat(raw_stick.x, target->stick_cal.x);
        stick_y = Switch2::MapStickAxisFloat(raw_stick.y, target->stick_cal.y);
        target->stick_x = stick_x;
        target->stick_y = stick_y;

        if (side == Switch2::JoyCon2Side::Left) {
            if ((buttons & (Switch2::Button::L | Switch2::Button::ZL)) != 0 &&
                !target->button_check_passed) {
                target->button_check_passed = true;
                state_notable = true;
            }
            if ((buttons & Switch2::Button::SL_L) != 0 && !target->sl_check_passed) {
                target->sl_check_passed = true;
                state_notable = true;
            }
            if ((buttons & Switch2::Button::SR_L) != 0 && !target->sr_check_passed) {
                target->sr_check_passed = true;
                state_notable = true;
            }
        } else {
            if ((buttons & (Switch2::Button::R | Switch2::Button::ZR)) != 0 &&
                !target->button_check_passed) {
                target->button_check_passed = true;
                state_notable = true;
            }
            if ((buttons & Switch2::Button::SL_R) != 0 && !target->sl_check_passed) {
                target->sl_check_passed = true;
                state_notable = true;
            }
            if ((buttons & Switch2::Button::SR_R) != 0 && !target->sr_check_passed) {
                target->sr_check_passed = true;
                state_notable = true;
            }
        }

        if (buttons_changed) {
            state_notable = true;
        }

        if (Switch2::HasNonZeroImuReading(*parsed)) {
            u64 delta_us = 0;
            if (target->has_last_imu_timestamp) {
                // Unsigned 32-bit difference wraps cleanly across 0xFFFFFFFF -> 0.
                const u32 delta_ticks = parsed->imu_timestamp - target->last_imu_timestamp;
                if (!target->imu_timebase_measured) {
                    target->imu_measure_ticks += delta_ticks;
                    const auto elapsed_ns = static_cast<u64>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            now - target->imu_measure_start)
                            .count());
                    if (elapsed_ns >= 1'000'000'000ULL) {
                        if (const auto est =
                                Switch2::EstimateImuTimebase(target->imu_measure_ticks, elapsed_ns)) {
                            target->timebase = *est;
                        }
                        target->imu_timebase_measured = true;
                    }
                }
                const u64 computed_us =
                    (static_cast<u64>(delta_ticks) * target->timebase.tenth_ns_per_tick) / 10000ULL;
                delta_us = computed_us < MaxMotionDeltaUs ? computed_us : 0;
            } else {
                target->imu_measure_start = now;
            }
            target->has_last_imu_timestamp = true;
            target->last_imu_timestamp = parsed->imu_timestamp;
            target->nonzero_imu_reports++;

            const auto body = Switch2::ConvertMotionToBodyFrame(
                *parsed, target->gyro_bias, target->timebase.gyro_coefficient);
            motion_out = BasicMotion{
                .gyro_x = body.gyro_turns_per_sec[0],
                .gyro_y = body.gyro_turns_per_sec[1],
                .gyro_z = body.gyro_turns_per_sec[2],
                .accel_x = body.accel_g[0],
                .accel_y = body.accel_g[1],
                .accel_z = body.accel_g[2],
                .delta_timestamp = delta_us,
            };

            const f32 raw_roll = std::clamp(
                std::atan2(body.accel_g[0], -body.accel_g[2]) * RadToDeg, -45.0f, 45.0f);
            const f32 raw_pitch = std::clamp(
                std::atan2(body.accel_g[1], -body.accel_g[2]) * RadToDeg, -45.0f, 45.0f);
            if (target->nonzero_imu_reports == 1) {
                target->tilt_roll_deg = raw_roll;
                target->tilt_pitch_deg = raw_pitch;
            } else {
                target->tilt_roll_deg = target->tilt_roll_deg * 0.7f + raw_roll * 0.3f;
                target->tilt_pitch_deg = target->tilt_pitch_deg * 0.7f + raw_pitch * 0.3f;
            }

            if (target->motion_status == JoyCon2MotionStatus::Unavailable ||
                target->motion_status == JoyCon2MotionStatus::Waiting ||
                target->motion_status == JoyCon2MotionStatus::ButtonsOnly) {
                target->motion_status = JoyCon2MotionStatus::Live;
                state_notable = true;
            }

            std::array<f32, 3> unit{};
            f32 angle_deg = 0.0f;
            if (Normalize3(body.accel_g, unit)) {
                if (!target->has_baseline_accel) {
                    target->baseline_accel_unit = unit;
                    target->has_baseline_accel = true;
                } else {
                    const f32 dot = std::clamp(
                        unit[0] * target->baseline_accel_unit[0] +
                            unit[1] * target->baseline_accel_unit[1] +
                            unit[2] * target->baseline_accel_unit[2],
                        -1.0f, 1.0f);
                    angle_deg = std::acos(dot) * RadToDeg;
                }
            }

            const f32 gyro_turns = std::sqrt(
                body.gyro_turns_per_sec[0] * body.gyro_turns_per_sec[0] +
                body.gyro_turns_per_sec[1] * body.gyro_turns_per_sec[1] +
                body.gyro_turns_per_sec[2] * body.gyro_turns_per_sec[2]);
            if (delta_us > 0) {
                target->accumulated_gyro_deg +=
                    gyro_turns * 360.0f * (static_cast<f32>(delta_us) / 1'000'000.0f);
            }

            if (target->motion_status == JoyCon2MotionStatus::Live) {
                const f32 progress = std::clamp(
                    std::max(angle_deg / 15.0f, target->accumulated_gyro_deg / 18.0f), 0.0f, 1.0f);
                target->motion_progress = std::max(target->motion_progress, progress);
                if (target->nonzero_imu_reports >= 2 &&
                    (angle_deg >= 15.0f || target->accumulated_gyro_deg >= 18.0f ||
                     gyro_turns >= 0.12f)) {
                    target->motion_status = JoyCon2MotionStatus::Verified;
                    target->motion_progress = 1.0f;
                    state_notable = true;
                }
            }
        } else {
            target->zero_imu_reports++;
            if (target->motion_status == JoyCon2MotionStatus::Waiting &&
                target->handshake == HandshakeStage::Done &&
                (target->zero_imu_reports >= 25 ||
                 now - target->motion_attempt_at >= imu_fallback_timeout)) {
                target->motion_status = JoyCon2MotionStatus::ButtonsOnly;
                state_notable = true;
            }
        }
        if (target->mouse_enabled) {
            const auto& optical = parsed->optical;
            const bool accepted = Optical::Publish(Optical::Source::Native, SideIndex(side),
                                                   optical.x, optical.y, optical.on_surface);
            if (auto* trace = Common::JoyCon2OpticalTrace::Get()) {
                const auto trigger =
                    side == Switch2::JoyCon2Side::Left ? Switch2::Button::ZL : Switch2::Button::ZR;
                trace->Report(SideIndex(side), optical.x, optical.y, optical.quality,
                              optical.distance, optical.on_surface, accepted,
                              (buttons & trigger) != 0,
                              motion_out ? motion_out->delta_timestamp : 0);
            }
        }
        published_generation = target->session_generation;
    }

    {
        // Serialize report publication with NeutralizeHand() and re-verify session generation so
        // a report parsed right before a disconnect can never restore input after neutralization.
        std::scoped_lock pub_lock{publish_mutex[SideIndex(side)]};
        bool still_active = false;
        {
            std::scoped_lock lock{state_mutex};
            const auto& hand = hands[SideIndex(side)];
            still_active =
                hand.session_generation == published_generation &&
                (hand.status == JoyCon2HandStatus::Configuring ||
                 hand.status == JoyCon2HandStatus::Connected);
        }
        if (still_active) {
            const auto id = IdentifierForSide(side);
            for (const auto& binding : ButtonsForSide(side)) {
                SetButton(id, static_cast<int>(binding.button), (buttons & binding.mask) != 0);
            }
            if (side == Switch2::JoyCon2Side::Left) {
                SetButton(id, GripLeftButtonId, (buttons & Switch2::Button::GL) != 0);
            } else {
                SetButton(id, GripRightButtonId, (buttons & Switch2::Button::GR) != 0);
                SetButton(id, ButtonCId, (buttons & Switch2::Button::C) != 0);
            }
            SetAxis(id, 0, stick_x);
            SetAxis(id, 1, stick_y);
            if (motion_out) {
                SetMotion(id, 0, *motion_out);
            }
        }
    }

    if (state_notable) {
        NotifyStateChanged();
    }
}

void JoyCon2Ble::Tick() {
    std::vector<PendingWrite> writes;
    std::vector<std::string> disconnects;
    std::vector<Switch2::JoyCon2Side> neutralized;
    bool notify = false;

    const auto now = Clock::now();
    {
        std::scoped_lock lock{state_mutex};
        // Expire stale BLE advertisements so controllers that exited SYNC mode disappear.
        for (auto it = candidates.begin(); it != candidates.end();) {
            if (now - it->second.last_seen > candidate_ttl) {
                it = candidates.erase(it);
                notify = true;
            } else {
                ++it;
            }
        }

        const auto first_report_timeout = stale_timeout * 2;
        const auto mouse_requests = Optical::Requested(Optical::Source::Native);
        for (auto& hand : hands) {
            if ((hand.status == JoyCon2HandStatus::Configuring ||
                 hand.status == JoyCon2HandStatus::Connected) &&
                hand.handshake != HandshakeStage::None && hand.handshake != HandshakeStage::Done &&
                now - hand.stage_sent_at >= StageTimeout) {
                if (hand.stage_retries < MaxStageRetries) {
                    hand.stage_retries++;
                    if (auto write = BuildStageCommandLocked(hand, now)) {
                        writes.push_back(std::move(*write));
                    }
                } else {
                    if (hand.handshake == HandshakeStage::SetFeatureMask ||
                        hand.handshake == HandshakeStage::EnableFeatures) {
                        // Feature enable was not acknowledged; keep buttons & sticks alive in
                        // buttons-only mode unless real non-zero IMU readings arrive anyway.
                        if (hand.motion_status == JoyCon2MotionStatus::Waiting) {
                            hand.motion_status = JoyCon2MotionStatus::ButtonsOnly;
                        }
                    }
                    AdvanceHandshakeLocked(hand, writes, now);
                    notify = true;
                }
            }

            if ((hand.status == JoyCon2HandStatus::Configuring ||
                 hand.status == JoyCon2HandStatus::Connected) &&
                hand.motion_status == JoyCon2MotionStatus::Waiting &&
                hand.handshake == HandshakeStage::Done &&
                now - hand.motion_attempt_at >= imu_fallback_timeout) {
                hand.motion_status = JoyCon2MotionStatus::ButtonsOnly;
                notify = true;
            }

            if ((hand.status == JoyCon2HandStatus::Connected ||
                 hand.status == JoyCon2HandStatus::Configuring) &&
                hand.received_any_report && now - hand.last_report_at > stale_timeout) {
                disconnects.push_back(hand.handle);
                neutralized.push_back(hand.side);
                ResetHandStateLocked(hand, JoyCon2HandStatus::Error,
                                     std::string{"Stopped receiving input from this controller."} +
                                         BeginRecoveryLocked(hand));
                notify = true;
            } else if (hand.status == JoyCon2HandStatus::Connected && !hand.received_any_report &&
                       now - hand.ready_at > first_report_timeout) {
                disconnects.push_back(hand.handle);
                neutralized.push_back(hand.side);
                ResetHandStateLocked(hand, JoyCon2HandStatus::Error,
                                     "Controller connected but did not send input reports.");
                notify = true;
            }
            if (hand.status != JoyCon2HandStatus::Connected ||
                hand.handshake != HandshakeStage::Done) {
                continue;
            }
            const auto index = SideIndex(hand.side);
            const bool requested = (mouse_requests & (1u << index)) != 0;
            if (requested == hand.mouse_enabled) {
                continue;
            }
            LOG_INFO(Input, "Joy-Con 2 optical request: hand={} enabled={}", index, requested);
            if (auto* trace = Common::JoyCon2OpticalTrace::Get()) {
                trace->Request(index, requested);
            }
            hand.mouse_enabled = requested;
            if (requested) {
                hand.handshake = HandshakeStage::SetMouseMask;
                if (auto write = BuildStageCommandLocked(hand, now)) {
                    writes.push_back(std::move(*write));
                }
            } else {
                Optical::Clear(index, Optical::Source::Native);
                writes.push_back({.handle = hand.handle,
                                  .payload = Switch2::BuildDisableFeaturesCommand(
                                      Switch2::FeatureMouse, Switch2::Transport::Ble)});
            }
        }
    }

    for (const auto side : neutralized) {
        NeutralizeHand(side);
    }
    if (transport) {
        for (const auto& h : disconnects) {
            if (!h.empty()) {
                transport->Disconnect(h);
            }
        }
        for (const auto& w : writes) {
            transport->WriteCommand(w.handle, w.payload);
        }
    }
    UpdateRecovery();
    if (notify) {
        NotifyStateChanged();
    }
}

void JoyCon2Ble::MaintenanceLoop() {
    std::unique_lock lock{thread_mutex};
    auto next_tick = Clock::now() + TickInterval;
    Clock::time_point next_rumble{};
    while (!stopping) {
        const bool rumbling = rumble_requested;
        thread_cv.wait_until(lock, rumbling ? std::min(next_tick, next_rumble) : next_tick,
                             [&] { return stopping || rumble_requested != rumbling; });
        if (stopping) {
            break;
        }
        const auto now = Clock::now();
        const bool send_rumble = rumble_requested && now >= next_rumble;
        const bool tick = now >= next_tick;
        if (send_rumble) {
            rumble_requested = false;
            next_rumble = std::max(next_rumble, now - RumbleInterval / 3) + RumbleInterval;
        }
        lock.unlock();
        const bool more_rumble = send_rumble && SendRumble();
        if (tick) {
            Tick();
            next_tick = Clock::now() + TickInterval;
        }
        lock.lock();
        rumble_requested |= more_rumble;
    }
}

} // namespace InputCommon
