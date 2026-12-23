// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Direct Joy-Con 2 Bluetooth LE transport for macOS via CoreBluetooth (CBCentralManager).
// Runs on a dedicated serial dispatch queue off the Qt GUI thread and lazily instantiates
// CBCentralManager on user interaction so launching Lichii does not trigger an unsolicited
// Bluetooth permission prompt.

#import <AppKit/AppKit.h>
#import <CoreBluetooth/CoreBluetooth.h>
#import <Foundation/Foundation.h>

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>

#include "common/logging.h"
#include "input_common/drivers/joycon2_ble_transport.h"

namespace InputCommon {
class CoreBluetoothJoyCon2BleTransport;
}

@interface LichiiJoyCon2Link : NSObject
@property(nonatomic, copy) NSString* handle;
@property(nonatomic, strong) CBPeripheral* peripheral;
@property(nonatomic, assign) InputCommon::Switch2::JoyCon2Side side;
@property(nonatomic, strong) CBCharacteristic* inputChar;
@property(nonatomic, strong) CBCharacteristic* commandChar;
@property(nonatomic, strong) CBCharacteristic* responseChar;
@property(nonatomic, strong) CBCharacteristic* rumbleChar;
@property(nonatomic, assign) BOOL descriptorsRequested;
@property(nonatomic, assign) BOOL inputNotifying;
@property(nonatomic, assign) BOOL responseNotifying;
@property(nonatomic, assign) BOOL readyEmitted;
@end

@implementation LichiiJoyCon2Link
@end

@interface LichiiJoyCon2CentralDelegate : NSObject <CBCentralManagerDelegate, CBPeripheralDelegate>
- (instancetype)initWithOwner:(InputCommon::CoreBluetoothJoyCon2BleTransport*)owner;
- (void)invalidateOwner;
@end

