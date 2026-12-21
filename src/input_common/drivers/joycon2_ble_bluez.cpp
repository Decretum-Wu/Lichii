// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Direct Joy-Con 2 Bluetooth LE transport for Linux via BlueZ system D-Bus (libdbus-1).
// Runs all D-Bus traffic on a dedicated worker thread with a private system-bus connection so
// discovery, connection and GATT notifications never block the Qt GUI thread or stall the other
// connected hand.

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <dbus/dbus.h>
#include <unistd.h>

#include <fmt/format.h>

#include "common/logging.h"
#include "input_common/drivers/joycon2_ble_transport.h"

namespace InputCommon {

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char* BluezService = "org.bluez";
constexpr const char* ObjectManagerIface = "org.freedesktop.DBus.ObjectManager";
constexpr const char* PropertiesIface = "org.freedesktop.DBus.Properties";
constexpr const char* AdapterIface = "org.bluez.Adapter1";
constexpr const char* DeviceIface = "org.bluez.Device1";
constexpr const char* GattServiceIface = "org.bluez.GattService1";
constexpr const char* GattCharIface = "org.bluez.GattCharacteristic1";
constexpr std::string_view ReportServiceUuid = "ab7de9be-89fe-49ad-828f-118f09df7fd0";

constexpr auto ServiceResolveTimeout = std::chrono::seconds{12};
constexpr auto ServiceProbeInterval = std::chrono::seconds{1};
constexpr auto CharacteristicBatchDelay = std::chrono::milliseconds{50};

const char* StateText(std::optional<bool> value) {
    return !value ? "unknown" : *value ? "yes" : "no";
}

std::string_view DisconnectReason(std::string_view name) {
    constexpr std::string_view prefix = "org.bluez.Reason.";
    if (name.starts_with(prefix)) {
        name.remove_prefix(prefix.size());
        for (const auto reason : {"Timeout", "Local", "Remote", "Authentication", "Suspend"}) {
            if (name == reason) {
                return reason;
            }
        }
    }
    return "Unknown";
}

struct DBusMsgDeleter {
    void operator()(DBusMessage* msg) const noexcept {
        if (msg) {
            dbus_message_unref(msg);
        }
    }
};
using DBusMsgPtr = std::unique_ptr<DBusMessage, DBusMsgDeleter>;

std::string ToLowerAscii(std::string_view input) {
    std::string out(input);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

BluetoothAvailability ClassifyDBusError(const DBusError& err, std::string& detail_out) {
    const std::string_view name = err.name ? std::string_view{err.name} : std::string_view{};
    const std::string_view msg = err.message ? std::string_view{err.message} : std::string_view{};
    if (name == "org.freedesktop.DBus.Error.AccessDenied" ||
        name == "org.bluez.Error.NotAuthorized" || name == "org.bluez.Error.NotPermitted") {
        detail_out =
            "Bluetooth access was denied by D-Bus/BlueZ policy or sandbox permissions.";
        return BluetoothAvailability::PermissionDenied;
    }
    if (name == "org.bluez.Error.NotReady") {
        detail_out = "Bluetooth adapter is turned off.";
        return BluetoothAvailability::PoweredOff;
    }
    if (name == "org.freedesktop.DBus.Error.ServiceUnknown" ||
        name == "org.freedesktop.DBus.Error.NameHasNoOwner" ||
        name == "org.freedesktop.DBus.Error.FileNotFound") {
        detail_out = "BlueZ Bluetooth daemon (org.bluez) is not running on the system bus.";
        return BluetoothAvailability::Unavailable;
    }
    detail_out = msg.empty() ? std::string{name} : std::string{msg};
    return BluetoothAvailability::Unavailable;
}

bool ExtractFixedBytes(DBusMessageIter* iter, std::vector<u8>& out) {
    if (dbus_message_iter_get_arg_type(iter) != DBUS_TYPE_ARRAY ||
        dbus_message_iter_get_element_type(iter) != DBUS_TYPE_BYTE) {
        return false;
    }
    DBusMessageIter arr;
    dbus_message_iter_recurse(iter, &arr);
    const u8* ptr = nullptr;
    int len = 0;
    dbus_message_iter_get_fixed_array(&arr, &ptr, &len);
    if (len < 0) {
        return false;
    }
    out.assign(ptr, ptr + static_cast<std::size_t>(len));
    return true;
}

void AppendDictStringVariant(DBusMessageIter* dict, const char* key, const char* value) {
    DBusMessageIter entry;
    DBusMessageIter variant;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &variant);
    dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &value);
    dbus_message_iter_close_container(&entry, &variant);
    dbus_message_iter_close_container(dict, &entry);
}

void AppendDictBoolVariant(DBusMessageIter* dict, const char* key, dbus_bool_t value) {
    DBusMessageIter entry;
    DBusMessageIter variant;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "b", &variant);
    dbus_message_iter_append_basic(&variant, DBUS_TYPE_BOOLEAN, &value);
    dbus_message_iter_close_container(&entry, &variant);
    dbus_message_iter_close_container(dict, &entry);
}

struct DeviceProps {
    std::optional<Switch2::JoyCon2Side> pairing_side;
    std::optional<s16> rssi;
    std::optional<bool> connected;
    std::optional<bool> services_resolved;
};

DeviceProps ParseDeviceProperties(DBusMessageIter* props_dict) {
    DeviceProps result;
    if (dbus_message_iter_get_arg_type(props_dict) != DBUS_TYPE_ARRAY) {
        return result;
    }
    DBusMessageIter entry;
    dbus_message_iter_recurse(props_dict, &entry);
    while (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter kv;
        dbus_message_iter_recurse(&entry, &kv);
        if (dbus_message_iter_get_arg_type(&kv) == DBUS_TYPE_STRING) {
            const char* key_c = nullptr;
            dbus_message_iter_get_basic(&kv, &key_c);
            const std::string_view key = key_c ? std::string_view{key_c} : std::string_view{};
            if (dbus_message_iter_next(&kv) &&
                dbus_message_iter_get_arg_type(&kv) == DBUS_TYPE_VARIANT) {
                DBusMessageIter val;
                dbus_message_iter_recurse(&kv, &val);
                const int val_type = dbus_message_iter_get_arg_type(&val);
                if (key == "RSSI" && val_type == DBUS_TYPE_INT16) {
                    dbus_int16_t rssi = 0;
                    dbus_message_iter_get_basic(&val, &rssi);
                    result.rssi = static_cast<s16>(rssi);
                } else if (key == "Connected" && val_type == DBUS_TYPE_BOOLEAN) {
                    dbus_bool_t flag = FALSE;
                    dbus_message_iter_get_basic(&val, &flag);
                    result.connected = (flag != FALSE);
                } else if (key == "ServicesResolved" && val_type == DBUS_TYPE_BOOLEAN) {
                    dbus_bool_t flag = FALSE;
                    dbus_message_iter_get_basic(&val, &flag);
                    result.services_resolved = (flag != FALSE);
                } else if (key == "ManufacturerData" && val_type == DBUS_TYPE_ARRAY) {
                    DBusMessageIter mfg_entry;
                    dbus_message_iter_recurse(&val, &mfg_entry);
                    while (dbus_message_iter_get_arg_type(&mfg_entry) == DBUS_TYPE_DICT_ENTRY) {
                        DBusMessageIter mkv;
                        dbus_message_iter_recurse(&mfg_entry, &mkv);
                        if (dbus_message_iter_get_arg_type(&mkv) == DBUS_TYPE_UINT16) {
                            dbus_uint16_t company_id = 0;
                            dbus_message_iter_get_basic(&mkv, &company_id);
                            if (dbus_message_iter_next(&mkv) &&
                                dbus_message_iter_get_arg_type(&mkv) == DBUS_TYPE_VARIANT) {
                                DBusMessageIter mval;
                                dbus_message_iter_recurse(&mkv, &mval);
                                std::vector<u8> payload;
                                if (ExtractFixedBytes(&mval, payload)) {
                                    const auto parsed =
                                        Switch2::ParseBleAdvertisement(company_id, payload);
                                    if (parsed && parsed->is_pairing_offer) {
                                        const auto side =
                                            Switch2::JoyCon2SideFromProductId(parsed->product_id);
                                        if (side) {
                                            result.pairing_side = *side;
                                        }
                                    }
                                }
                            }
                        }
                        dbus_message_iter_next(&mfg_entry);
                    }
                }
            }
        }
        dbus_message_iter_next(&entry);
    }
    return result;
}

