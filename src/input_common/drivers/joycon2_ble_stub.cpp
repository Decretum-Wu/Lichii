// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "input_common/drivers/joycon2_ble_transport.h"

namespace InputCommon {

namespace {

class StubJoyCon2BleTransport final : public JoyCon2BleTransport {
public:
    void SetCallbacks(JoyCon2BleTransportCallbacks callbacks_) override {
        callbacks = std::move(callbacks_);
    }

    BluetoothAvailability CheckAvailability() override {
        if (callbacks.on_availability) {
            callbacks.on_availability(
                BluetoothAvailability::Unavailable,
                "Direct Bluetooth LE pairing is not available in this build.");
        }
        return BluetoothAvailability::Unavailable;
    }

    bool StartScan() override {
        return false;
    }

    void StopScan() override {}

    bool Connect(const std::string&, Switch2::JoyCon2Side) override {
        return false;
    }

    void Disconnect(const std::string&) override {}

    bool WriteCommand(const std::string&, std::span<const u8>) override {
        return false;
    }

    void WriteRumble(const std::string&, std::span<const u8>) override {}

    bool OpenOsBluetoothSettings() override {
        return false;
    }

    std::string PlatformName() const override {
        return "Unsupported";
    }

private:
    JoyCon2BleTransportCallbacks callbacks;
};

} // namespace

std::unique_ptr<JoyCon2BleTransport> CreateNativeJoyCon2BleTransport() {
    return std::make_unique<StubJoyCon2BleTransport>();
}

} // namespace InputCommon
