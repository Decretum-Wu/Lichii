// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "common/input.h"
#include "common/joycon2link_optical.h"
#include "common/scope_exit.h"
#include "common/settings_input.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/resources/mouse/nmouse.h"
#include "input_common/drivers/joycon2_ble.h"
#include "input_common/drivers/joycon2_ble_winrt_lifecycle.h"
#include "input_common/helpers/switch2_protocol.h"
#include "input_common/input_poller.h"

namespace {

using namespace InputCommon;
using namespace InputCommon::Switch2;

void WriteLe16(std::vector<u8>& buf, std::size_t offset, u16 val) {
    buf[offset] = static_cast<u8>(val & 0xFF);
    buf[offset + 1] = static_cast<u8>((val >> 8) & 0xFF);
}

void WriteLe32(std::vector<u8>& buf, std::size_t offset, u32 val) {
    buf[offset] = static_cast<u8>(val & 0xFF);
    buf[offset + 1] = static_cast<u8>((val >> 8) & 0xFF);
    buf[offset + 2] = static_cast<u8>((val >> 16) & 0xFF);
    buf[offset + 3] = static_cast<u8>((val >> 24) & 0xFF);
}

void WriteStick12(std::vector<u8>& buf, std::size_t offset, u16 x, u16 y) {
    buf[offset] = static_cast<u8>(x & 0xFF);
    buf[offset + 1] = static_cast<u8>(((x >> 8) & 0x0F) | ((y & 0x0F) << 4));
    buf[offset + 2] = static_cast<u8>((y >> 4) & 0xFF);
}

std::vector<u8> MakeBleReport(JoyCon2Side side, u32 buttons, u16 stick_x, u16 stick_y,
                              u32 imu_timestamp, std::array<s16, 3> accel,
                              std::array<s16, 3> gyro) {
    std::vector<u8> report(63, 0);
    WriteLe32(report, 0, 1);
    WriteLe32(report, 4, buttons);
    if (side == JoyCon2Side::Left) {
        WriteStick12(report, 10, stick_x, stick_y);
    } else {
        WriteStick12(report, 13, stick_x, stick_y);
    }
    WriteLe16(report, 31, 3900);
    WriteLe32(report, 42, imu_timestamp);
    for (std::size_t i = 0; i < 3; ++i) {
        WriteLe16(report, 48 + i * 2, static_cast<u16>(accel[i]));
        WriteLe16(report, 54 + i * 2, static_cast<u16>(gyro[i]));
    }
    return report;
}

std::vector<u8> MakeFlashReply(u32 address, const std::array<u8, 64>& block) {
    std::vector<u8> resp(16 + block.size(), 0);
    resp[0] = 0x02;
    resp[1] = 0x01;
    resp[2] = 0x00;
    resp[3] = 0x04;
    resp[8] = 0x40;
    WriteLe32(resp, 12, address);
    std::copy(block.begin(), block.end(), resp.begin() + 16);
    return resp;
}

std::vector<u8> MakeAck(u8 cmd, u8 sub) {
    return {cmd, 0x01, 0x01, sub, 0x00, 0x00, 0x00, 0x00};
}

class MockJoyCon2Transport final : public JoyCon2BleTransport {
public:
    BluetoothAvailability availability{BluetoothAvailability::Ready};
    std::atomic_bool scanning{};
    bool auto_reply_handshake{true};
    bool reject_feature_enable{false};
    int open_settings_calls{};
    std::vector<std::string> connect_calls;
    std::vector<std::string> disconnect_calls;
    std::mutex writes_mutex;
    std::vector<std::pair<std::string, std::vector<u8>>> writes;
    std::vector<std::pair<std::string, std::vector<u8>>> rumble;
    JoyCon2BleTransportCallbacks cb;

    void SetCallbacks(JoyCon2BleTransportCallbacks callbacks_) override {
        cb = std::move(callbacks_);
    }

    BluetoothAvailability CheckAvailability() override {
        if (cb.on_availability) {
            cb.on_availability(availability, {});
        }
        return availability;
    }

    bool StartScan() override {
        if (availability != BluetoothAvailability::Ready) {
            return false;
        }
        scanning = true;
        return true;
    }

    void StopScan() override {
        scanning = false;
    }

    bool Connect(const std::string& handle, JoyCon2Side side) override {
        connect_calls.push_back(handle);
        if (cb.on_connected) {
            cb.on_connected(handle, side);
        }
        return true;
    }

    void Disconnect(const std::string& handle) override {
        disconnect_calls.push_back(handle);
    }