struct GattInfo {
    std::string uuid_lower;
    bool write_without_response{false};
};

GattInfo ParseGattProperties(DBusMessageIter* props_dict) {
    GattInfo info;
    if (dbus_message_iter_get_arg_type(props_dict) != DBUS_TYPE_ARRAY) {
        return info;
    }
    DBusMessageIter entry;
    dbus_message_iter_recurse(props_dict, &entry);
    while (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter kv;
        dbus_message_iter_recurse(&entry, &kv);
        if (dbus_message_iter_get_arg_type(&kv) == DBUS_TYPE_STRING) {
            const char* key_c = nullptr;
            dbus_message_iter_get_basic(&kv, &key_c);
            const std::string_view key = key_c ? std::string_view{key_c} : std::string_view{};
            if (dbus_message_iter_next(&kv) &&
                dbus_message_iter_get_arg_type(&kv) == DBUS_TYPE_VARIANT) {
                DBusMessageIter val;
                dbus_message_iter_recurse(&kv, &val);
                if (key == "UUID" && dbus_message_iter_get_arg_type(&val) == DBUS_TYPE_STRING) {
                    const char* uuid_c = nullptr;
                    dbus_message_iter_get_basic(&val, &uuid_c);
                    if (uuid_c) {
                        info.uuid_lower = ToLowerAscii(uuid_c);
                    }
                } else if (key == "Flags" &&
                           dbus_message_iter_get_arg_type(&val) == DBUS_TYPE_ARRAY) {
                    DBusMessageIter flag_it;
                    dbus_message_iter_recurse(&val, &flag_it);
                    while (dbus_message_iter_get_arg_type(&flag_it) == DBUS_TYPE_STRING) {
                        const char* flag_c = nullptr;
                        dbus_message_iter_get_basic(&flag_it, &flag_c);
                        if (flag_c && std::string_view{flag_c} == "write-without-response") {
                            info.write_without_response = true;
                        }
                        dbus_message_iter_next(&flag_it);
                    }
                }
            }
        }
        dbus_message_iter_next(&entry);
    }
    return info;
}

class BluezJoyCon2BleTransport final : public JoyCon2BleTransport {
public:
    BluezJoyCon2BleTransport() {
        dbus_threads_init_default();
        worker = std::thread([this] { WorkerLoop(); });
    }

    ~BluezJoyCon2BleTransport() override {
        {
            std::scoped_lock lock{task_mutex};
            stopping = true;
        }
        task_cv.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
    }

    void SetCallbacks(JoyCon2BleTransportCallbacks callbacks_) override {
        std::scoped_lock lock{cb_mutex};
        callbacks = std::move(callbacks_);
    }

    BluetoothAvailability CheckAvailability() override {
        if (std::this_thread::get_id() == worker.get_id()) {
            std::string detail;
            const auto avail = ProbeAdapterOnWorker(detail);
            EmitAvailability(avail, std::move(detail));
            return avail;
        }
        auto promise = std::make_shared<std::promise<BluetoothAvailability>>();
        auto future = promise->get_future();
        Enqueue([this, promise]() {
            std::string detail;
            const auto avail = ProbeAdapterOnWorker(detail);
            EmitAvailability(avail, std::move(detail));
            promise->set_value(avail);
        });
        if (future.wait_for(std::chrono::seconds{3}) == std::future_status::ready) {
            return future.get();
        }
        return BluetoothAvailability::Unavailable;
    }

    bool StartScan() override {
        if (std::this_thread::get_id() == worker.get_id()) {
            return StartScanOnWorker();
        }
        auto gate = std::make_shared<TaskGate>();
        auto promise = std::make_shared<std::promise<bool>>();
        auto future = promise->get_future();
        Enqueue([this, gate, promise]() {
            if (!gate->TryStart()) {
                return;
            }
            promise->set_value(StartScanOnWorker());
        });
        if (future.wait_for(std::chrono::seconds{3}) == std::future_status::ready) {
            return future.get();
        }
        if (!gate->CancelBeforeStart()) {
            Enqueue([this]() { StopScanOnWorker(); });
        }
        return false;
    }

    void StopScan() override {
        if (std::this_thread::get_id() == worker.get_id()) {
            StopScanOnWorker();
            return;
        }
        Enqueue([this]() { StopScanOnWorker(); });
    }

    bool Connect(const std::string& handle, Switch2::JoyCon2Side side) override {
        if (std::this_thread::get_id() == worker.get_id()) {
            return StartConnectOnWorker(handle, side);
        }
        auto gate = std::make_shared<TaskGate>();
        auto promise = std::make_shared<std::promise<bool>>();
        auto future = promise->get_future();
        Enqueue([this, gate, handle, side, promise]() {
            if (!gate->TryStart()) {
                return;
            }
            promise->set_value(StartConnectOnWorker(handle, side));
        });
        if (future.wait_for(std::chrono::seconds{3}) == std::future_status::ready) {
            return future.get();
        }
        if (!gate->CancelBeforeStart()) {
            Enqueue([this, handle]() { DisconnectOnWorker(handle); });
        }
        return false;
    }

    void Disconnect(const std::string& handle) override {
        if (std::this_thread::get_id() == worker.get_id()) {
            DisconnectOnWorker(handle);
            return;
        }
        Enqueue([this, handle]() { DisconnectOnWorker(handle); });
    }

    bool WriteCommand(const std::string& handle, std::span<const u8> data) override {
        if (std::this_thread::get_id() == worker.get_id()) {
            return WriteCommandOnWorker(handle, data);
        }
        auto gate = std::make_shared<TaskGate>();
        std::vector<u8> payload(data.begin(), data.end());
        auto promise = std::make_shared<std::promise<bool>>();
        auto future = promise->get_future();
        Enqueue([this, gate, handle, payload = std::move(payload), promise]() {
            if (!gate->TryStart()) {
                return;
            }
            promise->set_value(WriteCommandOnWorker(handle, payload));
        });
        if (future.wait_for(std::chrono::seconds{2}) == std::future_status::ready) {
            return future.get();
        }
        gate->CancelBeforeStart();
        return false;
    }

