// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Direct Joy-Con 2 Bluetooth LE transport for Windows 10/11 via C++/WinRT.
// Uses the same Switch 2 GATT UUIDs and WinRT shutdown patterns as switch2_ble.cpp,
// keeping Joy-Con 2 discovery user-initiated and independent per hand.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>

#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Radios.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>

#include <fmt/format.h>

#include "common/logging.h"
#include "input_common/drivers/joycon2_ble_transport.h"
#include "input_common/drivers/joycon2_ble_winrt_lifecycle.h"

namespace InputCommon {

namespace {

using namespace winrt::Windows::Devices::Bluetooth;
using namespace winrt::Windows::Devices::Bluetooth::Advertisement;
using namespace winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
using namespace winrt::Windows::Devices::Radios;
using winrt::Windows::Foundation::AsyncStatus;
using winrt::Windows::Foundation::IAsyncOperation;
using winrt::Windows::Foundation::IInspectable;
using winrt::Windows::Foundation::Metadata::ApiInformation;
using winrt::Windows::Storage::Streams::DataWriter;
using winrt::Windows::Storage::Streams::IBuffer;

constexpr winrt::guid InputReportUuid{
    0xab7de9be, 0x89fe, 0x49ad, {0x82, 0x8f, 0x11, 0x8f, 0x09, 0xdf, 0x7f, 0xd2}};
constexpr winrt::guid CommandUuid{
    0x649d4ac9, 0x8eb7, 0x4e6c, {0xaf, 0x44, 0x1e, 0xa5, 0x4f, 0xe5, 0xf0, 0x05}};
constexpr winrt::guid CommandResponseUuid{
    0xc765a961, 0xd9d8, 0x4d36, {0xa2, 0x0a, 0x53, 0x15, 0xb1, 0x11, 0x83, 0x6a}};
constexpr winrt::guid RumbleLeftUuid{
    0x289326cb, 0xa471, 0x485d, {0xa8, 0xf4, 0x24, 0x0c, 0x14, 0xf1, 0x82, 0x41}};
constexpr winrt::guid RumbleRightUuid{
    0xfa19b0fb, 0xcd1f, 0x46a7, {0x84, 0xa1, 0xbb, 0xb0, 0x9e, 0x00, 0xc1, 0x49}};
constexpr winrt::guid ReportRateUuid{
    0x679d5510, 0x5a24, 0x4dee, {0x95, 0x57, 0x95, 0xdf, 0x80, 0x48, 0x6e, 0xcb}};

constexpr winrt::hresult AccessDeniedHr{static_cast<int32_t>(0x80070005)};

std::span<const u8> BufferView(const IBuffer& buffer) {
    return {buffer.data(), buffer.Length()};
}

IBuffer MakeBuffer(std::span<const u8> data) {
    DataWriter writer;
    writer.WriteBytes(winrt::array_view<const u8>(data.data(), data.data() + data.size()));
    return writer.DetachBuffer();
}

const char* SetReportRate(const GattCharacteristic& input) {
    try {
        const auto found =
            input.GetDescriptorsForUuidAsync(ReportRateUuid, BluetoothCacheMode::Uncached).get();
        if (found.Status() != GattCommunicationStatus::Success || found.Descriptors().Size() == 0) {
            return "missing";
        }
        return found.Descriptors()
                           .GetAt(0)
                           .WriteValueAsync(MakeBuffer(Switch2::ReportRateValue))
                           .get() == GattCommunicationStatus::Success
                   ? "set"
                   : "refused";
    } catch (const winrt::hresult_error&) {
        return "refused";
    }
}

GattCommunicationStatus WriteCharacteristic(const GattCharacteristic& characteristic,
                                            std::span<const u8> data) {
    const bool without_response =
        (static_cast<u32>(characteristic.CharacteristicProperties()) &
         static_cast<u32>(GattCharacteristicProperties::WriteWithoutResponse)) != 0;
    return characteristic
        .WriteValueAsync(MakeBuffer(data), without_response ? GattWriteOption::WriteWithoutResponse
                                                            : GattWriteOption::WriteWithResponse)
        .get();
}

struct WinRtConnection {
    std::string handle;
    u64 address{};
    Switch2::JoyCon2Side side{Switch2::JoyCon2Side::Left};

    std::mutex mutex;
    std::condition_variable cv;
    bool stopping{false};
    WinRtConnectionLifecycle lifecycle; // Guarded by transport->mutex