    bool WriteCommand(const std::string& handle, std::span<const u8> data) override {
        {
            std::scoped_lock lock{writes_mutex};
            writes.emplace_back(handle, std::vector<u8>(data.begin(), data.end()));
        }
        if (!auto_reply_handshake || !cb.on_command_response || data.size() < 4) {
            return true;
        }
        const u8 cmd = data[0];
        const u8 sub = data[3];
        if (cmd == 0x02 && sub == 0x04 && data.size() >= 16) {
            const u32 addr = static_cast<u32>(data[12]) | (static_cast<u32>(data[13]) << 8) |
                             (static_cast<u32>(data[14]) << 16) | (static_cast<u32>(data[15]) << 24);
            std::array<u8, 64> block{};
            block.fill(0xFF);
            if (addr == FactoryLeftStickAddress) {
                // Calibrated neutral=(0x800, 0x800), max=(0x400, 0x400), min=(0x400, 0x400)
                // Packed at offset 0x28..0x30 in factory block (9 bytes):
                block[0x28] = 0x00;
                block[0x29] = 0x08;
                block[0x2A] = 0x80;
                block[0x2B] = 0x00;
                block[0x2C] = 0x04;
                block[0x2D] = 0x40;
                block[0x2E] = 0x00;
                block[0x2F] = 0x04;
                block[0x30] = 0x40;
            } else if (addr == GyroBiasAddress) {
                block.fill(0x00);
            }
            cb.on_command_response(handle, MakeFlashReply(addr, block));
        } else if (cmd == 0x0C && !reject_feature_enable) {
            cb.on_command_response(handle, MakeAck(cmd, sub));
        } else if (cmd == 0x09) {
            cb.on_command_response(handle, MakeAck(cmd, sub));
        }
        return true;
    }

    void WriteRumble(const std::string& handle, std::span<const u8> data) override {
        std::scoped_lock lock{writes_mutex};
        rumble.emplace_back(handle, std::vector<u8>(data.begin(), data.end()));
    }

    std::vector<std::vector<u8>> RumbleFor(const std::string& handle) {
        std::scoped_lock lock{writes_mutex};
        std::vector<std::vector<u8>> result;
        for (const auto& [owner, packet] : rumble) {
            if (owner == handle) {
                result.push_back(packet);
            }
        }
        return result;
    }

    bool OpenOsBluetoothSettings() override {
        open_settings_calls++;
        return true;
    }

    std::string PlatformName() const override {
        return "Linux";
    }
};

} // namespace

TEST_CASE("JoyCon2Ble: candidate confirmation, reject, duplicate refusal and both orders",
          "[input_common]") {
    auto mock_ptr = std::make_unique<MockJoyCon2Transport>();
    auto* mock = mock_ptr.get();
    JoyCon2Ble driver{"joycon2ble", std::move(mock_ptr), std::chrono::milliseconds{5000},
                      std::chrono::milliseconds{8000}, std::chrono::milliseconds{500}};

    REQUIRE(driver.RefreshBluetoothAvailability() == BluetoothAvailability::Ready);
    REQUIRE(driver.StartDiscovery());
    REQUIRE(mock->scanning);

    // Advertise Right first (verify Right-first order works identically to Left-first).
    mock->cb.on_candidate({"right-a", JoyCon2Side::Right, -48});
    auto snap = driver.GetSnapshot();
    REQUIRE(snap.pending_candidate.has_value());
    REQUIRE(snap.pending_candidate->handle == "right-a");
    // Must not auto-connect before explicit confirmation!
    REQUIRE(mock->connect_calls.empty());

    // Rejecting "Not mine" suppresses that handle while keeping scan running.
    driver.RejectCandidate("right-a");
    mock->cb.on_candidate({"right-a", JoyCon2Side::Right, -48});
    REQUIRE_FALSE(driver.GetSnapshot().pending_candidate.has_value());

    // Another Right controller appears and is explicitly confirmed.
    mock->cb.on_candidate({"right-b", JoyCon2Side::Right, -52});
    REQUIRE(driver.ConfirmCandidate("right-b"));
    snap = driver.GetSnapshot();
    REQUIRE(snap.right.status == JoyCon2HandStatus::Connected);
    REQUIRE(snap.left.status == JoyCon2HandStatus::NotConnected);

    // Duplicate Right advertisement while Right is connected must be refused.
    mock->cb.on_candidate({"right-c", JoyCon2Side::Right, -40});
    REQUIRE_FALSE(driver.GetSnapshot().pending_candidate.has_value());

    // Now Left appears and is confirmed.
    mock->cb.on_candidate({"left-a", JoyCon2Side::Left, -50});
    REQUIRE(driver.ConfirmCandidate("left-a"));
    snap = driver.GetSnapshot();
    REQUIRE(snap.left.status == JoyCon2HandStatus::Connected);
    REQUIRE(snap.right.status == JoyCon2HandStatus::Connected);

    // Pair + Left + Right devices are exposed once both hands are live.
    const auto devices = driver.GetInputDevices();
    REQUIRE(devices.size() == 3);
    REQUIRE(devices[0].Get("pad", -1) == 2);
}