    bool OpenOsBluetoothSettings() override {
        constexpr std::array<std::pair<const char*, const char*>, 3> launchers{{
            {"gnome-control-center", "bluetooth"},
            {"systemsettings", "kcm_bluetooth"},
            {"blueman-manager", nullptr},
        }};
        for (const auto& [exe, arg] : launchers) {
            const std::string probe = std::string{"command -v "} + exe + " >/dev/null 2>&1";
            if (std::system(probe.c_str()) != 0) {
                continue;
            }
            const pid_t pid = fork();
            if (pid == 0) {
                if (arg != nullptr) {
                    execlp(exe, exe, arg, static_cast<char*>(nullptr));
                } else {
                    execlp(exe, exe, static_cast<char*>(nullptr));
                }
                _exit(127);
            }
            if (pid > 0) {
                return true;
            }
        }
        return false;
    }

    std::string PlatformName() const override {
        return "Linux";
    }

private:
    struct TaskGate {
        std::mutex mutex;
        bool started{};
        bool cancelled{};

        bool TryStart() {
            std::scoped_lock lock{mutex};
            if (cancelled) {
                return false;
            }
            started = true;
            return true;
        }

        // Returns true if the task was cancelled before starting; false if it already started.
        bool CancelBeforeStart() {
            std::scoped_lock lock{mutex};
            if (started) {
                return false;
            }
            cancelled = true;
            return true;
        }
    };

    enum class LinkPhase {
        WaitingForScan,
        Connecting,
        ResolvingServices,
        Ready,
    };

    enum class ScanState {
        Inactive,
        Active,
        Pausing,
        Paused,
        Resuming,
    };

    const char* DiscoveryStatus() const {
        if (scan_state == ScanState::Pausing) {
            return "pausing";
        }
        if (scan_state == ScanState::Resuming) {
            return "resuming";
        }
        return scan_state == ScanState::Active ? "true" : "false";
    }

    struct Link {
        std::string handle;
        std::string device_path;
        Switch2::JoyCon2Side side{Switch2::JoyCon2Side::Left};
        LinkPhase phase{LinkPhase::Connecting};
        Clock::time_point started{Clock::now()};
        Clock::time_point next_probe{};
        Clock::time_point deadline{};
        std::optional<bool> resolved;
        std::string last_probe;
        DBusPendingCall* pending_connect{nullptr};
        std::string input_path;
        std::string command_path;
        std::string response_path;
        bool command_write_without_response{false};
        bool input_notifying{false};
        bool response_notifying{false};

        const char* Hand() const {
            return side == Switch2::JoyCon2Side::Left ? "left" : "right";
        }