    BluetoothLEDevice device{nullptr};
    GattSession session{nullptr};
    GattCharacteristic input{nullptr};
    GattCharacteristic command{nullptr};
    GattCharacteristic command_response{nullptr};
    GattCharacteristic rumble{nullptr};
    IAsyncOperation<GattCommunicationStatus> rumble_write{nullptr}; // Guarded by mutex
    BluetoothLEPreferredConnectionParametersRequest connection_request{nullptr};
    BluetoothLEDevice::ConnectionStatusChanged_revoker status_revoker;
    GattCharacteristic::ValueChanged_revoker input_revoker;
    GattCharacteristic::ValueChanged_revoker response_revoker;
    std::thread connect_thread;

    void RequestStop() {
        {
            std::scoped_lock lock{mutex};
            stopping = true;
        }
        cv.notify_all();
    }

    bool IsStopping() {
        std::scoped_lock lock{mutex};
        return stopping;
    }

    bool WaitRetry() {
        std::unique_lock lock{mutex};
        return cv.wait_for(lock, std::chrono::milliseconds{800}, [&] { return stopping; });
    }

    void CloseHandles() {
        try {
            input_revoker.revoke();
            response_revoker.revoke();
            status_revoker.revoke();
            if (connection_request) {
                connection_request.Close();
                connection_request = nullptr;
            }
            if (session) {
                session.Close();
                session = nullptr;
            }
            if (device) {
                device.Close();
                device = nullptr;
            }
            input = nullptr;
            command = nullptr;
            command_response = nullptr;
            std::scoped_lock lock{mutex};
            rumble = nullptr;
            rumble_write = nullptr;
        } catch (const winrt::hresult_error&) {
        }
    }
};

class WinRtJoyCon2BleTransport final : public JoyCon2BleTransport {
public:
    WinRtJoyCon2BleTransport() {
        reaper_thread = std::thread([this] { ReaperLoop(); });
    }

    ~WinRtJoyCon2BleTransport() override {
        StopScan();
        {
            std::scoped_lock lock{mutex};
            destroying = true;
            for (auto& [key, conn] : connections) {
                conn->lifecycle.ExplicitCancel();
                conn->RequestStop();
                retired_connections.push_back(std::move(conn));
            }
            connections.clear();
        }
        reaper_cv.notify_all();
        if (reaper_thread.joinable()) {
            reaper_thread.join();
        }
    }

    void SetCallbacks(JoyCon2BleTransportCallbacks callbacks_) override {
        std::scoped_lock lock{cb_mutex};
        callbacks = std::move(callbacks_);
    }

    BluetoothAvailability CheckAvailability() override {
        // Run WinRT async calls on an MTA thread so calling from Qt's STA UI thread never throws.
        std::promise<std::pair<BluetoothAvailability, std::string>> promise;
        auto future = promise.get_future();
        std::thread([p = std::move(promise)]() mutable {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            auto result = ProbeAvailabilityMta();
            winrt::uninit_apartment();
            p.set_value(std::move(result));
        }).detach();
        const auto [avail, detail] = future.get();
        EmitAvailability(avail, detail);
        return avail;
    }

    bool StartScan() override {
        StopScan();
        std::promise<std::pair<bool, std::pair<BluetoothAvailability, std::string>>> promise;
        auto future = promise.get_future();
        std::thread([this, p = std::move(promise)]() mutable {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            const auto [avail, detail] = ProbeAvailabilityMta();
            if (avail != BluetoothAvailability::Ready) {
                winrt::uninit_apartment();
                p.set_value({false, {avail, detail}});
                return;
            }
            try {
                BluetoothLEAdvertisementWatcher new_watcher;
                new_watcher.ScanningMode(BluetoothLEScanningMode::Active);
                auto revoker = new_watcher.Received(
                    winrt::auto_revoke,
                    [this](const BluetoothLEAdvertisementWatcher&,
                           const BluetoothLEAdvertisementReceivedEventArgs& args) {
                        OnAdvertisement(args);
                    });
                new_watcher.Start();
                {
                    std::scoped_lock lock{mutex};
                    if (destroying) {
                        revoker.revoke();
                        new_watcher.Stop();
                        winrt::uninit_apartment();
                        p.set_value({false, {BluetoothAvailability::Unavailable, {}}});
                        return;
                    }
                    watcher = std::move(new_watcher);
                    watcher_revoker = std::move(revoker);
                    scanning.store(true);
                }
                winrt::uninit_apartment();
                p.set_value({true, {BluetoothAvailability::Ready, {}}});
            } catch (const winrt::hresult_error& err) {
                const auto mapped = err.code() == AccessDeniedHr
                                        ? BluetoothAvailability::PermissionDenied
                                        : BluetoothAvailability::Unavailable;
                const std::string msg = winrt::to_string(err.message());
                winrt::uninit_apartment();
                p.set_value({false, {mapped, msg}});
            }
        }).detach();
        const auto [ok, status] = future.get();
        EmitAvailability(status.first, status.second);
        return ok;
    }