TEST_CASE("JoyCon2Ble: enable the optical rails only when the guest requests each hand",
          "[input_common][optical]") {
    namespace Optical = Common::JoyCon2LinkOptical;
    auto transport = std::make_unique<MockJoyCon2Transport>();
    auto* mock = transport.get();
    JoyCon2Ble driver{"joycon2ble", std::move(transport)};
    REQUIRE(driver.StartDiscovery());
    mock->cb.on_candidate({"left", JoyCon2Side::Left, -48});
    REQUIRE(driver.ConfirmCandidate("left"));
    mock->cb.on_candidate({"right", JoyCon2Side::Right, -48});
    REQUIRE(driver.ConfirmCandidate("right"));

    const auto features_sent = [&](const char* hand, u8 subcommand, u8 features) {
        std::scoped_lock lock{mock->writes_mutex};
        return std::ranges::any_of(mock->writes, [&](const auto& write) {
            const auto& bytes = write.second;
            return write.first == hand && bytes.size() == 12 && bytes[0] == 0x0C &&
                   bytes[3] == subcommand && bytes[8] == features;
        });
    };
    REQUIRE(features_sent("left", 4, 0xA7));
    REQUIRE_FALSE(features_sent("right", 4, 0xB7));
    Core::HID::EmulatedController p1{Core::HID::NpadIdType::Player1};
    Core::HID::EmulatedController p2{Core::HID::NpadIdType::Player2};
    SCOPE_EXIT {
        Optical::SetNativeFocus(false);
        p1.UnloadInput();
        p2.UnloadInput();
    };
    const auto mappings = driver.GetMotionMappingForDevice(driver.DeviceParamForPair());
    for (const auto& [hand, binding] : mappings) {
        p2.SetMotionParam(hand, binding);
    }
    Optical::SetNativeFocus(true);
    Optical::Request(0, false);
    driver.Tick();
    REQUIRE_FALSE(features_sent("left", 2, 0xB7));
    Optical::SetNativeFocus(false);
    for (const auto& [hand, binding] : mappings) {
        p1.SetMotionParam(hand, binding);
    }
    Optical::Request(0, true);
    driver.Tick();
    REQUIRE_FALSE(features_sent("left", 2, 0xB7));
    Optical::SetNativeFocus(true);
    Optical::Request(0, false);
    driver.Tick();
    REQUIRE(features_sent("left", 2, 0xB7));
    REQUIRE(features_sent("left", 4, 0xB7));
    REQUIRE_FALSE(features_sent("right", 4, 0xB7));
    Optical::Request(1, false);
    driver.Tick();
    REQUIRE(features_sent("right", 4, 0xB7));
    REQUIRE(Optical::Requested() == 0);

    const auto report = [&](JoyCon2Side hand, u16 x, u16 y, u16 distance, u16 quality = 0x113D) {
        auto data =
            MakeBleReport(hand, Button::L | Button::R, 0x800, 0x800, 1000, {0, 0, 4096}, {});
        WriteLe16(data, 0x10, x);
        WriteLe16(data, 0x12, y);
        WriteLe16(data, 0x14, quality);
        WriteLe16(data, 0x16, distance);
        mock->cb.on_input_report(hand == JoyCon2Side::Left ? "left" : "right", data);
    };
    const auto sample = [](std::size_t hand, u64& cursor) {
        const auto movement = Optical::Read(hand, cursor, false);
        REQUIRE(movement);
        cursor = movement->sequence;
        return *movement;
    };
    u64 left{}, right{}, pointer{};
    report(JoyCon2Side::Left, 0, 0, 0, 0);
    REQUIRE_FALSE(sample(0, left).on_surface);
    report(JoyCon2Side::Left, 65532, 90, 0x0080);
    report(JoyCon2Side::Right, 100, 4, 0x0091);
    REQUIRE(sample(0, left).on_surface);
    REQUIRE(sample(1, right).on_surface);
    REQUIRE(sample(1, pointer).dx == 0);
    report(JoyCon2Side::Left, 4, 86, 0x07B2);
    report(JoyCon2Side::Right, 95, 65534, 0x00FF);
    const auto l = sample(0, left);
    const auto r = sample(1, right);
    REQUIRE(l.dx == 8);
    REQUIRE(l.dy == -4);
    REQUIRE(r.dx == -5);
    REQUIRE(r.dy == -6);
    REQUIRE(sample(1, right).dy == 0);
    const auto delta = sample(1, pointer);
    Service::HID::NmouseWire::Pointer mouse;
    mouse.SetRange(1280, 720);
    mouse.MoveRelative(delta.dx, delta.dy);
    const auto position = mouse.Sample(0, 0, false, false, delta.on_surface);
    REQUIRE(position.x == 635);
    REQUIRE(position.y == 354);
    REQUIRE(sample(1, pointer).dx == 0);

    report(JoyCon2Side::Left, 900, 800, 0x0C0F);
    report(JoyCon2Side::Left, 300, 400, 0x0080);
    report(JoyCon2Side::Left, 303, 409, 0x0080);
    REQUIRE_FALSE(sample(0, left).on_surface);
    REQUIRE(sample(0, left).dy == 0);
    REQUIRE(sample(0, left).dy == 9);
    REQUIRE(sample(1, right).on_surface);
    REQUIRE_FALSE(Optical::Publish(Optical::Source::Direct, 1, 200, 100, false));
    Optical::Clear(1);
    REQUIRE(sample(1, right).on_surface);
    report(JoyCon2Side::Right, 0, 0, 0x00FF, 0);
    REQUIRE_FALSE(sample(1, right).on_surface);
    Optical::SetNativeFocus(false);
    driver.Tick();
    REQUIRE(features_sent("left", 5, 0x10));
    REQUIRE_FALSE(sample(0, left).on_surface);
    Optical::SetNativeFocus(true);
    Optical::Request(0, false);
    driver.Tick();
    report(JoyCon2Side::Left, 4000, 5000, 0x0080);
    const auto resumed = sample(0, left);
    REQUIRE(resumed.on_surface);
    REQUIRE(resumed.dx == 0);
    driver.DisconnectHand(JoyCon2Side::Left);
    REQUIRE_FALSE(sample(0, left).on_surface);
    p1.SetMotionParam(0, {});
    REQUIRE_FALSE(Optical::Read(0, left, true));
}

