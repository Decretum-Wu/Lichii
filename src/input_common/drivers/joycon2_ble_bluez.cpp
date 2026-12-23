// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// BlueZ owns advertisement discovery only. Each confirmed hand owns one Linux ATT socket.

#include <algorithm>
#include <array>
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
#include <sys/eventfd.h>
#include <unistd.h>

#include <fmt/format.h>

#include "common/logging.h"
#include "input_common/drivers/joycon2_ble_att.h"
#include "input_common/drivers/joycon2_ble_transport.h"

namespace InputCommon {

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char* BluezService = "org.bluez";
constexpr const char* ObjectManagerIface = "org.freedesktop.DBus.ObjectManager";
constexpr const char* PropertiesIface = "org.freedesktop.DBus.Properties";
constexpr const char* AdapterIface = "org.bluez.Adapter1";
constexpr const char* DeviceIface = "org.bluez.Device1";
const char* StateText(std::optional<bool> value) {
    return !value ? "unknown" : *value ? "yes" : "no";
}

struct DBusMsgDeleter {
    void operator()(DBusMessage* msg) const noexcept {
        if (msg) {
            dbus_message_unref(msg);
        }
    }
};
using DBusMsgPtr = std::unique_ptr<DBusMessage, DBusMsgDeleter>;

BluetoothAvailability ClassifyDBusError(const DBusError& err, std::string& detail_out) {
    const std::string_view name = err.name ? std::string_view{err.name} : std::string_view{};
    if (name == "org.freedesktop.DBus.Error.AccessDenied" ||
        name == "org.bluez.Error.NotAuthorized" || name == "org.bluez.Error.NotPermitted") {
        detail_out = "Bluetooth access was denied by D-Bus/BlueZ policy or sandbox permissions.";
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
    detail_out = "The BlueZ Bluetooth service is unavailable.";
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
    std::string address;
    std::string address_type;
    bool unavailable{};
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
                } else if ((key == "Address" || key == "AddressType") &&
                           val_type == DBUS_TYPE_STRING) {
                    const char* text = nullptr;
                    dbus_message_iter_get_basic(&val, &text);
                    (key == "Address" ? result.address : result.address_type) = text;
                } else if ((key == "Blocked" || key == "Paired" || key == "Bonded") &&
                           val_type == DBUS_TYPE_BOOLEAN) {
                    dbus_bool_t flag = FALSE;
                    dbus_message_iter_get_basic(&val, &flag);
                    result.unavailable |= flag != FALSE;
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

class BluezJoyCon2BleTransport final : public JoyCon2BleTransport {
public:
    BluezJoyCon2BleTransport() {
        dbus_threads_init_default();
        wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        worker = std::thread([this] { WorkerLoop(); });
    }

    ~BluezJoyCon2BleTransport() override {
        {
            std::scoped_lock lock{task_mutex};
            stopping = true;
        }
        WakeWorker();
        if (worker.joinable()) {
            worker.join();
        }
        if (wake_fd >= 0) {
            close(wake_fd);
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

    void WriteRumble(const std::string& handle, std::span<const u8> data) override {
        Enqueue([this, handle, payload = std::vector<u8>(data.begin(), data.end())] {
            if (const auto it = links.find(handle); it != links.end()) {
                it->second->att.WriteRumble(payload);
            }
        });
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
        ~Link() {
            if (device_check) {
                dbus_pending_call_cancel(device_check);
                dbus_pending_call_unref(device_check);
            }
        }

        std::string handle;
        std::string device_path;
        DBusPendingCall* device_check{};
        Switch2::JoyCon2Side side{Switch2::JoyCon2Side::Left};
        JoyCon2Att att;
        Clock::time_point started{Clock::now()};
        bool received_input{};
        bool received_reply{};

        const char* Hand() const {
            return side == Switch2::JoyCon2Side::Left ? "left" : "right";
        }

        auto ElapsedMs() const {
            return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started)
                .count();
        }
    };

    void WakeWorker() {
        task_cv.notify_all();
        const u64 one = 1;
        [[maybe_unused]] const auto written = write(wake_fd, &one, sizeof(one));
    }

    void Enqueue(std::function<void()> fn) {
        {
            std::scoped_lock lock{task_mutex};
            if (stopping) {
                return;
            }
            tasks.push_back(std::move(fn));
        }
        WakeWorker();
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
            bus, "type='signal',sender='org.bluez',interface='org.freedesktop.DBus.ObjectManager'",
            &err);
        dbus_error_free(&err);
        dbus_bus_add_match(
            bus,
            "type='signal',sender='org.bluez',interface='org.freedesktop.DBus.Properties',"
            "member='PropertiesChanged'",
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
                        const std::function<void(DBusMessageIter*)>& build_args, DBusError& err,
                        int timeout_ms = 2500) {
        DBusMsgPtr msg{dbus_message_new_method_call(BluezService, path, iface, method)};
        if (!msg) {
            return nullptr;
        }
        if (build_args) {
            DBusMessageIter iter;
            dbus_message_iter_init_append(msg.get(), &iter);
            build_args(&iter);
        }
        return DBusMsgPtr{
            dbus_connection_send_with_reply_and_block(bus, msg.get(), timeout_ms, &err)};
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
        adapter_address.clear();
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
                                    std::string address;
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
                                            if (key == "Address" && dbus_message_iter_next(&pkv) &&
                                                dbus_message_iter_get_arg_type(&pkv) ==
                                                    DBUS_TYPE_VARIANT) {
                                                DBusMessageIter value;
                                                dbus_message_iter_recurse(&pkv, &value);
                                                if (dbus_message_iter_get_arg_type(&value) ==
                                                    DBUS_TYPE_STRING) {
                                                    const char* text = nullptr;
                                                    dbus_message_iter_get_basic(&value, &text);
                                                    address = text;
                                                }
                                            } else if ((key == "Powered" || key == "Discovering") &&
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
                                        adapter_address = std::move(address);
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
        LOG_INFO(Input, "Joy-Con 2 BlueZ search: own discovery={}, adapter Discovering={}",
                 DiscoveryStatus(), StateText(adapter_discovering));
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
                    InspectObjectInterfaces(obj_path, &okv, true);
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
        if (path_it == handle_to_path.end() || links.contains(handle) || links.size() >= 2 ||
            std::ranges::any_of(links,
                                [side](const auto& entry) { return entry.second->side == side; })) {
            return false;
        }
        auto link = std::make_shared<Link>();
        link->handle = handle;
        link->device_path = path_it->second;
        link->side = side;
        links.emplace(handle, link);
        return true;
    }

    std::string BeginConnect(Link& link) {
        if (!bus || !link.device_path.starts_with(adapter_path + "/") || adapter_address.empty()) {
            return "The selected Bluetooth adapter is no longer available.";
        }
        if (!link.device_check) {
            DBusMsgPtr request{dbus_message_new_method_call(BluezService, link.device_path.c_str(),
                                                            PropertiesIface, "GetAll")};
            if (!request ||
                !dbus_message_append_args(request.get(), DBUS_TYPE_STRING, &DeviceIface,
                                          DBUS_TYPE_INVALID) ||
                !dbus_connection_send_with_reply(bus, request.get(), &link.device_check, 1500) ||
                !link.device_check) {
                return "Could not check the selected Bluetooth device.";
            }
            return {};
        }
        if (!dbus_pending_call_get_completed(link.device_check)) {
            return {};
        }
        DBusMsgPtr reply{dbus_pending_call_steal_reply(link.device_check)};
        dbus_pending_call_unref(link.device_check);
        link.device_check = nullptr;
        DBusMessageIter iter;
        if (reply && (dbus_message_is_error(reply.get(), DBUS_ERROR_ACCESS_DENIED) ||
                      dbus_message_is_error(reply.get(), "org.bluez.Error.NotAuthorized"))) {
            return "BlueZ denied access to the selected device.";
        }
        if (!reply || dbus_message_get_type(reply.get()) != DBUS_MESSAGE_TYPE_METHOD_RETURN ||
            !dbus_message_iter_init(reply.get(), &iter)) {
            return "Joy-Con 2 is no longer available. Search again.";
        }
        const auto device = ParseDeviceProperties(&iter);
        if (device.connected == true || device.unavailable) {
            return "Joy-Con 2 is already connected, paired or blocked by the system.";
        }
        if (!device.connected || device.pairing_side != link.side) {
            return "The selected Joy-Con 2 is no longer advertising for pairing.";
        }
        link.started = Clock::now();
        link.att.Open(adapter_address, device.address, device.address_type);
        if (link.att.Error().empty()) {
            LOG_INFO(Input, "Joy-Con 2 ATT {} +0 ms connect", link.Hand());
        }
        return link.att.Error();
    }

    void DisconnectOnWorker(const std::string& handle) {
        links.erase(handle);
    }

    bool WriteCommandOnWorker(const std::string& handle, std::span<const u8> payload) {
        const auto it = links.find(handle);
        return it != links.end() && it->second->att.WriteCommand(payload);
    }

    void InspectObjectInterfaces(const std::string& obj_path, DBusMessageIter* ifaces_dict,
                                 bool remembered = false) {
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
                    HandleDeviceProps(obj_path, ParseDeviceProperties(&ikv), remembered);
                }
            }
            dbus_message_iter_next(&iface_entry);
        }
    }

    void HandleDeviceProps(const std::string& device_path, const DeviceProps& props,
                           bool remembered = false) {
        if (scanning && props.pairing_side && device_path.starts_with(adapter_path + "/")) {
            JoyCon2BleCandidate candidate{
                .handle = TokenForPath(device_path),
                .side = *props.pairing_side,
                .rssi = props.rssi.value_or(-60),
                .remembered = remembered,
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
    }

    static DBusHandlerResult StaticDBusFilter(DBusConnection*, DBusMessage* msg, void* data) {
        return static_cast<BluezJoyCon2BleTransport*>(data)->HandleDBusMessage(msg);
    }

    DBusHandlerResult HandleDBusMessage(DBusMessage* msg) {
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
                            LOG_INFO(Input,
                                     "Joy-Con 2 BlueZ own discovery={}, adapter Discovering={}",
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

    void FailLink(const std::shared_ptr<Link>& link, std::string message) {
        LOG_WARNING(Input, "Joy-Con 2 ATT {} +{} ms {}: {}", link->Hand(), link->ElapsedMs(),
                    link->att.StageName(), message);
        links.erase(link->handle);
        if (link->att.CurrentStage() != JoyCon2Att::Stage::Ready) {
            EmitConnectFailed(link->handle, std::move(message));
            return;
        }
        JoyCon2BleTransportCallbacks cb;
        {
            std::scoped_lock lock{cb_mutex};
            cb = callbacks;
        }
        if (cb.on_disconnected) {
            cb.on_disconnected(link->handle, std::move(message));
        }
    }

    void DispatchAtt(const std::shared_ptr<Link>& link, short events) {
        auto& att = link->att;
        const auto before = att.CurrentStage();
        const auto event = att.Update(events);
        if (!att.Error().empty()) {
            FailLink(link, att.Error());
            return;
        }
        if (before != att.CurrentStage()) {
            LOG_INFO(Input, "Joy-Con 2 ATT {} +{} ms {}", link->Hand(), link->ElapsedMs(),
                     att.StageName());
        }
        if (event == JoyCon2Att::Event::None) {
            return;
        }
        JoyCon2BleTransportCallbacks cb;
        {
            std::scoped_lock lock{cb_mutex};
            cb = callbacks;
        }
        if (event == JoyCon2Att::Event::Connected) {
            LOG_INFO(Input, "Joy-Con 2 ATT {} report rate {}", link->Hand(), att.ReportRateState());
            if (cb.on_connected) {
                cb.on_connected(link->handle, link->side);
            }
            return;
        }
        const bool input = event == JoyCon2Att::Event::Input;
        bool& seen = input ? link->received_input : link->received_reply;
        if (!seen) {
            seen = true;
            LOG_INFO(Input, "Joy-Con 2 ATT {} +{} ms first {}", link->Hand(), link->ElapsedMs(),
                     input ? "input" : "reply");
        }
        auto& callback = input ? cb.on_input_report : cb.on_command_response;
        if (callback) {
            callback(link->handle, att.Payload());
        }
    }

    void PollLinks() {
        std::array<pollfd, 4> fds{};
        std::array<std::shared_ptr<Link>, 2> active{};
        size_t count = 0;
        for (const auto& [_, link] : links) {
            active[count] = link;
            fds[count++] = link->att.PollFd();
        }
        int bus_fd = -1;
        if (bus) {
            dbus_connection_get_unix_fd(bus, &bus_fd);
        }
        fds[count] = {bus_fd, POLLIN, 0};
        const bool queued =
            bus && dbus_connection_get_dispatch_status(bus) == DBUS_DISPATCH_DATA_REMAINS;
        fds[count + 1] = {wake_fd, POLLIN, 0};
        poll(fds.data(), count + 2, queued ? 0 : 20);
        if (fds[count + 1].revents & POLLIN) {
            u64 wakes = 0;
            [[maybe_unused]] const auto drained = read(wake_fd, &wakes, sizeof(wakes));
        }
        for (size_t i = 0; i < count; ++i) {
            DispatchAtt(active[i], fds[i].revents);
        }
        if (bus && !dbus_connection_read_write_dispatch(bus, 0)) {
            CloseBus();
        }
    }

    bool ChangeScanForSetup(ScanState change) {
        const auto* method = change == ScanState::Pausing ? "StopDiscovery" : "StartDiscovery";
        DBusMsgPtr msg{
            dbus_message_new_method_call(BluezService, adapter_path.c_str(), AdapterIface, method)};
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
                FailWaitingLinks();
                return;
            }
        }

        const bool waiting = std::ranges::any_of(links, [](const auto& entry) {
            return entry.second->att.CurrentStage() == JoyCon2Att::Stage::Waiting;
        });
        if (waiting) {
            if (scan_state == ScanState::Active) {
                if (!ChangeScanForSetup(ScanState::Pausing)) {
                    FailWaitingLinks();
                }
                return;
            }
            StartWaitingLinks();
        }
        if (scan_state != ScanState::Paused) {
            return;
        }
        if (std::ranges::any_of(links, [](const auto& entry) {
                const auto stage = entry.second->att.CurrentStage();
                return stage == JoyCon2Att::Stage::Waiting ||
                       stage == JoyCon2Att::Stage::Connecting;
            })) {
            return;
        }
        if (!scanning) {
            scan_state = ScanState::Inactive;
        } else if (!ChangeScanForSetup(ScanState::Resuming)) {
            ScanResumeFailed();
        }
    }

    void FailWaitingLinks() {
        for (auto it = links.begin(); it != links.end();) {
            auto link = (it++)->second;
            if (link->att.CurrentStage() == JoyCon2Att::Stage::Waiting) {
                FailLink(link, "BlueZ could not release this app's Bluetooth search.");
            }
        }
    }

    void StartWaitingLinks() {
        for (auto it = links.begin(); it != links.end();) {
            auto link = (it++)->second;
            if (link->att.CurrentStage() == JoyCon2Att::Stage::Waiting) {
                auto error = BeginConnect(*link);
                if (!error.empty()) {
                    FailLink(link, std::move(error));
                }
            }
        }
    }

    void WorkerLoop() {
        while (true) {
            std::deque<std::function<void()>> batch;
            {
                std::unique_lock lock{task_mutex};
                if (!bus && links.empty() && tasks.empty() && !stopping) {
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
            CheckScanForSetup();
            PollLinks();
        }

        StopScanOnWorker();
        links.clear();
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
    int wake_fd{-1};

    // Accessed exclusively on worker thread:
    DBusConnection* bus{nullptr};
    std::string adapter_path;
    std::optional<bool> adapter_discovering;
    bool scanning{false};
    std::string adapter_address;
    ScanState scan_state{ScanState::Inactive};
    DBusPendingCall* scan_change{};
    u64 next_token{0};
    std::unordered_map<std::string, std::string> path_to_handle;
    std::unordered_map<std::string, std::string> handle_to_path;
    std::unordered_map<std::string, std::shared_ptr<Link>> links;
};

} // namespace

std::unique_ptr<JoyCon2BleTransport> CreateNativeJoyCon2BleTransport() {
    return std::make_unique<BluezJoyCon2BleTransport>();
}

} // namespace InputCommon