    void StopScan() override {
        scanning.store(false);
        BluetoothLEAdvertisementWatcher to_stop{nullptr};
        BluetoothLEAdvertisementWatcher::Received_revoker revoker;
        {
            std::scoped_lock lock{mutex};
            revoker = std::move(watcher_revoker);
            to_stop = std::move(watcher);
            watcher = nullptr;
        }
        try {
            revoker.revoke();
            if (to_stop) {
                to_stop.Stop();
            }
        } catch (const winrt::hresult_error&) {
        }
    }

    bool Connect(const std::string& handle, Switch2::JoyCon2Side side) override {
        std::scoped_lock lock{mutex};
        if (destroying) {
            return false;
        }
        const auto it = handle_to_address.find(handle);
        if (it == handle_to_address.end()) {
            return false;
        }
        if (connections.contains(handle)) {
            return false;
        }
        auto conn = std::make_shared<WinRtConnection>();
        conn->handle = handle;
        conn->address = it->second;
        conn->side = side;
        // Construct connect_thread while holding mutex so no observer can ever remove and join
        // conn before connect_thread is initialized.
        conn->connect_thread = std::thread([this, conn]() { RunConnect(conn); });
        connections.emplace(handle, std::move(conn));
        return true;
    }

    void Disconnect(const std::string& handle) override {
        bool retired = false;
        {
            std::scoped_lock lock{mutex};
            const auto it = connections.find(handle);
            if (it != connections.end()) {
                it->second->lifecycle.ExplicitCancel();
                it->second->RequestStop();
                retired_connections.push_back(std::move(it->second));
                connections.erase(it);
                retired = true;
            }
        }
        if (retired) {
            reaper_cv.notify_all();
        }
    }

    bool WriteCommand(const std::string& handle, std::span<const u8> data) override {
        std::shared_ptr<WinRtConnection> conn;
        GattCharacteristic cmd{nullptr};
        {
            std::scoped_lock lock{mutex};
            const auto it = connections.find(handle);
            if (it == connections.end()) {
                return false;
            }
            conn = it->second;
        }
        {
            std::scoped_lock lock{conn->mutex};
            if (conn->stopping || !conn->command) {
                return false;
            }
            cmd = conn->command;
        }
        try {
            return WriteCharacteristic(cmd, data) == GattCommunicationStatus::Success;
        } catch (const winrt::hresult_error&) {
            return false;
        }
    }

    void WriteRumble(const std::string& handle, std::span<const u8> data) override {
        std::shared_ptr<WinRtConnection> conn;
        {
            std::scoped_lock lock{mutex};
            const auto it = connections.find(handle);
            if (it == connections.end()) {
                return;
            }
            conn = it->second;
        }
        std::scoped_lock lock{conn->mutex};
        if (conn->stopping || !conn->rumble) {
            return;
        }
        try {
            if (conn->rumble_write && conn->rumble_write.Status() == AsyncStatus::Started) {
                return;
            }
            conn->rumble_write = conn->rumble.WriteValueAsync(
                MakeBuffer(data), GattWriteOption::WriteWithoutResponse);
        } catch (const winrt::hresult_error&) {
        }
    }

    bool OpenOsBluetoothSettings() override {
        const auto res = reinterpret_cast<INT_PTR>(
            ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL));
        return res > 32;
    }