TEST_CASE("JoyCon2Ble: a slow rail stays down and moves independently between reports",
          "[input_common][optical]") {
    using namespace std::chrono_literals;
    namespace Optical = Common::JoyCon2LinkOptical;
    using Optical::Source;
    Optical::SetNativeFocus(true);
    SCOPE_EXIT {
        Optical::SetNativeFocus(false);
        std::scoped_lock lock{Optical::mutex};
        Optical::sources.fill(Source::Direct);
        Optical::samples = {};
        Optical::requested = {};
    };
    const auto age = [](std::size_t side, std::chrono::milliseconds dt) {
        std::scoped_lock lock{Optical::mutex};
        for (auto& report : Optical::samples[side]) {
            report.received -= dt;
        }
    };
    for (const std::size_t slow : {0, 1}) {
        std::array<u64, 2> cursor{};
        for (std::size_t hand = 0; hand < 2; ++hand) {
            Optical::SetSource(hand, Source::Native);
            Optical::Clear(hand, Source::Native);
        }
        int both{};
        int distance{};
        for (int ms = 0; ms < 3000; ms += 5) {
            bool down = true;
            for (std::size_t hand = 0; hand < 2; ++hand) {
                Optical::Request(hand, false);
                age(hand, 5ms);
                if (ms % (hand == slow ? 150 : 10) == 0) {
                    Optical::Publish(Source::Native, hand, static_cast<u16>(ms), 0, true);
                }
                const auto sample = Optical::Read(hand, cursor[hand], false).value();
                cursor[hand] = sample.sequence;
                down &= sample.on_surface;
                if (hand == slow) {
                    distance += sample.dx;
                }
            }
            both += down;
        }
        CAPTURE(slow);
        CHECK(both == 600);
        CHECK(distance == 2850);
        age(slow, 55ms);
        CHECK(Optical::Read(slow, cursor[slow], false)->on_surface);
        REQUIRE(Optical::Publish(Source::Native, slow, 3000, 0, false));
        const auto lift = Optical::Read(slow, cursor[slow], false).value();
        CHECK_FALSE(lift.on_surface);
        REQUIRE(Optical::Publish(Source::Native, slow, 4000, 0, true));
        const auto landing = Optical::Read(slow, lift.sequence, false).value();
        CHECK(landing.on_surface);
        CHECK(landing.dx == 0);
        age(slow, 250ms);
        CHECK_FALSE(Optical::Read(slow, landing.sequence, false)->on_surface);
        CHECK(Optical::Read(1 - slow, cursor[1 - slow], false)->on_surface);
        REQUIRE(Optical::Publish(Source::Native, slow, 5000, 0, true));
        CHECK(Optical::Read(slow, landing.sequence, false)->dx == 0);
        {
            std::scoped_lock lock{Optical::mutex};
            Optical::requested[slow] = {};
        }
        Optical::Request(slow, false);
        CHECK_FALSE(Optical::Read(slow, 0, false)->on_surface);
        Optical::SetSource(slow, Source::Direct);
        Optical::Request(slow);
        REQUIRE(Optical::Publish(Source::Direct, slow, 0, 0, true));
        age(slow, 100ms);
        CHECK_FALSE(Optical::Read(slow, 0, true));
    }
}

TEST_CASE("JoyCon2Ble: sparse motion reports still orient the physical rail",
          "[input_common][optical]") {
    auto transport = std::make_unique<MockJoyCon2Transport>();
    auto* mock = transport.get();
    auto driver = std::make_shared<JoyCon2Ble>("joycon2ble", std::move(transport));
    REQUIRE(driver->StartDiscovery());
    mock->cb.on_candidate({"left", JoyCon2Side::Left, -48});
    REQUIRE(driver->ConfirmCandidate("left"));
    Common::Input::RegisterInputFactory("joycon2ble", std::make_shared<InputFactory>(driver));
    SCOPE_EXIT {
        Common::Input::UnregisterInputFactory("joycon2ble");
    };
    Core::HID::EmulatedController p1{Core::HID::NpadIdType::Player1};
    SCOPE_EXIT {
        p1.UnloadInput();
    };
    const auto mappings = driver->GetMotionMappingForDevice(driver->DeviceParamForPair());
    p1.SetMotionParam(0, mappings.at(Settings::NativeMotion::MotionLeft));
    for (u32 i = 0; i <= 60; ++i) {
        mock->cb.on_input_report(
            "left", MakeBleReport(JoyCon2Side::Left, 0, 2048, 2048, 150000 * i, {-4096, 0, 0}, {}));
    }
    const auto id = JoyCon2Ble::IdentifierForSide(JoyCon2Side::Left);
    CHECK(driver->GetMotion(id, 0).delta_timestamp == 150000);
    const auto pose = p1.GetMotions()[0];
    CHECK(pose.accel[0] == Catch::Approx(1.0).margin(0.01));
    CHECK(pose.orientation[2][0] > 0.95f);
    mock->cb.on_input_report(
        "left", MakeBleReport(JoyCon2Side::Left, 0, 2048, 2048, 9500000, {0, 0, 4096}, {}));
    CHECK(driver->GetMotion(id, 0).delta_timestamp == 0);
    CHECK(p1.GetMotions()[0].orientation[2][0] == pose.orientation[2][0]);
    mock->cb.on_input_report("left", MakeBleReport(JoyCon2Side::Left, 0, 2048, 2048, 9700000,
                                                   {-4096, 0, 0}, {2048, 0, 0}));
    const auto turn = p1.GetMotions()[0];
    REQUIRE(turn.gyro[0] > 0.1f);
    CHECK(turn.rotation[0] - pose.rotation[0] == Catch::Approx(turn.gyro[0] * 0.2f));
}