        auto ElapsedMs() const {
            return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started)
                .count();
        }
    };

    struct PendingConnectContext {
        BluezJoyCon2BleTransport* self;
        std::string handle;
    };

    void Enqueue(std::function<void()> fn) {
        {
            std::scoped_lock lock{task_mutex};
            if (stopping) {
                return;
            }
            tasks.push_back(std::move(fn));
        }
        task_cv.notify_all();
    }

    bool EnsureBusConnected(std::string& detail_out) {
        if (bus && dbus_connection_get_is_connected(bus)) {
            return true;
        }
        CloseBus();
        DBusError err;
        dbus_error_init(&err);
        bus = dbus_bus_get_private(DBUS_BUS_SYSTEM, &err);
        if (!bus || dbus_error_is_set(&err)) {
            ClassifyDBusError(err, detail_out);
            dbus_error_free(&err);
            CloseBus();
            return false;
        }
        dbus_connection_set_exit_on_disconnect(bus, FALSE);
        dbus_connection_add_filter(bus, &StaticDBusFilter, this, nullptr);
        dbus_bus_add_match(
            bus,
            "type='signal',sender='org.bluez',interface='org.freedesktop.DBus.ObjectManager'",
            &err);
        dbus_error_free(&err);
        dbus_bus_add_match(
            bus,
            "type='signal',sender='org.bluez',interface='org.freedesktop.DBus.Properties',"
            "member='PropertiesChanged'",
            &err);
        dbus_error_free(&err);
        dbus_bus_add_match(bus,
                           "type='signal',sender='org.bluez',interface='org.bluez.Device1',"
                           "member='Disconnected'",
                           &err);
        dbus_error_free(&err);
        dbus_connection_flush(bus);
        return true;
    }

    void CloseBus() {
        if (!bus) {
            return;
        }
        if (scan_change) {
            dbus_pending_call_cancel(scan_change);
            dbus_pending_call_unref(scan_change);
            scan_change = nullptr;
        }
        scan_state = ScanState::Inactive;
        dbus_connection_remove_filter(bus, &StaticDBusFilter, this);
        dbus_connection_close(bus);
        dbus_connection_unref(bus);
        bus = nullptr;
    }

    std::string TokenForPath(const std::string& device_path) {
        const auto it = path_to_handle.find(device_path);
        if (it != path_to_handle.end()) {
            return it->second;
        }
        const std::string token = fmt::format("bluez-{}", ++next_token);
        path_to_handle.emplace(device_path, token);
        handle_to_path.emplace(token, device_path);
        return token;
    }

    DBusMsgPtr CallSync(const char* path, const char* iface, const char* method,
                        const std::function<void(DBusMessageIter*)>& build_args,
                        DBusError& err, int timeout_ms = 2500) {
        DBusMsgPtr msg{dbus_message_new_method_call(BluezService, path, iface, method)};
        if (!msg) {
            return nullptr;
        }
        if (build_args) {
            DBusMessageIter iter;
            dbus_message_iter_init_append(msg.get(), &iter);
            build_args(&iter);
        }
        return DBusMsgPtr{dbus_connection_send_with_reply_and_block(bus, msg.get(), timeout_ms, &err)};
    }

    BluetoothAvailability ProbeAdapterOnWorker(std::string& detail_out) {
        if (!EnsureBusConnected(detail_out)) {
            if (detail_out.empty()) {
                detail_out = "Could not connect to the Linux system D-Bus for BlueZ.";
            }
            return BluetoothAvailability::Unavailable;
        }
        DBusError err;
        dbus_error_init(&err);
        auto reply = CallSync("/", ObjectManagerIface, "GetManagedObjects", nullptr, err, 2500);
        if (!reply || dbus_error_is_set(&err)) {
            const auto avail = ClassifyDBusError(err, detail_out);
            dbus_error_free(&err);
            return avail;
        }

        adapter_path.clear();
        adapter_discovering.reset();
        bool found_adapter = false;
        bool powered = false;

        DBusMessageIter root;
        if (dbus_message_iter_init(reply.get(), &root) &&
            dbus_message_iter_get_arg_type(&root) == DBUS_TYPE_ARRAY) {
            DBusMessageIter obj_entry;
            dbus_message_iter_recurse(&root, &obj_entry);
            while (dbus_message_iter_get_arg_type(&obj_entry) == DBUS_TYPE_DICT_ENTRY) {
                DBusMessageIter okv;
                dbus_message_iter_recurse(&obj_entry, &okv);
                if (dbus_message_iter_get_arg_type(&okv) == DBUS_TYPE_OBJECT_PATH) {
                    const char* obj_path_c = nullptr;
                    dbus_message_iter_get_basic(&okv, &obj_path_c);
                    const std::string obj_path = obj_path_c ? obj_path_c : "";
                    if (dbus_message_iter_next(&okv) &&
                        dbus_message_iter_get_arg_type(&okv) == DBUS_TYPE_ARRAY) {
                        DBusMessageIter iface_entry;
                        dbus_message_iter_recurse(&okv, &iface_entry);
                        while (dbus_message_iter_get_arg_type(&iface_entry) ==
                               DBUS_TYPE_DICT_ENTRY) {
                            DBusMessageIter ikv;
                            dbus_message_iter_recurse(&iface_entry, &ikv);
                            if (dbus_message_iter_get_arg_type(&ikv) == DBUS_TYPE_STRING) {
                                const char* iface_c = nullptr;
                                dbus_message_iter_get_basic(&ikv, &iface_c);
                                if (iface_c && std::string_view{iface_c} == AdapterIface &&
                                    dbus_message_iter_next(&ikv) &&
                                    dbus_message_iter_get_arg_type(&ikv) == DBUS_TYPE_ARRAY) {
                                    bool this_powered = false;
                                    std::optional<bool> discovering;
                                    DBusMessageIter prop_entry;
                                    dbus_message_iter_recurse(&ikv, &prop_entry);
                                    while (dbus_message_iter_get_arg_type(&prop_entry) ==
                                           DBUS_TYPE_DICT_ENTRY) {
                                        DBusMessageIter pkv;
                                        dbus_message_iter_recurse(&prop_entry, &pkv);
                                        if (dbus_message_iter_get_arg_type(&pkv) ==
                                            DBUS_TYPE_STRING) {
                                            const char* key_c = nullptr;
                                            dbus_message_iter_get_basic(&pkv, &key_c);
                                            const std::string_view key{key_c ? key_c : ""};
                                            if ((key == "Powered" || key == "Discovering") &&
                                                dbus_message_iter_next(&pkv) &&
                                                dbus_message_iter_get_arg_type(&pkv) ==
                                                    DBUS_TYPE_VARIANT) {
                                                DBusMessageIter pval;
                                                dbus_message_iter_recurse(&pkv, &pval);
                                                if (dbus_message_iter_get_arg_type(&pval) ==
                                                    DBUS_TYPE_BOOLEAN) {
                                                    dbus_bool_t p = FALSE;
                                                    dbus_message_iter_get_basic(&pval, &p);
                                                    if (key == "Powered") {
                                                        this_powered = (p != FALSE);
                                                    } else {
                                                        discovering = (p != FALSE);
                                                    }
                                                }
                                            }
                                        }
                                        dbus_message_iter_next(&prop_entry);
                                    }
                                    if (!found_adapter || (this_powered && !powered)) {
                                        found_adapter = true;
                                        powered = this_powered;
                                        adapter_path = obj_path;
                                        adapter_discovering = discovering;
                                    }
                                }
                            }
                            dbus_message_iter_next(&iface_entry);
                        }
                    }
                }
                dbus_message_iter_next(&obj_entry);
            }
        }

        if (!found_adapter) {
            detail_out = "No Bluetooth adapter was found in BlueZ.";
            return BluetoothAvailability::Unavailable;
        }
        if (!powered) {
            detail_out = "Bluetooth is turned off on this Linux machine.";
            return BluetoothAvailability::PoweredOff;
        }
        return BluetoothAvailability::Ready;
    }

    bool StartScanOnWorker() {
        if (scan_state == ScanState::Pausing || scan_state == ScanState::Paused ||
            scan_state == ScanState::Resuming) {
            scanning = true;
            return true;
        }
        std::string detail;
        const auto avail = ProbeAdapterOnWorker(detail);
        EmitAvailability(avail, detail);
        if (avail != BluetoothAvailability::Ready || adapter_path.empty()) {
            return false;
        }
        LOG_INFO(Input, "Joy-Con 2 BlueZ search: own discovery={}, adapter Discovering={}, "
                        "pause scan during setup={}",
                 DiscoveryStatus(), StateText(adapter_discovering), pause_scan);
        DBusError err;
        dbus_error_init(&err);
        CallSync(
            adapter_path.c_str(), AdapterIface, "SetDiscoveryFilter",
            [](DBusMessageIter* iter) {
                DBusMessageIter dict;
                dbus_message_iter_open_container(iter, DBUS_TYPE_ARRAY, "{sv}", &dict);
                AppendDictStringVariant(&dict, "Transport", "le");
                AppendDictBoolVariant(&dict, "DuplicateData", TRUE);
                dbus_message_iter_close_container(iter, &dict);
            },
            err, 2000);
        dbus_error_free(&err);

        dbus_error_init(&err);
        auto reply =
            CallSync(adapter_path.c_str(), AdapterIface, "StartDiscovery", nullptr, err, 2500);
        if (!reply && dbus_error_is_set(&err)) {
            const std::string_view name = err.name ? std::string_view{err.name} : "";
            if (name != "org.bluez.Error.InProgress") {
                std::string err_detail;
                const auto err_avail = ClassifyDBusError(err, err_detail);
                dbus_error_free(&err);
                EmitAvailability(err_avail, std::move(err_detail));
                return false;
            }
            dbus_error_free(&err);
        } else {
            dbus_error_free(&err);
            scan_state = ScanState::Active;
        }

        scanning = true;
        ScanExistingObjectsOnWorker();
        return true;
    }

    void StopScanOnWorker() {
        scanning = false;
        if (scan_state != ScanState::Active) {
            return;
        }
        scan_state = ScanState::Inactive;
        if (!bus || adapter_path.empty()) {
            return;
        }
        DBusError err;
        dbus_error_init(&err);
        CallSync(adapter_path.c_str(), AdapterIface, "StopDiscovery", nullptr, err, 1500);
        dbus_error_free(&err);
    }

    void ScanExistingObjectsOnWorker() {
        if (!bus || !scanning) {
            return;
        }
        DBusError err;
        dbus_error_init(&err);
        auto reply = CallSync("/", ObjectManagerIface, "GetManagedObjects", nullptr, err, 2000);
        if (!reply || dbus_error_is_set(&err)) {
            dbus_error_free(&err);
            return;
        }
        DBusMessageIter root;
        if (!dbus_message_iter_init(reply.get(), &root) ||
            dbus_message_iter_get_arg_type(&root) != DBUS_TYPE_ARRAY) {
            return;
        }
        DBusMessageIter obj_entry;
        dbus_message_iter_recurse(&root, &obj_entry);
        while (dbus_message_iter_get_arg_type(&obj_entry) == DBUS_TYPE_DICT_ENTRY) {
            DBusMessageIter okv;
            dbus_message_iter_recurse(&obj_entry, &okv);
            if (dbus_message_iter_get_arg_type(&okv) == DBUS_TYPE_OBJECT_PATH) {
                const char* obj_path_c = nullptr;
                dbus_message_iter_get_basic(&okv, &obj_path_c);
                const std::string obj_path = obj_path_c ? obj_path_c : "";
                if (dbus_message_iter_next(&okv) &&
                    dbus_message_iter_get_arg_type(&okv) == DBUS_TYPE_ARRAY) {
                    InspectObjectInterfaces(obj_path, &okv);
                }
            }
            dbus_message_iter_next(&obj_entry);
        }
    }

    bool StartConnectOnWorker(const std::string& handle, Switch2::JoyCon2Side side) {
        if (!bus) {
            return false;
        }
        const auto path_it = handle_to_path.find(handle);
        if (path_it == handle_to_path.end() || links.contains(handle)) {
            return false;
        }
        auto link = std::make_shared<Link>();
        link->handle = handle;
        link->device_path = path_it->second;
        link->side = side;
        links.emplace(handle, link);
        if (pause_scan && scan_state != ScanState::Inactive) {
            link->phase = LinkPhase::WaitingForScan;
            return true;
        }
        if (!BeginConnect(link)) {
            links.erase(handle);
            return false;
        }
        return true;
    }

    bool BeginConnect(const std::shared_ptr<Link>& link) {
        link->phase = LinkPhase::Connecting;
        link->started = Clock::now();
        DBusMsgPtr msg{dbus_message_new_method_call(BluezService, link->device_path.c_str(),
                                                    DeviceIface, "Connect")};
        if (!msg) {
            return false;
        }
        DBusPendingCall* pending = nullptr;
        if (!dbus_connection_send_with_reply(bus, msg.get(), &pending, 10000) || !pending) {
            return false;
        }
        auto* ctx = new PendingConnectContext{this, link->handle};
        dbus_pending_call_set_notify(
            pending, &StaticConnectReply, ctx,
            [](void* data) { delete static_cast<PendingConnectContext*>(data); });
        link->pending_connect = pending;
        LOG_INFO(Input, "Joy-Con 2 BlueZ {} Connect: own discovery={}, adapter Discovering={}",
                 link->Hand(), DiscoveryStatus(), StateText(adapter_discovering));
        dbus_connection_flush(bus);
        return true;
    }

    static void StaticConnectReply(DBusPendingCall* pending, void* user_data) {
        auto* ctx = static_cast<PendingConnectContext*>(user_data);
        ctx->self->OnConnectReply(ctx->handle, pending);
    }

    void OnConnectReply(std::string handle, DBusPendingCall* pending) {
        const auto it = links.find(handle);
        if (it == links.end()) {
            dbus_pending_call_unref(pending);
            return;
        }
        auto link = it->second;
        if (link->pending_connect == pending) {
            link->pending_connect = nullptr;
        }
        DBusMsgPtr reply{dbus_pending_call_steal_reply(pending)};
        dbus_pending_call_unref(pending);

        if (!reply || dbus_message_get_type(reply.get()) == DBUS_MESSAGE_TYPE_ERROR) {
            const char* error = "failed";
            if (!reply || dbus_message_is_error(reply.get(), DBUS_ERROR_NO_REPLY)) {
                error = "no reply";
            } else if (dbus_message_is_error(reply.get(), "org.bluez.Error.InProgress")) {
                error = "already in progress";
            } else if (dbus_message_is_error(reply.get(), DBUS_ERROR_ACCESS_DENIED) ||
                       dbus_message_is_error(reply.get(), "org.bluez.Error.NotAuthorized")) {
                error = "access denied";
            }
            LOG_WARNING(Input, "Joy-Con 2 BlueZ {} +{} ms Connect reply: {}",
                        link->Hand(), link->ElapsedMs(), error);
            links.erase(handle);
            EmitConnectFailed(handle, fmt::format("BlueZ connection: {}.", error));
            return;
        }

        LOG_INFO(Input, "Joy-Con 2 BlueZ {} +{} ms Connect reply: success", link->Hand(),
                 link->ElapsedMs());
        link->phase = LinkPhase::ResolvingServices;
        link->deadline = Clock::now() + ServiceResolveTimeout;
        TryResolveAndSubscribe(link);
    }

    void TryResolveAndSubscribe(const std::shared_ptr<Link>& link) {
        if (!bus || link->phase != LinkPhase::ResolvingServices) {
            return;
        }
        DBusError err;
        dbus_error_init(&err);
        auto reply = CallSync("/", ObjectManagerIface, "GetManagedObjects", nullptr, err, 2500);
        link->next_probe = Clock::now() + ServiceProbeInterval;
        if (!reply || dbus_error_is_set(&err)) {
            if (link->last_probe != "GetManagedObjects failed") {
                link->last_probe = "GetManagedObjects failed";
                LOG_WARNING(Input, "Joy-Con 2 BlueZ {} +{} ms {}", link->Hand(), link->ElapsedMs(),
                            link->last_probe);
            }
            dbus_error_free(&err);
            return;
        }

        const std::string prefix = link->device_path + "/";
        DeviceProps device;
        bool found_device = false;
        int services = 0;
        int characteristics = 0;
        bool report_service = false;
        std::string input_path;
        std::string command_path;
        std::string response_path;
        bool write_no_resp = false;

        DBusMessageIter root;
        if (dbus_message_iter_init(reply.get(), &root) &&
            dbus_message_iter_get_arg_type(&root) == DBUS_TYPE_ARRAY) {
            DBusMessageIter obj_entry;
            dbus_message_iter_recurse(&root, &obj_entry);
            while (dbus_message_iter_get_arg_type(&obj_entry) == DBUS_TYPE_DICT_ENTRY) {
                DBusMessageIter okv;
                dbus_message_iter_recurse(&obj_entry, &okv);
                if (dbus_message_iter_get_arg_type(&okv) == DBUS_TYPE_OBJECT_PATH) {
                    const char* obj_path_c = nullptr;
                    dbus_message_iter_get_basic(&okv, &obj_path_c);
                    const std::string obj_path = obj_path_c ? obj_path_c : "";
                    if (dbus_message_iter_next(&okv) &&
                        dbus_message_iter_get_arg_type(&okv) == DBUS_TYPE_ARRAY) {
                        if (obj_path == link->device_path) {
                            DBusMessageIter iface_entry;
                            dbus_message_iter_recurse(&okv, &iface_entry);
                            while (dbus_message_iter_get_arg_type(&iface_entry) ==
                                   DBUS_TYPE_DICT_ENTRY) {
                                DBusMessageIter ikv;
                                dbus_message_iter_recurse(&iface_entry, &ikv);
                                const char* iface_c = nullptr;
                                dbus_message_iter_get_basic(&ikv, &iface_c);
                                if (iface_c && std::string_view{iface_c} == DeviceIface &&
                                    dbus_message_iter_next(&ikv)) {
                                    found_device = true;
                                    device = ParseDeviceProperties(&ikv);
                                }
                                dbus_message_iter_next(&iface_entry);
                            }
                        } else if (obj_path.starts_with(prefix)) {
                            DBusMessageIter iface_entry;
                            dbus_message_iter_recurse(&okv, &iface_entry);
                            while (dbus_message_iter_get_arg_type(&iface_entry) ==
                                   DBUS_TYPE_DICT_ENTRY) {
                                DBusMessageIter ikv;
                                dbus_message_iter_recurse(&iface_entry, &ikv);
                                const char* iface_c = nullptr;
                                dbus_message_iter_get_basic(&ikv, &iface_c);
                                const std::string_view iface{iface_c ? iface_c : ""};
                                if (iface == GattServiceIface && dbus_message_iter_next(&ikv)) {
                                    ++services;
                                    report_service |=
                                        ParseGattProperties(&ikv).uuid_lower == ReportServiceUuid;
                                } else if (iface == GattCharIface && dbus_message_iter_next(&ikv)) {
                                    ++characteristics;
                                    const auto info = ParseGattProperties(&ikv);
                                    if (info.uuid_lower == Switch2::InputReportUuidStr) {
                                        input_path = obj_path;
                                    } else if (info.uuid_lower == Switch2::CommandUuidStr) {
                                        command_path = obj_path;
                                        write_no_resp = info.write_without_response;
                                    } else if (info.uuid_lower == Switch2::CommandResponseUuidStr) {
                                        response_path = obj_path;
                                    }
                                }
                                dbus_message_iter_next(&iface_entry);
                            }
                        }
                    }
                }
                dbus_message_iter_next(&obj_entry);
            }
        }

        const auto summary = fmt::format(
            "device={} Connected={} ServicesResolved={} services={} report_service={} "
            "characteristics={} input={} command={} response={}",
            found_device, StateText(device.connected), StateText(device.services_resolved),
            services, report_service, characteristics, !input_path.empty(), !command_path.empty(),
            !response_path.empty());
        if (link->last_probe != summary) {
            link->last_probe = summary;
            LOG_INFO(Input, "Joy-Con 2 BlueZ {} +{} ms GATT: {}", link->Hand(), link->ElapsedMs(),
                     summary);
        }
        if (device.connected == false) {
            SetupDisconnected(link);
            return;
        }
        link->resolved = device.services_resolved;
        if (!found_device || input_path.empty() || command_path.empty() || response_path.empty()) {
            return;
        }

        link->input_path = std::move(input_path);
        link->command_path = std::move(command_path);
        link->response_path = std::move(response_path);
        link->command_write_without_response = write_no_resp;

        dbus_error_init(&err);
        auto rsp_reply =
            CallSync(link->response_path.c_str(), GattCharIface, "StartNotify", nullptr, err, 2500);
        if (!rsp_reply || dbus_error_is_set(&err)) {
            dbus_error_free(&err);
            DisconnectDevicePath(link->device_path);
            links.erase(link->handle);
            EmitConnectFailed(link->handle, "Could not subscribe to Joy-Con 2 command replies.");
            return;
        }
        link->response_notifying = true;

        dbus_error_init(&err);
        auto inp_reply =
            CallSync(link->input_path.c_str(), GattCharIface, "StartNotify", nullptr, err, 2500);
        if (!inp_reply || dbus_error_is_set(&err)) {
            dbus_error_free(&err);
            StopNotifyPath(link->response_path);
            DisconnectDevicePath(link->device_path);
            links.erase(link->handle);
            EmitConnectFailed(link->handle, "Could not subscribe to Joy-Con 2 input reports.");
            return;
        }
        link->input_notifying = true;

        link->phase = LinkPhase::Ready;
        LOG_INFO(Input, "Joy-Con 2 BlueZ {} +{} ms GATT notifications active", link->Hand(),
                 link->ElapsedMs());
        char_path_to_link[link->input_path] = {link->handle, true};
        char_path_to_link[link->response_path] = {link->handle, false};

        JoyCon2BleTransportCallbacks cb;
        {
            std::scoped_lock lock{cb_mutex};
            cb = callbacks;
        }
        if (cb.on_connected) {
            cb.on_connected(link->handle, link->side);
        }
    }

    void StopNotifyPath(const std::string& path) {
        if (!bus || path.empty()) {
            return;
        }
        DBusError err;
        dbus_error_init(&err);
        CallSync(path.c_str(), GattCharIface, "StopNotify", nullptr, err, 1000);
        dbus_error_free(&err);
    }

    void DisconnectDevicePath(const std::string& device_path) {
        if (!bus || device_path.empty()) {
            return;
        }
        DBusError err;
        dbus_error_init(&err);
        CallSync(device_path.c_str(), DeviceIface, "Disconnect", nullptr, err, 1500);
        dbus_error_free(&err);
    }

    void DisconnectOnWorker(const std::string& handle) {
        const auto it = links.find(handle);
        if (it == links.end()) {
            return;
        }
        auto link = std::move(it->second);
        links.erase(it);
        if (link->phase == LinkPhase::WaitingForScan) {
            return;
        }
        if (link->pending_connect) {
            dbus_pending_call_cancel(link->pending_connect);
            dbus_pending_call_unref(link->pending_connect);
            link->pending_connect = nullptr;
        }
        if (!link->input_path.empty()) {
            char_path_to_link.erase(link->input_path);
        }
        if (!link->response_path.empty()) {
            char_path_to_link.erase(link->response_path);
        }
        if (link->input_notifying) {
            StopNotifyPath(link->input_path);
        }
        if (link->response_notifying) {
            StopNotifyPath(link->response_path);
        }
        DisconnectDevicePath(link->device_path);
    }

    bool WriteCommandOnWorker(const std::string& handle, std::span<const u8> payload) {
        if (!bus) {
            return false;
        }
        const auto it = links.find(handle);
        if (it == links.end() || it->second->phase != LinkPhase::Ready ||
            it->second->command_path.empty()) {
            return false;
        }
        const auto& link = it->second;
        DBusError err;
        dbus_error_init(&err);
        auto reply = CallSync(
            link->command_path.c_str(), GattCharIface, "WriteValue",
            [&](DBusMessageIter* iter) {
                DBusMessageIter arr;
                dbus_message_iter_open_container(iter, DBUS_TYPE_ARRAY, "y", &arr);
                const u8* data_ptr = payload.data();
                dbus_message_iter_append_fixed_array(&arr, DBUS_TYPE_BYTE, &data_ptr,
                                                     static_cast<int>(payload.size()));
                dbus_message_iter_close_container(iter, &arr);

                DBusMessageIter opts;
                dbus_message_iter_open_container(iter, DBUS_TYPE_ARRAY, "{sv}", &opts);
                if (link->command_write_without_response) {
                    AppendDictStringVariant(&opts, "type", "command");
                }
                dbus_message_iter_close_container(iter, &opts);
            },
            err, 1500);
        const bool ok = reply != nullptr && !dbus_error_is_set(&err);
        dbus_error_free(&err);
        return ok;
    }

    void InspectObjectInterfaces(const std::string& obj_path, DBusMessageIter* ifaces_dict) {
        DBusMessageIter iface_entry;
        dbus_message_iter_recurse(ifaces_dict, &iface_entry);
        while (dbus_message_iter_get_arg_type(&iface_entry) == DBUS_TYPE_DICT_ENTRY) {
            DBusMessageIter ikv;
            dbus_message_iter_recurse(&iface_entry, &ikv);
            if (dbus_message_iter_get_arg_type(&ikv) == DBUS_TYPE_STRING) {
                const char* iface_c = nullptr;
                dbus_message_iter_get_basic(&ikv, &iface_c);
                if (iface_c && std::string_view{iface_c} == DeviceIface &&
                    dbus_message_iter_next(&ikv)) {
                    HandleDeviceProps(obj_path, ParseDeviceProperties(&ikv));
                } else if (iface_c && std::string_view{iface_c} == GattCharIface) {
                    for (const auto& [handle, link] : links) {
                        if (link->phase == LinkPhase::ResolvingServices &&
                            obj_path.starts_with(link->device_path + "/")) {
                            link->next_probe =
                                std::min(link->next_probe, Clock::now() + CharacteristicBatchDelay);
                        }
                    }
                }
            }
            dbus_message_iter_next(&iface_entry);
        }
    }

    void SetupDisconnected(const std::shared_ptr<Link>& link) {
        LOG_WARNING(Input, "Joy-Con 2 BlueZ {} +{} ms disconnected during GATT discovery",
                    link->Hand(), link->ElapsedMs());
        links.erase(link->handle);
        EmitConnectFailed(link->handle, "Bluetooth connection lost during setup.");
    }

    void HandleDeviceProps(const std::string& device_path, const DeviceProps& props) {
        if (scanning && props.pairing_side.has_value()) {
            JoyCon2BleCandidate candidate{
                .handle = TokenForPath(device_path),
                .side = *props.pairing_side,
                .rssi = props.rssi.value_or(-60),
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

        const auto hit = path_to_handle.find(device_path);
        if (hit == path_to_handle.end()) {
            return;
        }
        const auto lit = links.find(hit->second);
        if (lit == links.end()) {
            return;
        }
        auto link = lit->second;
        if (props.connected) {
            LOG_INFO(Input, "Joy-Con 2 BlueZ {} +{} ms Connected={}", link->Hand(),
                     link->ElapsedMs(), StateText(props.connected));
        }
        if (props.services_resolved) {
            LOG_INFO(Input, "Joy-Con 2 BlueZ {} +{} ms ServicesResolved={}", link->Hand(),
                     link->ElapsedMs(), StateText(props.services_resolved));
        }
        if (link->phase == LinkPhase::ResolvingServices) {
            if (props.connected == false) {
                SetupDisconnected(link);
            } else if (props.services_resolved == true) {
                link->next_probe = Clock::now();
            }
            return;
        }
        if (props.connected.has_value() && !*props.connected && link->phase == LinkPhase::Ready) {
            const std::string lost_handle = link->handle;
            if (!link->input_path.empty()) {
                char_path_to_link.erase(link->input_path);
            }
            if (!link->response_path.empty()) {
                char_path_to_link.erase(link->response_path);
            }
            links.erase(lost_handle);
            JoyCon2BleTransportCallbacks cb;
            {
                std::scoped_lock lock{cb_mutex};
                cb = callbacks;
            }
            if (cb.on_disconnected) {
                cb.on_disconnected(lost_handle, "Bluetooth connection lost.");
            }
        }
    }

    static DBusHandlerResult StaticDBusFilter(DBusConnection*, DBusMessage* msg, void* data) {
        return static_cast<BluezJoyCon2BleTransport*>(data)->HandleDBusMessage(msg);
    }

    DBusHandlerResult HandleDBusMessage(DBusMessage* msg) {
        if (dbus_message_is_signal(msg, DeviceIface, "Disconnected")) {
            const char* path = dbus_message_get_path(msg);
            const char* reason = nullptr;
            const char* message = nullptr;
            if (path && dbus_message_get_args(msg, nullptr, DBUS_TYPE_STRING, &reason,
                                             DBUS_TYPE_STRING, &message, DBUS_TYPE_INVALID)) {
                for (const auto& [handle, link] : links) {
                    if (link->device_path == path) {
                        LOG_INFO(Input, "Joy-Con 2 BlueZ {} +{} ms disconnect reason={}",
                                 link->Hand(), link->ElapsedMs(), DisconnectReason(reason));
                    }
                }
            }
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        }
        if (dbus_message_is_signal(msg, ObjectManagerIface, "InterfacesAdded")) {
            DBusMessageIter iter;
            if (dbus_message_iter_init(msg, &iter) &&
                dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_OBJECT_PATH) {
                const char* obj_path_c = nullptr;
                dbus_message_iter_get_basic(&iter, &obj_path_c);
                const std::string obj_path = obj_path_c ? obj_path_c : "";
                if (dbus_message_iter_next(&iter) &&
                    dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_ARRAY) {
                    InspectObjectInterfaces(obj_path, &iter);
                }
            }
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        }

        if (!dbus_message_is_signal(msg, PropertiesIface, "PropertiesChanged")) {
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        }

        const char* path_c = dbus_message_get_path(msg);
        if (!path_c) {
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        }
        const std::string obj_path{path_c};

        DBusMessageIter iter;
        if (!dbus_message_iter_init(msg, &iter) ||
            dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_STRING) {
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        }
        const char* iface_c = nullptr;
        dbus_message_iter_get_basic(&iter, &iface_c);
        const std::string_view iface = iface_c ? std::string_view{iface_c} : std::string_view{};
        if (!dbus_message_iter_next(&iter) ||
            dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) {
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        }

        if (iface == DeviceIface) {
            HandleDeviceProps(obj_path, ParseDeviceProperties(&iter));
        } else if (iface == GattCharIface) {
            const auto cit = char_path_to_link.find(obj_path);
            if (cit != char_path_to_link.end()) {
                DBusMessageIter entry;
                dbus_message_iter_recurse(&iter, &entry);
                while (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_DICT_ENTRY) {
                    DBusMessageIter kv;
                    dbus_message_iter_recurse(&entry, &kv);
                    if (dbus_message_iter_get_arg_type(&kv) == DBUS_TYPE_STRING) {
                        const char* key_c = nullptr;
                        dbus_message_iter_get_basic(&kv, &key_c);
                        if (key_c && std::string_view{key_c} == "Value" &&
                            dbus_message_iter_next(&kv) &&
                            dbus_message_iter_get_arg_type(&kv) == DBUS_TYPE_VARIANT) {
                            DBusMessageIter val;
                            dbus_message_iter_recurse(&kv, &val);
                            std::vector<u8> bytes;
                            if (ExtractFixedBytes(&val, bytes)) {
                                JoyCon2BleTransportCallbacks cb;
                                {
                                    std::scoped_lock lock{cb_mutex};
                                    cb = callbacks;
                                }
                                if (cit->second.second) {
                                    if (cb.on_input_report) {
                                        cb.on_input_report(cit->second.first, bytes);
                                    }
                                } else {
                                    if (cb.on_command_response) {
                                        cb.on_command_response(cit->second.first, bytes);
                                    }
                                }
                            }
                        }
                    }
                    dbus_message_iter_next(&entry);
                }
            }
        } else if (iface == AdapterIface && obj_path == adapter_path) {
            DBusMessageIter entry;
            dbus_message_iter_recurse(&iter, &entry);
            while (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_DICT_ENTRY) {
                DBusMessageIter kv;
                dbus_message_iter_recurse(&entry, &kv);
                const char* key_c = nullptr;
                dbus_message_iter_get_basic(&kv, &key_c);
                const std::string_view key{key_c ? key_c : ""};
                if ((key == "Powered" || key == "Discovering") && dbus_message_iter_next(&kv) &&
                    dbus_message_iter_get_arg_type(&kv) == DBUS_TYPE_VARIANT) {
                    DBusMessageIter val;
                    dbus_message_iter_recurse(&kv, &val);
                    if (dbus_message_iter_get_arg_type(&val) == DBUS_TYPE_BOOLEAN) {
                        dbus_bool_t flag = FALSE;
                        dbus_message_iter_get_basic(&val, &flag);
                        if (key == "Discovering") {
                            adapter_discovering = flag != FALSE;
                            LOG_INFO(Input, "Joy-Con 2 BlueZ own discovery={}, adapter Discovering={}",
                                     DiscoveryStatus(), StateText(adapter_discovering));
                        } else {
                            EmitAvailability(flag ? BluetoothAvailability::Ready
                                                  : BluetoothAvailability::PoweredOff,
                                             flag ? "" : "Bluetooth is turned off.");
                        }
                    }
                }
                dbus_message_iter_next(&entry);
            }
        }
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }

    void CheckServiceDiscovery() {
        const auto now = Clock::now();
        for (auto it = links.begin(); it != links.end();) {
            auto link = (it++)->second;
            if (link->phase != LinkPhase::ResolvingServices) {
                continue;
            }
            if (now >= link->deadline) {
                LOG_WARNING(Input, "Joy-Con 2 BlueZ {} +{} ms GATT timeout: {}; own discovery={}, "
                                   "adapter Discovering={}",
                            link->Hand(), link->ElapsedMs(), link->last_probe,
                            DiscoveryStatus(), StateText(adapter_discovering));
                links.erase(link->handle);
                DisconnectDevicePath(link->device_path);
                const auto* reason = link->resolved.value_or(false)
                                         ? "BlueZ did not expose all Joy-Con 2 controls."
                                         : "BlueZ did not finish discovering services.";
                EmitConnectFailed(link->handle, reason);
            } else if (now >= link->next_probe) {
                TryResolveAndSubscribe(link);
            }
        }
    }

    bool ChangeScanForSetup(ScanState change) {
        const auto* method = change == ScanState::Pausing ? "StopDiscovery" : "StartDiscovery";
        DBusMsgPtr msg{dbus_message_new_method_call(BluezService, adapter_path.c_str(),
                                                    AdapterIface, method)};
        if (!msg || !dbus_connection_send_with_reply(bus, msg.get(), &scan_change, 2500) ||
            !scan_change) {
            return false;
        }
        scan_state = change;
        return true;
    }

    void ScanResumeFailed() {
        scan_state = ScanState::Inactive;
        if (scanning) {
            scanning = false;
            EmitAvailability(BluetoothAvailability::Unavailable,
                             "BlueZ could not resume controller discovery.");
        }
    }

    void CheckScanForSetup() {
        if (scan_change) {
            if (!dbus_pending_call_get_completed(scan_change)) {
                return;
            }
            DBusMsgPtr reply{dbus_pending_call_steal_reply(scan_change)};
            dbus_pending_call_unref(scan_change);
            scan_change = nullptr;
            const bool ok =
                reply && dbus_message_get_type(reply.get()) == DBUS_MESSAGE_TYPE_METHOD_RETURN;
            const bool pausing = scan_state == ScanState::Pausing;
            LOG_INFO(Input, "Joy-Con 2 BlueZ {} own discovery: {}", pausing ? "pause" : "resume",
                     ok ? "success" : "failed");
            if (pausing) {
                scan_state = ok ? ScanState::Paused : ScanState::Active;
            } else if (ok) {
                scan_state = ScanState::Active;
            } else {
                ScanResumeFailed();
            }
            if (!scanning && scan_state == ScanState::Active) {
                StopScanOnWorker();
            }
            if (pausing && !ok) {
                StartWaitingLinks();
                return;
            }
        }

        const bool waiting = std::ranges::any_of(links, [](const auto& entry) {
            return entry.second->phase == LinkPhase::WaitingForScan;
        });
        if (waiting) {
            if (scan_state == ScanState::Active && ChangeScanForSetup(ScanState::Pausing)) {
                return;
            }
            StartWaitingLinks();
        }
        if (scan_state != ScanState::Paused) {
            return;
        }
        if (std::ranges::any_of(links, [](const auto& entry) {
                return entry.second->phase != LinkPhase::Ready;
            })) {
            return;
        }
        if (!scanning) {
            scan_state = ScanState::Inactive;
        } else if (!ChangeScanForSetup(ScanState::Resuming)) {
            ScanResumeFailed();
        }
    }

    void StartWaitingLinks() {
        for (auto it = links.begin(); it != links.end();) {
            auto link = (it++)->second;
            if (link->phase == LinkPhase::WaitingForScan && !BeginConnect(link)) {
                links.erase(link->handle);
                EmitConnectFailed(link->handle, "Could not start a Bluetooth connection.");
            }
        }
    }

    void WorkerLoop() {
        while (true) {
            std::deque<std::function<void()>> batch;
            {
                std::unique_lock lock{task_mutex};
                if (!bus && tasks.empty() && !stopping) {
                    task_cv.wait(lock, [&] { return stopping || !tasks.empty(); });
                }
                if (stopping) {
                    break;
                }
                batch.swap(tasks);
            }
            for (auto& fn : batch) {
                fn();
            }
            if (bus) {
                if (pause_scan) {
                    CheckScanForSetup();
                }
                if (!dbus_connection_read_write_dispatch(bus, 20)) {
                    CloseBus();
                } else {
                    CheckServiceDiscovery();
                }
            }
        }

        StopScanOnWorker();
        std::vector<std::string> active_handles;
        for (const auto& [handle, link] : links) {
            active_handles.push_back(handle);
        }
        for (const auto& handle : active_handles) {
            DisconnectOnWorker(handle);
        }
        CloseBus();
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

    void EmitConnectFailed(const std::string& handle, std::string reason) {
        JoyCon2BleTransportCallbacks cb;
        {
            std::scoped_lock lock{cb_mutex};
            cb = callbacks;
        }
        if (cb.on_connect_failed) {
            cb.on_connect_failed(handle, std::move(reason));
        }
    }

    std::mutex cb_mutex;
    JoyCon2BleTransportCallbacks callbacks;

    std::mutex task_mutex;
    std::condition_variable task_cv;
    bool stopping{false};
    std::deque<std::function<void()>> tasks;
    std::thread worker;

    // Accessed exclusively on worker thread:
    DBusConnection* bus{nullptr};
    std::string adapter_path;
    std::optional<bool> adapter_discovering;
    bool scanning{false};
    const bool pause_scan = [] {
        const char* value = std::getenv("LICHII_JOYCON2_BLUEZ_PAUSE_SCAN");
        return value && std::string_view{value} == "1";
    }();
    ScanState scan_state{ScanState::Inactive};
    DBusPendingCall* scan_change{};
    u64 next_token{0};
    std::unordered_map<std::string, std::string> path_to_handle;
    std::unordered_map<std::string, std::string> handle_to_path;
    std::unordered_map<std::string, std::shared_ptr<Link>> links;
    std::unordered_map<std::string, std::pair<std::string, bool>> char_path_to_link;
};

} // namespace

std::unique_ptr<JoyCon2BleTransport> CreateNativeJoyCon2BleTransport() {
    return std::make_unique<BluezJoyCon2BleTransport>();
}

} // namespace InputCommon
