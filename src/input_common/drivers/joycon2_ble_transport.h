// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <span>
#include <string>

#include "common/common_types.h"
#include "input_common/helpers/switch2_protocol.h"

namespace InputCommon {

enum class BluetoothAvailability {
    Unknown,
    Ready,
    PoweredOff,
    PermissionDenied,
    Unavailable,
};

struct JoyCon2BleCandidate {
    /// Opaque platform handle; never contains or exposes raw Bluetooth MAC addresses to UI/logs.
    std::string handle;
    Switch2::JoyCon2Side side{Switch2::JoyCon2Side::Left};
    s16 rssi{};
    /// The system remembers this controller, but it is not known to be advertising now.
    bool remembered{};
};

struct JoyCon2BleTransportCallbacks {
    std::function<void(BluetoothAvailability, std::string)> on_availability;
    std::function<void(const JoyCon2BleCandidate&)> on_candidate;
    std::function<void(const std::string& handle, Switch2::JoyCon2Side side)> on_connected;
    std::function<void(const std::string& handle, std::span<const u8> data)> on_input_report;
    std::function<void(const std::string& handle, std::span<const u8> data)> on_command_response;
    std::function<void(const std::string& handle, std::string reason)> on_disconnected;
    std::function<void(const std::string& handle, std::string reason)> on_connect_failed;
};

/// Abstract OS Bluetooth Low Energy central transport for direct session Joy-Con 2 pairing.
/// Platform implementations live in joycon2_ble_winrt.cpp (Windows WinRT),
/// joycon2_ble_bluez.cpp (Linux BlueZ discovery and ATT sockets), and joycon2_ble_macos.mm (macOS CoreBluetooth).
class JoyCon2BleTransport {
public:
    virtual ~JoyCon2BleTransport() = default;

    virtual void SetCallbacks(JoyCon2BleTransportCallbacks callbacks) = 0;

    /// Synchronously probes adapter/permission status without leaving scanning enabled.
    virtual BluetoothAvailability CheckAvailability() = 0;

    virtual bool StartScan() = 0;
    virtual void StopScan() = 0;

    virtual bool Connect(const std::string& handle, Switch2::JoyCon2Side side) = 0;
    virtual void Disconnect(const std::string& handle) = 0;

    virtual bool WriteCommand(const std::string& handle, std::span<const u8> data) = 0;

    /// Queues a vibration packet without waiting. A packet the link has no room for is dropped, so
    /// rumble never delays commands or plays late.
    virtual void WriteRumble(const std::string& handle, std::span<const u8> data) = 0;

    /// Opens the OS Bluetooth settings page for radio/permission recovery when explicitly requested.
    virtual bool OpenOsBluetoothSettings() = 0;

    virtual std::string PlatformName() const = 0;
};

std::unique_ptr<JoyCon2BleTransport> CreateNativeJoyCon2BleTransport();

} // namespace InputCommon