TEST_CASE("JoyCon2Ble: independent buttons, right stick slot, motion, wrap and dropout",
          "[input_common]") {
    auto mock_ptr = std::make_unique<MockJoyCon2Transport>();
    auto* mock = mock_ptr.get();
    JoyCon2Ble driver{"joycon2ble", std::move(mock_ptr), std::chrono::milliseconds{5000},
                      std::chrono::milliseconds{8000}, std::chrono::milliseconds{500}};

    REQUIRE(driver.StartDiscovery());
    mock->cb.on_candidate({"left-1", JoyCon2Side::Left, -50});
    REQUIRE(driver.ConfirmCandidate("left-1"));
    mock->cb.on_candidate({"right-1", JoyCon2Side::Right, -50});
    REQUIRE(driver.ConfirmCandidate("right-1"));

    // Verify independent mappings: MotionLeft != MotionRight, LStick != RStick, SL/SR distinct.
    const auto pair = driver.DeviceParamForPair();
    const auto btns = driver.GetButtonMappingForDevice(pair);
    const auto sticks = driver.GetAnalogMappingForDevice(pair);
    const auto motions = driver.GetMotionMappingForDevice(pair);
    REQUIRE(btns.at(Settings::NativeButton::SLLeft).Get("pad", -1) == 0);
    REQUIRE(btns.at(Settings::NativeButton::SLRight).Get("pad", -1) == 1);
    REQUIRE(sticks.at(Settings::NativeAnalog::LStick).Get("pad", -1) == 0);
    REQUIRE(sticks.at(Settings::NativeAnalog::RStick).Get("pad", -1) == 1);
    REQUIRE(motions.at(Settings::NativeMotion::MotionLeft).Get("pad", -1) == 0);
    REQUIRE(motions.at(Settings::NativeMotion::MotionRight).Get("pad", -1) == 1);

    // Verify extra Switch 2 button UI names (GL, GR, C).
    Common::ParamPackage gl_param{{"button", std::to_string(JoyCon2Ble::GripLeftButtonId)}};
    Common::ParamPackage gr_param{{"button", std::to_string(JoyCon2Ble::GripRightButtonId)}};
    Common::ParamPackage c_param{{"button", std::to_string(JoyCon2Ble::ButtonCId)}};
    REQUIRE(driver.GetUIName(gl_param) == Common::Input::ButtonNames::ButtonGL);
    REQUIRE(driver.GetUIName(gr_param) == Common::Input::ButtonNames::ButtonGR);
    REQUIRE(driver.GetUIName(c_param) == Common::Input::ButtonNames::ButtonC);

    // Send flat non-zero IMU + L button + stick deflection on Left (across 32-bit timestamp wrap!).
    mock->cb.on_input_report(
        "left-1", MakeBleReport(JoyCon2Side::Left, Button::L | Button::GL, 0xC00, 0x800,
                                0xFFFFF000U, {0, 0, 4096}, {0, 0, 0}));
    auto snap = driver.GetSnapshot();
    REQUIRE(snap.left.button_check_passed);
    REQUIRE(snap.left.motion_status == JoyCon2MotionStatus::Live);
    REQUIRE(snap.left.stick_x == Catch::Approx(1.0f).margin(0.05f));
    // Right has received nothing yet: Left motion must NEVER mirror onto Right!
    REQUIRE(snap.right.motion_status == JoyCon2MotionStatus::Waiting);

    // Tilt Left physically (> 15 deg) with wrapped timestamp 0x00001000 (delta = 0x2000 = 8192 us).
    mock->cb.on_input_report(
        "left-1", MakeBleReport(JoyCon2Side::Left, Button::SL_L, 0x800, 0x800, 0x00001000U,
                                {2048, 0, 3547}, {400, 0, 0}));
    snap = driver.GetSnapshot();
    REQUIRE(snap.left.motion_status == JoyCon2MotionStatus::Verified);
    REQUIRE(snap.left.sl_check_passed);
    REQUIRE_FALSE(snap.left.sr_check_passed);
    REQUIRE(snap.right.motion_status == JoyCon2MotionStatus::Waiting);

    // Non-simultaneous SR press verifies SR independently while preserving SL.
    mock->cb.on_input_report(
        "left-1", MakeBleReport(JoyCon2Side::Left, Button::SR_L, 0x800, 0x800, 0x00003000U,
                                {2048, 0, 3547}, {0, 0, 0}));
    snap = driver.GetSnapshot();
    REQUIRE(snap.left.sl_check_passed);
    REQUIRE(snap.left.sr_check_passed);

    const auto left_motion = driver.GetMotion(JoyCon2Ble::IdentifierForSide(JoyCon2Side::Left), 0);
    REQUIRE(left_motion.delta_timestamp == 8192);

    // Send Right report with A + C + slot-2 stick X = +1.0, but ALL-ZERO IMU readings -> stays
    // non-live and falls back cleanly to ButtonsOnly without mirroring Left!
    for (int i = 0; i < 26; ++i) {
        mock->cb.on_input_report(
            "right-1", MakeBleReport(JoyCon2Side::Right, Button::A | Button::C, 0xC00, 0x800,
                                     static_cast<u32>(10000 + i * 8000), {0, 0, 0}, {0, 0, 0}));
    }
    snap = driver.GetSnapshot();
    REQUIRE(snap.right.stick_x == Catch::Approx(1.0f).margin(0.05f));
    REQUIRE(snap.right.motion_status == JoyCon2MotionStatus::ButtonsOnly);
    REQUIRE(driver.GetButton(JoyCon2Ble::IdentifierForSide(JoyCon2Side::Right),
                             static_cast<int>(Settings::NativeButton::A)));
    REQUIRE(driver.GetButton(JoyCon2Ble::IdentifierForSide(JoyCon2Side::Right),
                             JoyCon2Ble::ButtonCId));

    // RetryMotion re-runs SetFeatureMask (0x0C/0x02) -> EnableFeatures (0x0C/0x04) -> SetPlayerLed
    // (0x09) and resets motion to Waiting on that hand only without disturbing the other hand.
    const auto writes_before_retry = mock->writes.size();
    REQUIRE(driver.RetryMotion(JoyCon2Side::Right));
    REQUIRE(mock->writes.size() == writes_before_retry + 3);
    REQUIRE(mock->writes[writes_before_retry].first == "right-1");
    REQUIRE(mock->writes[writes_before_retry].second[0] == 0x0C);
    REQUIRE(mock->writes[writes_before_retry].second[3] == 0x02);
    REQUIRE(mock->writes[writes_before_retry + 1].second[0] == 0x0C);
    REQUIRE(mock->writes[writes_before_retry + 1].second[3] == 0x04);
    REQUIRE(mock->writes[writes_before_retry + 2].second[0] == 0x09);
    snap = driver.GetSnapshot();
    REQUIRE(snap.right.motion_status == JoyCon2MotionStatus::Waiting);
    REQUIRE(snap.left.motion_status == JoyCon2MotionStatus::Verified);

    // Disconnect Right -> Right neutralizes cleanly while Left stays live!
    mock->cb.on_disconnected("right-1", "Link lost");
    snap = driver.GetSnapshot();
    REQUIRE(snap.right.status == JoyCon2HandStatus::Error);
    REQUIRE(snap.left.status == JoyCon2HandStatus::Connected);
    REQUIRE_FALSE(driver.GetButton(JoyCon2Ble::IdentifierForSide(JoyCon2Side::Right),
                                   static_cast<int>(Settings::NativeButton::A)));
    REQUIRE(driver.GetAxis(JoyCon2Ble::IdentifierForSide(JoyCon2Side::Right), 0) == 0.0f);
    REQUIRE(driver.GetButton(JoyCon2Ble::IdentifierForSide(JoyCon2Side::Left),
                             static_cast<int>(Settings::NativeButton::SRLeft)));

    REQUIRE(driver.GetButton(JoyCon2Ble::IdentifierForSide(JoyCon2Side::Left),
                             static_cast<int>(Settings::NativeButton::SRLeft)));
}