    std::string PlatformName() const override {
        return "Windows";
    }

private:
    static std::pair<BluetoothAvailability, std::string> ProbeAvailabilityMta() {
        try {
            const auto adapter = BluetoothAdapter::GetDefaultAsync().get();
            if (!adapter || !adapter.IsLowEnergySupported() || !adapter.IsCentralRoleSupported()) {
                return {BluetoothAvailability::Unavailable,
                        "No Bluetooth Low Energy adapter was found on this PC."};
            }
            const auto radio = adapter.GetRadioAsync().get();
            if (radio) {
                const auto state = radio.State();
                if (state == RadioState::Off || state == RadioState::Disabled) {
                    return {BluetoothAvailability::PoweredOff,
                            "Bluetooth is turned off in Windows settings."};
                }
            }
            return {BluetoothAvailability::Ready, {}};
        } catch (const winrt::hresult_error& err) {
            if (err.code() == AccessDeniedHr) {
                return {BluetoothAvailability::PermissionDenied,
                        "Windows denied Bluetooth access to Lichii."};
            }
            return {BluetoothAvailability::Unavailable, winrt::to_string(err.message())};
        }
    }

    void ReaperLoop() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        for (;;) {
            std::vector<std::shared_ptr<WinRtConnection>> batch;
            {
                std::unique_lock lock{mutex};
                reaper_cv.wait(lock, [this] { return destroying || !retired_connections.empty(); });
                if (retired_connections.empty() && destroying) {
                    break;
                }
                batch.swap(retired_connections);
            }
            for (const auto& c : batch) {
                c->RequestStop();
                if (c->connect_thread.joinable()) {
                    c->connect_thread.join();
                }
                c->CloseHandles();
            }
        }
        winrt::uninit_apartment();
    }

    std::string TokenForAddress(u64 address) {
        std::scoped_lock lock{mutex};
        const auto it = address_to_handle.find(address);
        if (it != address_to_handle.end()) {
            return it->second;
        }
        const std::string token = fmt::format("winrt-{}", ++next_token);
        address_to_handle.emplace(address, token);
        handle_to_address.emplace(token, address);
        return token;
    }

    void OnAdvertisement(const BluetoothLEAdvertisementReceivedEventArgs& args) {
        if (!scanning.load()) {
            return;
        }
        try {
            for (const auto& manufacturer : args.Advertisement().ManufacturerData()) {
                const auto parsed = Switch2::ParseBleAdvertisement(
                    manufacturer.CompanyId(), BufferView(manufacturer.Data()));
                if (!parsed || !parsed->is_pairing_offer) {
                    continue;
                }
                const auto side = Switch2::JoyCon2SideFromProductId(parsed->product_id);
                if (!side) {
                    continue;
                }
                JoyCon2BleCandidate candidate{
                    .handle = TokenForAddress(args.BluetoothAddress()),
                    .side = *side,
                    .rssi = args.RawSignalStrengthInDBm(),
                };
                JoyCon2BleTransportCallbacks cb;
                {
                    std::scoped_lock lock{cb_mutex};
                    cb = callbacks;
                }
                if (cb.on_candidate) {
                    cb.on_candidate(candidate);
                }
            }
        } catch (const winrt::hresult_error&) {
        }
    }