namespace InputCommon {

namespace {

BluetoothAvailability MapCentralState(CBManagerState state, std::string& detail_out) {
    switch (state) {
    case CBManagerStatePoweredOn:
        detail_out.clear();
        return BluetoothAvailability::Ready;
    case CBManagerStatePoweredOff:
        detail_out = "Bluetooth is turned off in macOS System Settings.";
        return BluetoothAvailability::PoweredOff;
    case CBManagerStateUnauthorized:
        detail_out =
            "macOS denied Bluetooth access to Lichii. Allow Lichii under Privacy & Security > "
            "Bluetooth.";
        return BluetoothAvailability::PermissionDenied;
    case CBManagerStateUnsupported:
        detail_out = "Bluetooth Low Energy is not supported on this Mac.";
        return BluetoothAvailability::Unavailable;
    case CBManagerStateResetting:
    case CBManagerStateUnknown:
    default:
        detail_out = "Checking macOS Bluetooth status.";
        return BluetoothAvailability::Unknown;
    }
}

CBUUID* InputReportCBUUID() {
    static CBUUID* uuid =
        [CBUUID UUIDWithString:[NSString stringWithUTF8String:Switch2::InputReportUuidStr]];
    return uuid;
}

CBUUID* CommandCBUUID() {
    static CBUUID* uuid =
        [CBUUID UUIDWithString:[NSString stringWithUTF8String:Switch2::CommandUuidStr]];
    return uuid;
}

CBUUID* CommandResponseCBUUID() {
    static CBUUID* uuid =
        [CBUUID UUIDWithString:[NSString stringWithUTF8String:Switch2::CommandResponseUuidStr]];
    return uuid;
}

bool IsRumbleCBUUID(CBUUID* uuid) {
    static CBUUID* left =
        [CBUUID UUIDWithString:[NSString stringWithUTF8String:Switch2::VibrationJoyConLUuidStr]];
    static CBUUID* right =
        [CBUUID UUIDWithString:[NSString stringWithUTF8String:Switch2::VibrationJoyConRUuidStr]];
    return [uuid isEqual:left] || [uuid isEqual:right];
}

CBUUID* ReportRateCBUUID() {
    static CBUUID* uuid =
        [CBUUID UUIDWithString:[NSString stringWithUTF8String:Switch2::ReportRateUuidStr]];
    return uuid;
}

} // namespace

class CoreBluetoothJoyCon2BleTransport final : public JoyCon2BleTransport {
public:
    CoreBluetoothJoyCon2BleTransport() {
        queue = dispatch_queue_create("io.github.zortos293.lichii.joycon2ble", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_set_specific(queue, QueueSpecificKey(), this, nullptr);
        peripherals_by_handle = [NSMutableDictionary new];
        handle_by_uuid = [NSMutableDictionary new];
        links_by_uuid = [NSMutableDictionary new];
        delegate = [[LichiiJoyCon2CentralDelegate alloc] initWithOwner:this];
    }

    ~CoreBluetoothJoyCon2BleTransport() override {
        [delegate invalidateOwner];
        RunOnQueueSync([this]() {
            scanning = false;
            if (central) {
                [central stopScan];
                for (NSString* key in [links_by_uuid allKeys]) {
                    LichiiJoyCon2Link* link = links_by_uuid[key];
                    if (link.peripheral) {
                        link.peripheral.delegate = nil;
                        [central cancelPeripheralConnection:link.peripheral];
                    }
                }
            }
            [links_by_uuid removeAllObjects];
            [peripherals_by_handle removeAllObjects];
            [handle_by_uuid removeAllObjects];
            central.delegate = nil;
            central = nil;
        });
    }

    void SetCallbacks(JoyCon2BleTransportCallbacks callbacks_) override {
        std::scoped_lock lock{cb_mutex};
        callbacks = std::move(callbacks_);
    }

    BluetoothAvailability CheckAvailability() override {
        EnsureCentralCreated();
        std::unique_lock lock{state_mutex};
        if (availability == BluetoothAvailability::Unknown) {
            state_cv.wait_for(lock, std::chrono::milliseconds{1500},
                              [&] { return availability != BluetoothAvailability::Unknown; });
        }
        const auto avail = availability;
        const auto detail = availability_detail;
        lock.unlock();
        EmitAvailability(avail, detail);
        return avail;
    }

    bool StartScan() override {
        const auto avail = CheckAvailability();
        if (avail != BluetoothAvailability::Ready) {
            return false;
        }
        dispatch_async(queue, ^{
            if (!central || central.state != CBManagerStatePoweredOn) {
                return;
            }
            scanning = true;
            [central scanForPeripheralsWithServices:nil
                                            options:@{
                                                CBCentralManagerScanOptionAllowDuplicatesKey : @YES,
                                            }];
        });
        return true;
    }

    void StopScan() override {
        dispatch_async(queue, ^{
            scanning = false;
            if (central && central.state == CBManagerStatePoweredOn) {
                [central stopScan];
            }
        });
    }

    bool Connect(const std::string& handle, Switch2::JoyCon2Side side) override {
        EnsureCentralCreated();
        bool started = false;
        NSString* ns_handle = [NSString stringWithUTF8String:handle.c_str()];
        RunOnQueueSync([&]() {
            if (!central || central.state != CBManagerStatePoweredOn) {
                return;
            }
            CBPeripheral* peripheral = peripherals_by_handle[ns_handle];
            if (!peripheral) {
                return;
            }
            NSString* uuid_key = peripheral.identifier.UUIDString;
            if (links_by_uuid[uuid_key]) {
                return;
            }
            LichiiJoyCon2Link* link = [LichiiJoyCon2Link new];
            link.handle = ns_handle;
            link.peripheral = peripheral;
            link.side = side;
            peripheral.delegate = delegate;
            links_by_uuid[uuid_key] = link;
            [central connectPeripheral:peripheral options:nil];
            started = true;
        });
        return started;
    }

    void Disconnect(const std::string& handle) override {
        NSString* ns_handle = [NSString stringWithUTF8String:handle.c_str()];
        dispatch_async(queue, ^{
            CBPeripheral* peripheral = peripherals_by_handle[ns_handle];
            if (!peripheral) {
                return;
            }
            NSString* uuid_key = peripheral.identifier.UUIDString;
            [links_by_uuid removeObjectForKey:uuid_key];
            peripheral.delegate = nil;
            if (central) {
                [central cancelPeripheralConnection:peripheral];
            }
        });
    }

    bool WriteCommand(const std::string& handle, std::span<const u8> data) override {
        if (data.empty()) {
            return false;
        }
        NSString* ns_handle = [NSString stringWithUTF8String:handle.c_str()];
        NSData* payload = [NSData dataWithBytes:data.data() length:data.size()];
        bool ok = false;
        RunOnQueueSync([&]() {
            CBPeripheral* peripheral = peripherals_by_handle[ns_handle];
            if (!peripheral) {
                return;
            }
            LichiiJoyCon2Link* link = links_by_uuid[peripheral.identifier.UUIDString];
            if (!link || !link.commandChar || !link.readyEmitted) {
                return;
            }
            const CBCharacteristicWriteType write_type =
                (link.commandChar.properties & CBCharacteristicPropertyWriteWithoutResponse) != 0
                    ? CBCharacteristicWriteWithoutResponse
                    : CBCharacteristicWriteWithResponse;
            [peripheral writeValue:payload forCharacteristic:link.commandChar type:write_type];
            ok = true;
        });
        return ok;
    }

    void WriteRumble(const std::string& handle, std::span<const u8> data) override {
        NSString* ns_handle = [NSString stringWithUTF8String:handle.c_str()];
        NSData* payload = [NSData dataWithBytes:data.data() length:data.size()];
        RunOnQueueSync([&]() {
            CBPeripheral* peripheral = peripherals_by_handle[ns_handle];
            LichiiJoyCon2Link* link =
                peripheral ? links_by_uuid[peripheral.identifier.UUIDString] : nil;
            if (link.rumbleChar && link.readyEmitted && peripheral.canSendWriteWithoutResponse) {
                [peripheral writeValue:payload
                     forCharacteristic:link.rumbleChar
                                  type:CBCharacteristicWriteWithoutResponse];
            }
        });
    }

    bool OpenOsBluetoothSettings() override {
        @autoreleasepool {
            NSURL* url =
                [NSURL URLWithString:@"x-apple.systempreferences:com.apple.BluetoothSettings"];
            if (!url) {
                return false;
            }
            return [[NSWorkspace sharedWorkspace] openURL:url] == YES;
        }
    }

    std::string PlatformName() const override {
        return "macOS";
    }

    // Callbacks invoked on the serial dispatch queue by LichiiJoyCon2CentralDelegate:
    void HandleCentralState(CBManagerState state) {
        std::string detail;
        const auto avail = MapCentralState(state, detail);
        {
            std::scoped_lock lock{state_mutex};
            availability = avail;
            availability_detail = detail;
        }
        state_cv.notify_all();
        EmitAvailability(avail, std::move(detail));
    }

    void HandleDiscoveredPeripheral(CBPeripheral* peripheral,
                                    NSDictionary<NSString*, id>* advertisement_data,
                                    NSNumber* rssi) {
        if (!scanning || !peripheral) {
            return;
        }
        NSData* mfg_data = advertisement_data[CBAdvertisementDataManufacturerDataKey];
        if (![mfg_data isKindOfClass:[NSData class]] || mfg_data.length < 18) {
            return;
        }
        const auto parsed = Switch2::ParseBleManufacturerData(
            {static_cast<const u8*>(mfg_data.bytes), static_cast<std::size_t>(mfg_data.length)});
        if (!parsed || !parsed->is_pairing_offer) {
            return;
        }
        const auto side = Switch2::JoyCon2SideFromProductId(parsed->product_id);
        if (!side) {
            return;
        }
        NSString* uuid_key = peripheral.identifier.UUIDString;
        NSString* handle_ns = handle_by_uuid[uuid_key];
        if (!handle_ns) {
            const std::string token = fmt::format("cb-{}", ++next_token);
            handle_ns = [NSString stringWithUTF8String:token.c_str()];
            handle_by_uuid[uuid_key] = handle_ns;
        }
        peripherals_by_handle[handle_ns] = peripheral;

        JoyCon2BleCandidate candidate{
            .handle = std::string{handle_ns.UTF8String},
            .side = *side,
            .rssi = static_cast<s16>(rssi ? rssi.shortValue : -60),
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

    void HandleDidConnect(CBPeripheral* peripheral) {
        LichiiJoyCon2Link* link = links_by_uuid[peripheral.identifier.UUIDString];
        if (!link) {
            return;
        }
        [peripheral discoverServices:nil];
    }

    void HandleDidFailToConnect(CBPeripheral* peripheral, NSError* error) {
        NSString* uuid_key = peripheral.identifier.UUIDString;
        LichiiJoyCon2Link* link = links_by_uuid[uuid_key];
        if (!link) {
            return;
        }
        const std::string handle{link.handle.UTF8String};
        [links_by_uuid removeObjectForKey:uuid_key];
        peripheral.delegate = nil;
        const std::string reason =
            error && error.localizedDescription ? std::string{error.localizedDescription.UTF8String}
                                                : "Could not connect to the Joy-Con 2.";
        JoyCon2BleTransportCallbacks cb;
        {
            std::scoped_lock lock{cb_mutex};
            cb = callbacks;
        }
        if (cb.on_connect_failed) {
            cb.on_connect_failed(handle, reason);
        }
    }

    void HandleDidDisconnect(CBPeripheral* peripheral, NSError* error) {
        NSString* uuid_key = peripheral.identifier.UUIDString;
        LichiiJoyCon2Link* link = links_by_uuid[uuid_key];
        if (!link) {
            return;
        }
        const std::string handle{link.handle.UTF8String};
        const bool was_ready = link.readyEmitted == YES;
        [links_by_uuid removeObjectForKey:uuid_key];
        peripheral.delegate = nil;
        const std::string reason =
            error && error.localizedDescription ? std::string{error.localizedDescription.UTF8String}
                                                : "Bluetooth connection lost.";
        JoyCon2BleTransportCallbacks cb;
        {
            std::scoped_lock lock{cb_mutex};
            cb = callbacks;
        }
        if (was_ready) {
            if (cb.on_disconnected) {
                cb.on_disconnected(handle, reason);
            }
        } else if (cb.on_connect_failed) {
            cb.on_connect_failed(handle, reason);
        }
    }

    void HandleDidDiscoverServices(CBPeripheral* peripheral, NSError* error) {
        LichiiJoyCon2Link* link = links_by_uuid[peripheral.identifier.UUIDString];
        if (!link) {
            return;
        }
        if (error) {
            FailLink(link, error.localizedDescription.UTF8String);
            return;
        }
        for (CBService* service in peripheral.services) {
            [peripheral discoverCharacteristics:nil forService:service];
        }
    }

    void HandleDidDiscoverCharacteristics(CBPeripheral* peripheral, CBService* service,
                                          NSError* error) {
        LichiiJoyCon2Link* link = links_by_uuid[peripheral.identifier.UUIDString];
        if (!link) {
            return;
        }
        if (error) {
            FailLink(link, error.localizedDescription.UTF8String);
            return;
        }
        for (CBCharacteristic* ch in service.characteristics) {
            if ([ch.UUID isEqual:InputReportCBUUID()]) {
                link.inputChar = ch;
            } else if ([ch.UUID isEqual:CommandCBUUID()]) {
                link.commandChar = ch;
            } else if ([ch.UUID isEqual:CommandResponseCBUUID()]) {
                link.responseChar = ch;
            } else if (IsRumbleCBUUID(ch.UUID)) {
                link.rumbleChar = ch;
            }
        }
        if (link.inputChar && link.commandChar && link.responseChar) {
            if (!link.responseNotifying) {
                [peripheral setNotifyValue:YES forCharacteristic:link.responseChar];
            }
            if (!link.descriptorsRequested) {
                link.descriptorsRequested = YES;
                [peripheral discoverDescriptorsForCharacteristic:link.inputChar];
            }
        }
    }

    void HandleDidDiscoverDescriptors(CBPeripheral* peripheral, CBCharacteristic* ch) {
        LichiiJoyCon2Link* link = links_by_uuid[peripheral.identifier.UUIDString];
        if (!link || ![ch.UUID isEqual:InputReportCBUUID()]) {
            return;
        }
        bool found = false;
        for (CBDescriptor* descriptor in ch.descriptors) {
            if ([descriptor.UUID isEqual:ReportRateCBUUID()]) {
                [peripheral writeValue:[NSData dataWithBytes:Switch2::ReportRateValue.data()
                                                      length:Switch2::ReportRateValue.size()]
                         forDescriptor:descriptor];
                found = true;
            }
        }
        LOG_INFO(Input, "Joy-Con 2 {} report rate {}",
                 link.side == Switch2::JoyCon2Side::Left ? "left" : "right",
                 found ? "requested" : "missing");
        [peripheral setNotifyValue:YES forCharacteristic:ch];
    }

    void HandleDidUpdateNotificationState(CBPeripheral* peripheral, CBCharacteristic* ch,
                                          NSError* error) {
        LichiiJoyCon2Link* link = links_by_uuid[peripheral.identifier.UUIDString];
        if (!link) {
            return;
        }
        if (error) {
            FailLink(link, error.localizedDescription.UTF8String);
            return;
        }
        if ([ch.UUID isEqual:InputReportCBUUID()]) {
            link.inputNotifying = ch.isNotifying;
        } else if ([ch.UUID isEqual:CommandResponseCBUUID()]) {
            link.responseNotifying = ch.isNotifying;
        }
        if (link.inputNotifying && link.responseNotifying && !link.readyEmitted) {
            link.readyEmitted = YES;
            const std::string handle{link.handle.UTF8String};
            const auto side = link.side;
            JoyCon2BleTransportCallbacks cb;
            {
                std::scoped_lock lock{cb_mutex};
                cb = callbacks;
            }
            if (cb.on_connected) {
                cb.on_connected(handle, side);
            }
        }
    }

    void HandleDidUpdateValue(CBPeripheral* peripheral, CBCharacteristic* ch, NSError* error) {
        if (error || !ch.value || ch.value.length == 0) {
            return;
        }
        LichiiJoyCon2Link* link = links_by_uuid[peripheral.identifier.UUIDString];
        if (!link) {
            return;
        }
        const std::string handle{link.handle.UTF8String};
        const std::span<const u8> bytes{static_cast<const u8*>(ch.value.bytes),
                                        static_cast<std::size_t>(ch.value.length)};
        JoyCon2BleTransportCallbacks cb;
        {
            std::scoped_lock lock{cb_mutex};
            cb = callbacks;
        }
        if ([ch.UUID isEqual:InputReportCBUUID()]) {
            if (cb.on_input_report) {
                cb.on_input_report(handle, bytes);
            }
        } else if ([ch.UUID isEqual:CommandResponseCBUUID()]) {
            if (cb.on_command_response) {
                cb.on_command_response(handle, bytes);
            }
        }
    }

private:
    static const void* QueueSpecificKey() {
        static const int key = 0;
        return &key;
    }

    bool IsOnTransportQueue() const {
        return dispatch_get_specific(QueueSpecificKey()) == this;
    }

    template <typename Fn>
    void RunOnQueueSync(Fn&& fn) {
        if (IsOnTransportQueue()) {
            fn();
            return;
        }
        dispatch_sync(queue, ^{
            fn();
        });
    }

    void EnsureCentralCreated() {
        RunOnQueueSync([this]() {
            if (!central) {
                central = [[CBCentralManager alloc]
                    initWithDelegate:delegate
                               queue:queue
                             options:@{
                                 CBCentralManagerOptionShowPowerAlertKey : @NO,
                             }];
            }
        });
    }

    void FailLink(LichiiJoyCon2Link* link, const char* reason_c) {
        const std::string handle{link.handle.UTF8String};
        const std::string reason = reason_c ? std::string{reason_c} : "GATT setup failed.";
        NSString* uuid_key = link.peripheral.identifier.UUIDString;
        [links_by_uuid removeObjectForKey:uuid_key];
        link.peripheral.delegate = nil;
        if (central && link.peripheral) {
            [central cancelPeripheralConnection:link.peripheral];
        }
        JoyCon2BleTransportCallbacks cb;
        {
            std::scoped_lock lock{cb_mutex};
            cb = callbacks;
        }
        if (cb.on_connect_failed) {
            cb.on_connect_failed(handle, reason);
        }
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

    std::mutex state_mutex;
    std::condition_variable state_cv;
    BluetoothAvailability availability{BluetoothAvailability::Unknown};
    std::string availability_detail;

    dispatch_queue_t queue{nullptr};
    CBCentralManager* central{nullptr};
    LichiiJoyCon2CentralDelegate* delegate{nullptr};
    NSMutableDictionary<NSString*, CBPeripheral*>* peripherals_by_handle{nil};
    NSMutableDictionary<NSString*, NSString*>* handle_by_uuid{nil};
    NSMutableDictionary<NSString*, LichiiJoyCon2Link*>* links_by_uuid{nil};
    bool scanning{false};
    u64 next_token{0};
};

std::unique_ptr<JoyCon2BleTransport> CreateNativeJoyCon2BleTransport() {
    return std::make_unique<CoreBluetoothJoyCon2BleTransport>();
}

} // namespace InputCommon

@implementation LichiiJoyCon2CentralDelegate {
    InputCommon::CoreBluetoothJoyCon2BleTransport* _owner;
    std::mutex _owner_mutex;
}

- (instancetype)initWithOwner:(InputCommon::CoreBluetoothJoyCon2BleTransport*)owner {
    self = [super init];
    if (self) {
        _owner = owner;
    }
    return self;
}

- (void)invalidateOwner {
    std::scoped_lock lock{_owner_mutex};
    _owner = nullptr;
}

- (void)centralManagerDidUpdateState:(CBCentralManager*)central {
    std::scoped_lock lock{_owner_mutex};
    if (_owner) {
        _owner->HandleCentralState(central.state);
    }
}

- (void)centralManager:(CBCentralManager*)central
 didDiscoverPeripheral:(CBPeripheral*)peripheral
     advertisementData:(NSDictionary<NSString*, id>*)advertisementData
                  RSSI:(NSNumber*)RSSI {
    (void)central;
    std::scoped_lock lock{_owner_mutex};
    if (_owner) {
        _owner->HandleDiscoveredPeripheral(peripheral, advertisementData, RSSI);
    }
}

- (void)centralManager:(CBCentralManager*)central didConnectPeripheral:(CBPeripheral*)peripheral {
    (void)central;
    std::scoped_lock lock{_owner_mutex};
    if (_owner) {
        _owner->HandleDidConnect(peripheral);
    }
}

- (void)centralManager:(CBCentralManager*)central
    didFailToConnectPeripheral:(CBPeripheral*)peripheral
                         error:(NSError*)error {
    (void)central;
    std::scoped_lock lock{_owner_mutex};
    if (_owner) {
        _owner->HandleDidFailToConnect(peripheral, error);
    }
}

- (void)centralManager:(CBCentralManager*)central
    didDisconnectPeripheral:(CBPeripheral*)peripheral
                      error:(NSError*)error {
    (void)central;
    std::scoped_lock lock{_owner_mutex};
    if (_owner) {
        _owner->HandleDidDisconnect(peripheral, error);
    }
}

- (void)peripheral:(CBPeripheral*)peripheral didDiscoverServices:(NSError*)error {
    std::scoped_lock lock{_owner_mutex};
    if (_owner) {
        _owner->HandleDidDiscoverServices(peripheral, error);
    }
}

- (void)peripheral:(CBPeripheral*)peripheral
    didDiscoverCharacteristicsForService:(CBService*)service
                                   error:(NSError*)error {
    std::scoped_lock lock{_owner_mutex};
    if (_owner) {
        _owner->HandleDidDiscoverCharacteristics(peripheral, service, error);
    }
}

- (void)peripheral:(CBPeripheral*)peripheral
    didDiscoverDescriptorsForCharacteristic:(CBCharacteristic*)characteristic
                                      error:(NSError*)error {
    (void)error;
    std::scoped_lock lock{_owner_mutex};
    if (_owner) {
        _owner->HandleDidDiscoverDescriptors(peripheral, characteristic);
    }
}

- (void)peripheral:(CBPeripheral*)peripheral
    didUpdateNotificationStateForCharacteristic:(CBCharacteristic*)characteristic
                                          error:(NSError*)error {
    std::scoped_lock lock{_owner_mutex};
    if (_owner) {
        _owner->HandleDidUpdateNotificationState(peripheral, characteristic, error);
    }
}

- (void)peripheral:(CBPeripheral*)peripheral
    didUpdateValueForCharacteristic:(CBCharacteristic*)characteristic
                              error:(NSError*)error {
    std::scoped_lock lock{_owner_mutex};
    if (_owner) {
        _owner->HandleDidUpdateValue(peripheral, characteristic, error);
    }
}

@end
