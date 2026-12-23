// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Switch 2 controller protocol. Report layout, calibration and rumble encoding follow SDL's
// HIDAPI Switch 2 driver (src/joystick/hidapi/SDL_hidapi_switch2.c, zlib licence, Valve).

#pragma once

#include <array>
#include <optional>
#include <span>
#include <vector>

#include "common/common_types.h"

namespace InputCommon::Switch2 {

constexpr u16 NintendoCompanyId = 0x0553;
constexpr u16 NintendoVendorId = 0x057E;
constexpr u16 JoyCon2RightProductId = 0x2066;
constexpr u16 JoyCon2LeftProductId = 0x2067;
constexpr u16 ProControllerProductId = 0x2069;

constexpr std::size_t InputReportSize = 63;
constexpr std::size_t MaxBleInputReportSize = 80;
constexpr u8 UsbInputReportId = 0x05;

constexpr u8 FlashBlockSize = 0x40;
constexpr u32 GyroBiasAddress = 0x13040;
constexpr u32 FactoryLeftStickAddress = 0x13080;
constexpr u32 FactoryRightStickAddress = 0x130C0;
constexpr u32 UserLeftStickAddress = 0x1FC040;
constexpr u32 UserRightStickAddress = 0x1FC080;

constexpr u8 FeatureImu = 0x04;
constexpr u8 FeatureMouse = 0x10;
constexpr u8 FeatureBleDefault = 0x2F;
// Buttons, sticks, IMU, battery current and magnetometer (avoids mouse sensor bit 0x10 and
// all-bits phantom ZL/ZR on Joy-Con 2, per nxnative switch2_proto.h, MIT).
constexpr u8 FeatureJoyCon2Ble = 0x01 | 0x02 | 0x04 | 0x20 | 0x80;

constexpr const char* InputReportUuidStr = "ab7de9be-89fe-49ad-828f-118f09df7fd2";
constexpr const char* CommandUuidStr = "649d4ac9-8eb7-4e6c-af44-1ea54fe5f005";
constexpr const char* CommandResponseUuidStr = "c765a961-d9d8-4d36-a20a-5315b111836a";
// Descriptor of the input characteristic that the console writes before subscribing to reports.
constexpr const char* ReportRateUuidStr = "679d5510-5a24-4dee-9557-95df80486ecb";
constexpr std::array<u8, 2> ReportRateValue{0x85, 0x00};
constexpr const char* VibrationProUuidStr = "cc483f51-9258-427d-a939-630c31f72b05";
constexpr const char* VibrationJoyConLUuidStr = "289326cb-a471-485d-a8f4-240c14f18241";
constexpr const char* VibrationJoyConRUuidStr = "fa19b0fb-cd1f-46a7-84a1-bbb09e00c149";

enum class JoyCon2Side : u8 {
    Left = 0,
    Right = 1,
};

struct BleAdvertisement {
    u16 vendor_id{};
    u16 product_id{};
    bool is_pairing_offer{};
};

constexpr f32 GyroCoefficientUs = 34.8f;
constexpr f32 GyroCoefficientOther = 40.0f;

enum class Transport : u8 {
    Usb = 0x00,
    Ble = 0x01,
};

// Bits of the little endian button word at payload offset 4.
enum Button : u32 {
    Y = 1U << 0,
    X = 1U << 1,
    B = 1U << 2,
    A = 1U << 3,
    SR_R = 1U << 4,
    SL_R = 1U << 5,
    R = 1U << 6,
    ZR = 1U << 7,
    Minus = 1U << 8,
    Plus = 1U << 9,
    RightStick = 1U << 10,
    LeftStick = 1U << 11,
    Home = 1U << 12,
    Capture = 1U << 13,
    C = 1U << 14,
    Down = 1U << 16,
    Up = 1U << 17,
    Right = 1U << 18,
    Left = 1U << 19,
    SR_L = 1U << 20,
    SL_L = 1U << 21,
    L = 1U << 22,
    ZL = 1U << 23,
    GR = 1U << 24,
    GL = 1U << 25,
};

struct RawStick {
    u16 x{};
    u16 y{};
};

struct OpticalReport {
    u16 x{};
    u16 y{};
    u16 quality{};
    u16 distance{};
    bool on_surface{};
};

struct InputReport {
    u32 counter{};
    u32 buttons{};
    RawStick left_stick{};
    RawStick right_stick{};
    OpticalReport optical{};
    u16 battery_mv{};
    u32 imu_timestamp{};
    std::array<s16, 3> accel{};
    std::array<s16, 3> gyro{};
};

struct AxisCalibration {
    u16 neutral{};
    u16 max{};
    u16 min{};
};

struct StickCalibration {
    AxisCalibration x{};
    AxisCalibration y{};
};

// SDL sensor axes: accelerometer in m/s^2, gyroscope in rad/s.
struct MotionSample {
    std::array<f32, 3> accel{};
    std::array<f32, 3> gyro{};
};

// Native InputEngine body frame: accelerometer in g (face up at rest = {0, 0, -1}),
// gyroscope in turns/s right-handed about X/Y/Z.
struct BodyMotion {
    std::array<f32, 3> accel_g{};
    std::array<f32, 3> gyro_turns_per_sec{};
};

struct ImuTimebase {
    u64 tenth_ns_per_tick{10000};
    f32 gyro_coefficient{GyroCoefficientUs};
};

struct CommandResponse {
    u8 command{};
    u8 subcommand{};
    std::span<const u8> data;
};

// Parses Nintendo BLE manufacturer data (company ID 0x0553 + payload >= 16 bytes).
// is_pairing_offer is true only when bytes 10..15 (target host address) are all zero.
std::optional<BleAdvertisement> ParseBleAdvertisement(u16 company_id,
                                                      std::span<const u8> manufacturer_payload);

// Same as ParseBleAdvertisement for buffers prefixed with the 2-byte little-endian company ID
// (as CoreBluetooth CBAdvertisementDataManufacturerDataKey delivers).
std::optional<BleAdvertisement> ParseBleManufacturerData(std::span<const u8> company_prefixed_data);

std::optional<JoyCon2Side> JoyCon2SideFromProductId(u16 product_id);

// Input report 0x05: a BLE notification is the bare payload, a USB report has the report ID first.
// Rejects short packets (< 63 bytes) and unrelated longer BLE packets (> MaxBleInputReportSize).
std::optional<InputReport> ParseInputReport(std::span<const u8> report, Transport transport);

RawStick JoyCon2StickForSide(const InputReport& report, JoyCon2Side side);
bool HasNonZeroImuReading(const InputReport& report);
bool IsGyroBiasUsableForProduct(u16 product_id, const std::array<f32, 3>& bias);

StickCalibration ParseStickCalibration(std::span<const u8> data);
StickCalibration ParseFactoryStickCalibration(std::span<const u8> block);
std::optional<StickCalibration> ParseUserStickCalibration(std::span<const u8> block);
std::array<f32, 3> ParseGyroBias(std::span<const u8> block);

// Maps a 12-bit stick value to SDL's axis range as SDL's driver does; Y axes are inverted.
s16 MapStickAxis(u16 raw, const AxisCalibration& calibration, bool invert);

// Maps a 12-bit stick value to [-1.0f, 1.0f] for native InputEngine axes (positive right / up).
f32 MapStickAxisFloat(u16 raw, const AxisCalibration& calibration);

MotionSample ConvertMotion(const InputReport& report, const std::array<f32, 3>& gyro_bias,
                           f32 gyro_coefficient);

BodyMotion ConvertMotionToBodyFrame(const InputReport& report, const std::array<f32, 3>& gyro_bias,
                                    f32 gyro_coefficient);

// Some pads count the IMU timestamp in units other than microseconds, and SDL then uses another
// gyro scale. Decided from the ticks counted over a measured host interval.
std::optional<ImuTimebase> EstimateImuTimebase(u64 imu_ticks, u64 host_ns);

std::vector<u8> BuildCommand(u8 command, u8 subcommand, std::span<const u8> data,
                             Transport transport);
std::vector<u8> BuildFlashReadCommand(u32 address, u8 size, Transport transport);
std::vector<u8> BuildSetFeatureMaskCommand(u8 features, Transport transport);
std::vector<u8> BuildEnableFeaturesCommand(u8 features, Transport transport);
std::vector<u8> BuildDisableFeaturesCommand(u8 features, Transport transport);
std::vector<u8> BuildPlayerLedCommand(int player_index, Transport transport);
// Turns on GL and GR of a Joy-Con 2 charging grip until the controller disconnects.
std::vector<u8> BuildEnableGripButtonsCommand(Transport transport);

// A response starts with its header, or with 14 zero bytes before it on the second BLE response
// characteristic.
std::optional<CommandResponse> ParseCommandResponse(std::span<const u8> response);
std::optional<std::span<const u8>> ParseFlashReadResponse(std::span<const u8> response, u32 address,
                                                          u8 size);

std::array<u8, 5> EncodeHDRumble(u16 high_freq, u16 high_amp, u16 low_freq, u16 low_amp);

// Write for the Pro Controller's BLE vibration characteristic: a zero byte, then the left and
// right 16 byte motor blocks of USB output report 0x02. Amplitudes are SDL's 16-bit rumble values.
std::array<u8, 33> BuildBleRumblePacket(u8 sequence, u16 low_amp, u16 high_amp);

} // namespace InputCommon::Switch2