    static bool EnableNotify(WinRtConnection& conn, const GattCharacteristic& characteristic) {
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (attempt > 0 ? conn.WaitRetry() : conn.IsStopping()) {
                return false;
            }
            if (characteristic
                    .WriteClientCharacteristicConfigurationDescriptorAsync(
                        GattClientCharacteristicConfigurationDescriptorValue::Notify)
                    .get() == GattCommunicationStatus::Success) {
                return true;
            }
        }
        return false;
    }

    static bool FindCharacteristics(WinRtConnection& conn) {
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (attempt > 0 ? conn.WaitRetry() : conn.IsStopping()) {
                return false;
            }
            const auto services =
                conn.device.GetGattServicesAsync(BluetoothCacheMode::Uncached).get();
            if (services.Status() != GattCommunicationStatus::Success) {
                continue;
            }
            for (const auto& service : services.Services()) {
                if (conn.IsStopping()) {
                    return false;
                }
                const auto chars =
                    service.GetCharacteristicsAsync(BluetoothCacheMode::Uncached).get();
                if (chars.Status() != GattCommunicationStatus::Success) {
                    continue;
                }
                for (const auto& ch : chars.Characteristics()) {
                    const auto uuid = ch.Uuid();
                    if (uuid == InputReportUuid) {
                        conn.input = ch;
                    } else if (uuid == CommandUuid) {
                        conn.command = ch;
                    } else if (uuid == CommandResponseUuid) {
                        conn.command_response = ch;
                    } else if (uuid == RumbleLeftUuid || uuid == RumbleRightUuid) {
                        std::scoped_lock lock{conn.mutex};
                        conn.rumble = ch;
                    }
                }
            }
            if (conn.input && conn.command && conn.command_response) {
                return true;
            }
        }
        return false;
    }

    void RunConnect(const std::shared_ptr<WinRtConnection>& conn) {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        const std::weak_ptr<WinRtConnection> weak = conn;

        const auto fail = [&](std::string reason) {
            WinRtNotification notification = WinRtNotification::None;
            bool owned_by_worker = false;
            {
                std::scoped_lock lock{mutex};
                const auto it = connections.find(conn->handle);
                if (it != connections.end() && it->second == conn) {
                    notification = conn->lifecycle.WorkerFail();
                    if (notification != WinRtNotification::None) {
                        owned_by_worker = true;
                        conn->RequestStop();
                        retired_connections.push_back(std::move(it->second));
                        connections.erase(it);
                    }
                }
            }
            // reaper_thread is the sole owner that joins connect_thread and closes WinRT handles.
            if (owned_by_worker) {
                reaper_cv.notify_all();
            }
            winrt::uninit_apartment();
            if (notification == WinRtNotification::ConnectFailed) {
                JoyCon2BleTransportCallbacks cb;
                {
                    std::scoped_lock lock{cb_mutex};
                    cb = callbacks;
                }
                if (cb.on_connect_failed) {
                    cb.on_connect_failed(
                        conn->handle,
                        reason.empty() ? "Bluetooth connection lost." : std::move(reason));
                }
            }
        };

        try {
            if (conn->IsStopping()) {
                return fail({});
            }
            conn->device = BluetoothLEDevice::FromBluetoothAddressAsync(conn->address).get();
            if (!conn->device) {
                return fail("Could not open the Bluetooth LE controller.");
            }
            if (conn->IsStopping()) {
                return fail({});
            }
            conn->session = GattSession::FromDeviceIdAsync(conn->device.BluetoothDeviceId()).get();
            if (conn->session) {
                conn->session.MaintainConnection(true);
            }
            if (!FindCharacteristics(*conn)) {
                return fail("Could not read GATT services from the Joy-Con 2.");
            }
            conn->response_revoker = conn->command_response.ValueChanged(
                winrt::auto_revoke,
                [this, weak](const GattCharacteristic&, const GattValueChangedEventArgs& args) {
                    const auto locked = weak.lock();
                    if (!locked || locked->IsStopping()) {
                        return;
                    }
                    JoyCon2BleTransportCallbacks cb;
                    {
                        std::scoped_lock lock{cb_mutex};
                        cb = callbacks;
                    }
                    if (cb.on_command_response) {
                        cb.on_command_response(locked->handle,
                                               BufferView(args.CharacteristicValue()));
                    }
                });
            if (!EnableNotify(*conn, conn->command_response)) {
                return fail("Could not subscribe to Joy-Con 2 command responses.");
            }
            conn->input_revoker = conn->input.ValueChanged(
                winrt::auto_revoke,
                [this, weak](const GattCharacteristic&, const GattValueChangedEventArgs& args) {
                    const auto locked = weak.lock();
                    if (!locked || locked->IsStopping()) {
                        return;
                    }
                    JoyCon2BleTransportCallbacks cb;
                    {
                        std::scoped_lock lock{cb_mutex};
                        cb = callbacks;
                    }
                    if (cb.on_input_report) {
                        cb.on_input_report(locked->handle, BufferView(args.CharacteristicValue()));
                    }
                });
            LOG_INFO(Input, "Joy-Con 2 {} report rate {}",
                     conn->side == Switch2::JoyCon2Side::Left ? "left" : "right",
                     SetReportRate(conn->input));
            if (!EnableNotify(*conn, conn->input)) {
                return fail("Could not subscribe to Joy-Con 2 input notifications.");
            }
            if (ApiInformation::IsMethodPresent(L"Windows.Devices.Bluetooth.BluetoothLEDevice",
                                                L"RequestPreferredConnectionParameters")) {
                conn->connection_request = conn->device.RequestPreferredConnectionParameters(
                    BluetoothLEPreferredConnectionParameters::ThroughputOptimized());
            }
            if (conn->IsStopping()) {
                return fail({});
            }
            // Register status callback only after the final device use in RunConnect so the
            // callback never races against handle setup. Handles are closed only after this
            // worker exits and is joined by the sole reaping owner.
            conn->status_revoker = conn->device.ConnectionStatusChanged(
                winrt::auto_revoke,
                [this, weak](const BluetoothLEDevice& device, const IInspectable&) {
                    if (device.ConnectionStatus() != BluetoothConnectionStatus::Disconnected) {
                        return;
                    }
                    const auto locked = weak.lock();
                    if (!locked) {
                        return;
                    }
                    WinRtDisconnectResult result{};
                    {
                        std::scoped_lock lock{mutex};
                        const auto it = connections.find(locked->handle);
                        if (it != connections.end() && it->second == locked) {
                            result = locked->lifecycle.StatusDisconnected();
                            if (result.retired) {
                                locked->RequestStop();
                                retired_connections.push_back(std::move(it->second));
                                connections.erase(it);
                            }
                        }
                    }
                    if (!result.retired) {
                        return;
                    }
                    reaper_cv.notify_all();
                    if (result.notification == WinRtNotification::None) {
                        return;
                    }
                    JoyCon2BleTransportCallbacks cb;
                    {
                        std::scoped_lock lock{cb_mutex};
                        cb = callbacks;
                    }
                    if (result.notification == WinRtNotification::Disconnected) {
                        if (cb.on_disconnected) {
                            cb.on_disconnected(locked->handle, "Bluetooth connection lost.");
                        }
                    } else if (result.notification == WinRtNotification::ConnectFailed &&
                               cb.on_connect_failed) {
                        cb.on_connect_failed(locked->handle, "Bluetooth connection lost.");
                    }
                });
            // Re-check link state after registering ConnectionStatusChanged so a drop between
            // notification subscription and callback registration cannot proceed to on_connected.
            if (conn->device.ConnectionStatus() == BluetoothConnectionStatus::Disconnected) {
                return fail("Bluetooth connection lost.");
            }
        } catch (const winrt::hresult_error& err) {
            return fail(winrt::to_string(err.message()));
        }
        bool begin_connected = false;
        {
            std::scoped_lock lock{mutex};
            const auto it = connections.find(conn->handle);
            if (it != connections.end() && it->second == conn) {
                begin_connected = conn->lifecycle.BeginConnectedNotification();
            }
        }
        if (!begin_connected) {
            // Already retired by explicit Disconnect() or ConnectionStatusChanged().
            winrt::uninit_apartment();
            return;
        }
        JoyCon2BleTransportCallbacks cb;
        {
            std::scoped_lock lock{cb_mutex};
            cb = callbacks;
        }
        if (cb.on_connected) {
            cb.on_connected(conn->handle, conn->side);
        }
        WinRtNotification deferred = WinRtNotification::None;
        {
            std::scoped_lock lock{mutex};
            const auto it = connections.find(conn->handle);
            const bool replaced = it != connections.end() && it->second != conn;
            deferred = conn->lifecycle.FinishConnectedNotification(destroying || replaced);
        }
        if (deferred == WinRtNotification::Disconnected) {
            {
                std::scoped_lock lock{cb_mutex};
                cb = callbacks;
            }
            if (cb.on_disconnected) {
                cb.on_disconnected(conn->handle, "Bluetooth connection lost.");
            }
        }
        winrt::uninit_apartment();
    }

    void EmitAvailability(BluetoothAvailability avail, std::string detail) {
        JoyCon2BleTransportCallbacks cb;
        {
            std::scoped_lock lock{cb_mutex};
            cb = callbacks;
        }
        if (cb.on_availability) {
            cb.on_availability(avail, std::move(detail));
        }
    }

    std::mutex cb_mutex;
    JoyCon2BleTransportCallbacks callbacks;

    std::mutex mutex;
    bool destroying{false};
    std::atomic<bool> scanning{false};
    u64 next_token{0};
    std::unordered_map<u64, std::string> address_to_handle;
    std::unordered_map<std::string, u64> handle_to_address;
    std::unordered_map<std::string, std::shared_ptr<WinRtConnection>> connections;
    std::vector<std::shared_ptr<WinRtConnection>> retired_connections;
    std::condition_variable reaper_cv;
    std::thread reaper_thread;
    BluetoothLEAdvertisementWatcher watcher{nullptr};
    BluetoothLEAdvertisementWatcher::Received_revoker watcher_revoker;
};

} // namespace

std::unique_ptr<JoyCon2BleTransport> CreateNativeJoyCon2BleTransport() {
    return std::make_unique<WinRtJoyCon2BleTransport>();
}

} // namespace InputCommon