TEST_CASE("JoyCon2Ble: rumble reaches only its own hand and stops", "[input_common]") {
    auto owned = std::make_unique<MockJoyCon2Transport>();
    auto* transport = owned.get();
    JoyCon2Ble driver{"joycon2ble", std::move(owned)};
    const auto left = JoyCon2Ble::IdentifierForSide(JoyCon2Side::Left);
    const auto right = JoyCon2Ble::IdentifierForSide(JoyCon2Side::Right);
    REQUIRE_FALSE(driver.IsVibrationEnabled(left));

    REQUIRE(driver.StartDiscovery());
    transport->cb.on_candidate({.handle = "l", .side = JoyCon2Side::Left});
    REQUIRE(driver.ConfirmCandidate("l"));
    transport->cb.on_candidate({.handle = "r", .side = JoyCon2Side::Right});
    REQUIRE(driver.ConfirmCandidate("r"));
    REQUIRE(driver.IsVibrationEnabled(left));
    REQUIRE(driver.IsVibrationEnabled(right));
    {
        std::scoped_lock lock{transport->writes_mutex};
        for (const std::string hand : {"l", "r"}) {
            const std::vector<u8> grip{0x08, 0x91, 0x01, 0x02, 0, 0x04, 0, 0, 0x01, 0, 0, 0};
            CHECK(std::ranges::count(transport->writes, std::pair{hand, grip}) == 1);
        }
    }

    Common::Input::VibrationStatus tone{.low_amplitude = 1.0f,
                                        .low_frequency = 160.0f,
                                        .high_amplitude = 0.0f,
                                        .high_frequency = 320.0f};
    REQUIRE(driver.SetVibration(left, tone) == Common::Input::DriverResult::Success);
    CHECK(driver.HoldsVibration(left, Common::Input::VibrationSide::Left));
    CHECK_FALSE(driver.HoldsVibration(right, Common::Input::VibrationSide::Right));
    const auto wait_for = [&](std::size_t count) {
        for (int i = 0; i < 200 && transport->RumbleFor("l").size() < count; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return transport->RumbleFor("l").size() >= count;
    };
    REQUIRE(wait_for(4));

    tone.low_amplitude = 0.0f;
    REQUIRE(driver.SetVibration(left, tone) == Common::Input::DriverResult::Success);
    std::this_thread::sleep_for(std::chrono::milliseconds{250});
    const auto packets = transport->RumbleFor("l");
    REQUIRE(packets.size() >= 7);
    const auto silent = [](const std::vector<u8>& packet) {
        return (packet[3] & 0xFC) == 0 && (packet[4] & 0x0F) == 0;
    };
    CHECK_FALSE(silent(packets.front()));
    CHECK(silent(packets.back()));
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    CHECK(transport->RumbleFor("l").size() == packets.size());
    CHECK(transport->RumbleFor("r").empty());
}

TEST_CASE("JoyCon2Ble: a dropped hand returns on SYNC without the wizard", "[input_common]") {
    auto owned = std::make_unique<MockJoyCon2Transport>();
    auto* transport = owned.get();
    JoyCon2Ble driver{"joycon2ble", std::move(owned)};
    REQUIRE(driver.StartDiscovery());
    transport->cb.on_candidate({.handle = "l", .side = JoyCon2Side::Left});
    REQUIRE(driver.ConfirmCandidate("l"));
    driver.StopDiscovery();
    REQUIRE_FALSE(transport->scanning);

    transport->cb.on_disconnected("l", {});
    REQUIRE(driver.GetSnapshot().left.status == JoyCon2HandStatus::Error);
    driver.Tick();
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    REQUIRE(transport->scanning);

    transport->cb.on_candidate({.handle = "stranger", .side = JoyCon2Side::Left});
    CHECK_FALSE(driver.GetSnapshot().pending_candidate);
    transport->cb.on_candidate({.handle = "l", .side = JoyCon2Side::Left, .remembered = true});
    CHECK(transport->connect_calls.size() == 1);
    transport->cb.on_candidate({.handle = "l", .side = JoyCon2Side::Left});
    CHECK(driver.GetSnapshot().left.status == JoyCon2HandStatus::Connected);
    driver.Tick();
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    CHECK_FALSE(transport->scanning);

    SECTION("but not after the player disconnects it") {
        driver.DisconnectHand(JoyCon2Side::Left);
        driver.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        CHECK_FALSE(transport->scanning);
    }
}

TEST_CASE("JoyCon2Ble: stale report watchdog and no-first-report deadline", "[input_common]") {
    auto mock_ptr = std::make_unique<MockJoyCon2Transport>();
    auto* mock = mock_ptr.get();
    JoyCon2Ble driver{"joycon2ble", std::move(mock_ptr), std::chrono::milliseconds{60},
                      std::chrono::milliseconds{8000}, std::chrono::milliseconds{500}};

    REQUIRE(driver.StartDiscovery());
    mock->cb.on_candidate({"left-silent", JoyCon2Side::Left, -50});
    REQUIRE(driver.ConfirmCandidate("left-silent"));
    mock->cb.on_candidate({"right-drop", JoyCon2Side::Right, -50});
    REQUIRE(driver.ConfirmCandidate("right-drop"));

    // Right receives one valid report with A pressed, then goes silent -> stale_timeout (60ms).
    // Left never receives any input report -> first_report_timeout (120ms).
    mock->cb.on_input_report(
        "right-drop",
        MakeBleReport(JoyCon2Side::Right, Button::A, 0x800, 0x800, 1000, {0, 0, 4096}, {0, 0, 0}));
    REQUIRE(driver.GetButton(JoyCon2Ble::IdentifierForSide(JoyCon2Side::Right),
                             static_cast<int>(Settings::NativeButton::A)));

    std::this_thread::sleep_for(std::chrono::milliseconds{170});
    driver.Tick();
    const auto snap = driver.GetSnapshot();
    REQUIRE(snap.right.status == JoyCon2HandStatus::Error);
    REQUIRE_FALSE(driver.GetButton(JoyCon2Ble::IdentifierForSide(JoyCon2Side::Right),
                                   static_cast<int>(Settings::NativeButton::A)));
    REQUIRE(snap.left.status == JoyCon2HandStatus::Error);
}

TEST_CASE("JoyCon2Ble: RetryMotion starts fresh fallback window and keeps hand connected",
          "[input_common]") {
    auto mock_ptr = std::make_unique<MockJoyCon2Transport>();
    auto* mock = mock_ptr.get();
    JoyCon2Ble driver{"joycon2ble", std::move(mock_ptr), std::chrono::milliseconds{5000},
                      std::chrono::milliseconds{8000}, std::chrono::milliseconds{120}};

    REQUIRE(driver.StartDiscovery());
    mock->cb.on_candidate({"left-imu", JoyCon2Side::Left, -50});
    REQUIRE(driver.ConfirmCandidate("left-imu"));
    mock->cb.on_input_report(
        "left-imu",
        MakeBleReport(JoyCon2Side::Left, Button::L, 0x800, 0x800, 1000, {0, 0, 0}, {0, 0, 0}));

    // Wait past initial imu_fallback_timeout so Left falls back to ButtonsOnly.
    std::this_thread::sleep_for(std::chrono::milliseconds{160});
    driver.Tick();
    REQUIRE(driver.GetSnapshot().left.motion_status == JoyCon2MotionStatus::ButtonsOnly);

    // RetryMotion must start a FRESH fallback window (not snap back to ButtonsOnly immediately).
    REQUIRE(driver.RetryMotion(JoyCon2Side::Left));
    driver.Tick();
    REQUIRE(driver.GetSnapshot().left.status == JoyCon2HandStatus::Connected);
    REQUIRE(driver.GetSnapshot().left.motion_status == JoyCon2MotionStatus::Waiting);

    // A zero-IMU report inside the fresh window stays Waiting, and after the fresh window
    // expires it cleanly falls back to ButtonsOnly again.
    mock->cb.on_input_report(
        "left-imu",
        MakeBleReport(JoyCon2Side::Left, Button::L, 0x800, 0x800, 9000, {0, 0, 0}, {0, 0, 0}));
    REQUIRE(driver.GetSnapshot().left.motion_status == JoyCon2MotionStatus::Waiting);

    std::this_thread::sleep_for(std::chrono::milliseconds{160});
    driver.Tick();
    REQUIRE(driver.GetSnapshot().left.motion_status == JoyCon2MotionStatus::ButtonsOnly);
}

TEST_CASE("WinRtConnectionLifecycle: competing setup, disconnect, and cancel orders",
          "[input_common]") {
    SECTION("Worker fail wins retirement before status disconnect during setup") {
        WinRtConnectionLifecycle life;
        REQUIRE(life.WorkerFail() == WinRtNotification::ConnectFailed);
        REQUIRE(life.Phase() == WinRtConnectionPhase::Retired);
        const auto status = life.StatusDisconnected();
        REQUIRE_FALSE(status.retired);
        REQUIRE(status.notification == WinRtNotification::None);
        REQUIRE_FALSE(life.ExplicitCancel());
    }

    SECTION("Status disconnect wins retirement before worker fail or connected transition") {
        WinRtConnectionLifecycle life;
        const auto status = life.StatusDisconnected();
        REQUIRE(status.retired);
        REQUIRE(status.notification == WinRtNotification::ConnectFailed);
        REQUIRE(life.Phase() == WinRtConnectionPhase::Retired);
        REQUIRE(life.WorkerFail() == WinRtNotification::None);
        REQUIRE_FALSE(life.BeginConnectedNotification());
        REQUIRE_FALSE(life.ExplicitCancel());
    }

    SECTION("Explicit cancel during setup stays silent across racing fail and status callbacks") {
        WinRtConnectionLifecycle life;
        REQUIRE(life.ExplicitCancel());
        REQUIRE(life.Phase() == WinRtConnectionPhase::Retired);
        REQUIRE(life.WorkerFail() == WinRtNotification::None);
        const auto status = life.StatusDisconnected();
        REQUIRE_FALSE(status.retired);
        REQUIRE(status.notification == WinRtNotification::None);
        REQUIRE_FALSE(life.BeginConnectedNotification());
    }

    SECTION("Status disconnect during on_connected defers Disconnected until callback returns") {
        WinRtConnectionLifecycle life;
        REQUIRE(life.BeginConnectedNotification());
        REQUIRE(life.Phase() == WinRtConnectionPhase::NotifyingConnected);
        const auto status = life.StatusDisconnected();
        REQUIRE(status.retired);
        REQUIRE(status.notification == WinRtNotification::None);
        REQUIRE(life.FinishConnectedNotification(/*suppress_deferred=*/false) ==
                WinRtNotification::Disconnected);
        REQUIRE(life.FinishConnectedNotification(/*suppress_deferred=*/false) ==
                WinRtNotification::None);
    }

    SECTION("Deferred disconnect is suppressed when destroying or handle replaced") {
        WinRtConnectionLifecycle life;
        REQUIRE(life.BeginConnectedNotification());
        const auto status = life.StatusDisconnected();
        REQUIRE(status.retired);
        REQUIRE(status.notification == WinRtNotification::None);
        REQUIRE(life.FinishConnectedNotification(/*suppress_deferred=*/true) ==
                WinRtNotification::None);
    }

    SECTION("Explicit cancel during on_connected stays silent") {
        WinRtConnectionLifecycle life;
        REQUIRE(life.BeginConnectedNotification());
        REQUIRE(life.ExplicitCancel());
        const auto status = life.StatusDisconnected();
        REQUIRE_FALSE(status.retired);
        REQUIRE(status.notification == WinRtNotification::None);
        REQUIRE(life.FinishConnectedNotification(/*suppress_deferred=*/false) ==
                WinRtNotification::None);
    }

    SECTION("Normal connect then remote disconnect emits Disconnected once") {
        WinRtConnectionLifecycle life;
        REQUIRE(life.BeginConnectedNotification());
        REQUIRE(life.FinishConnectedNotification(/*suppress_deferred=*/false) ==
                WinRtNotification::None);
        REQUIRE(life.Phase() == WinRtConnectionPhase::Connected);

        const auto first = life.StatusDisconnected();
        REQUIRE(first.retired);
        REQUIRE(first.notification == WinRtNotification::Disconnected);

        const auto second = life.StatusDisconnected();
        REQUIRE_FALSE(second.retired);
        REQUIRE(second.notification == WinRtNotification::None);
        REQUIRE_FALSE(life.ExplicitCancel());
    }
}
