// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <future>

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusVirtualObject>
#include <QProcess>
#include <QtTest/QtTest>

#include "input_common/drivers/joycon2_ble.h"

using namespace InputCommon;
using Interfaces = QMap<QString, QVariantMap>;
using Objects = QMap<QDBusObjectPath, Interfaces>;

class FakeBluez final : public QDBusVirtualObject {
public:
    QString introspect(const QString&) const override {
        return {};
    }

    bool handleMessage(const QDBusMessage& call, const QDBusConnection& bus) override {
        const QString device = "/org/bluez/hci0/dev_fake";
        const QString iface = "org.bluez.Device1";
        auto reply = call.createReply();
        if (call.member() == "GetManagedObjects") {
            Objects objects;
            objects[QDBusObjectPath("/org/bluez/hci0")]["org.bluez.Adapter1"]["Powered"] = true;
            auto& props = objects[QDBusObjectPath(device)][iface];
            props["Connected"] = connected;
            props["ServicesResolved"] = early_resolved && connected;
            if (connected && !initial_snapshot) {
                initial_snapshot = true;
                QTimer::singleShot(50, this, [this, bus, device, iface] {
                    if (drop) {
                        connected = false;
                        auto signal = QDBusMessage::createSignal(
                            device, "org.freedesktop.DBus.Properties", "PropertiesChanged");
                        signal << iface << QVariantMap{{"Connected", false}} << QStringList{};
                        bus.send(signal);
                    } else {
                        exposed = true;
                        if (early_resolved) {
                            auto signal = QDBusMessage::createSignal(
                                "/", "org.freedesktop.DBus.ObjectManager", "InterfacesAdded");
                            signal << QDBusObjectPath{device + "/service1/char3"}
                                   << QVariant::fromValue(Interfaces{
                                          {"org.bluez.GattCharacteristic1", QVariantMap{}}});
                            bus.send(signal);
                        }
                    }
                });
            }
            if (exposed) {
                int index = 0;
                for (const auto* uuid : {Switch2::InputReportUuidStr, Switch2::CommandUuidStr,
                                         Switch2::CommandResponseUuidStr}) {
                    const QDBusObjectPath path{device + "/service1/char" + QString::number(++index)};
                    objects[path]["org.bluez.GattCharacteristic1"]["UUID"] = QString{uuid};
                }
            }
            reply << QVariant::fromValue(objects);
        } else if (call.member() == "StartDiscovery") {
            ++starts;
            discovering = true;
        } else if (call.member() == "Connect") {
            ++connects;
            scanning_at_connect = discovering;
            connected = true;
        } else if (call.member() == "StartNotify") {
            scanning_at_notify = discovering;
            ++subscriptions;
        } else if (call.member() == "Disconnect") {
            connected = false;
        } else if (call.member() == "StopDiscovery") {
            ++stops;
            if (hold_stop) {
                pending_stop = reply;
                return true;
            }
            discovering = false;
        }
        return bus.send(reply);
    }

    bool connected{};
    bool initial_snapshot{};
    bool drop{};
    bool early_resolved{};
    bool exposed{};
    bool discovering{};
    bool scanning_at_connect{};
    bool scanning_at_notify{};
    bool hold_stop{};
    QDBusMessage pending_stop;
    int starts{};
    int stops{};
    int connects{};
    int subscriptions{};
};

class BluezTest final : public QObject {
    Q_OBJECT
private slots:
    void ServiceDiscovery_data() {
        QTest::addColumn<bool>("drop");
        QTest::addColumn<bool>("early_resolved");
        QTest::addColumn<bool>("cancel");
        QTest::newRow("late characteristics without resolved signal") << false << false << false;
        QTest::newRow("resolved before characteristics are exported") << false << true << false;
        QTest::newRow("disconnect while resolving") << true << false << false;
        if (qEnvironmentVariable("LICHII_JOYCON2_BLUEZ_PAUSE_SCAN") == "1") {
            QTest::newRow("cancel while pausing") << false << false << true;
        }
    }

    void ServiceDiscovery() {
        QFETCH(bool, drop);
        QFETCH(bool, early_resolved);
        QFETCH(bool, cancel);
        const bool pause = qEnvironmentVariable("LICHII_JOYCON2_BLUEZ_PAUSE_SCAN") == "1";
        FakeBluez bluez;
        bluez.drop = drop;
        bluez.early_resolved = early_resolved;
        auto bus = QDBusConnection::systemBus();
        QVERIFY(bus.registerVirtualObject("/", &bluez, QDBusConnection::SubPath));
        JoyCon2Ble driver{"joycon2ble"};
        auto scan = std::async(std::launch::async, [&] { return driver.StartDiscovery(); });
        QTRY_VERIFY(scan.wait_for(std::chrono::seconds{0}) == std::future_status::ready);
        QVERIFY(scan.get());
        const auto data = QVariant::fromValue(QMap<quint16, QDBusVariant>{
            {0x0553, QDBusVariant{QByteArray::fromHex("0000007e056720000000000000000000")}}});
        auto signal = QDBusMessage::createSignal(
            "/org/bluez/hci0/dev_fake", "org.freedesktop.DBus.Properties", "PropertiesChanged");
        signal << QString{"org.bluez.Device1"} << QVariantMap{{"ManufacturerData", data}}
               << QStringList{};
        QVERIFY(bus.send(signal));
        QTRY_VERIFY(driver.GetSnapshot().pending_candidate.has_value());
        const auto candidate = driver.GetSnapshot().pending_candidate;
        QVERIFY(candidate);
        bluez.hold_stop = pause;
        QVERIFY(driver.ConfirmCandidate(candidate->handle));
        if (pause) {
            QTRY_COMPARE(bluez.stops, 1);
            QVERIFY(!bluez.connected);
            if (cancel) {
                driver.DisconnectHand(Switch2::JoyCon2Side::Left);
            }
            bluez.hold_stop = false;
            bluez.discovering = false;
            QVERIFY(bus.send(bluez.pending_stop));
        }
        if (!cancel) {
            const auto expected = drop ? JoyCon2HandStatus::Error : JoyCon2HandStatus::Configuring;
            QTRY_COMPARE_WITH_TIMEOUT(driver.GetSnapshot().left.status, expected, 2500);
            QVERIFY(bluez.initial_snapshot);
            QCOMPARE(bluez.scanning_at_connect, !pause);
            QCOMPARE(bluez.subscriptions, drop ? 0 : 2);
            if (!drop) {
                QCOMPARE(bluez.scanning_at_notify, !pause);
            }
        }
        QTRY_COMPARE(bluez.starts, pause ? 2 : 1);
        QCOMPARE(bluez.connects, cancel ? 0 : 1);
        QVERIFY(bluez.discovering);
        driver.DisconnectAll();
        QTRY_VERIFY(bluez.stops == bluez.starts && !bluez.connected && !bluez.discovering);
        bus.unregisterObject("/");
    }
};

int main(int argc, char** argv) {
    if (argc != 2) {
        return 1;
    }
    QProcess daemon;
    daemon.start(argv[1], {"--session", "--nofork", "--print-address=1"});
    if (!daemon.waitForReadyRead() || !daemon.canReadLine()) {
        return 1;
    }
    const auto address = daemon.readLine().trimmed();
    if (!address.startsWith("unix:") || !qputenv("DBUS_SYSTEM_BUS_ADDRESS", address)) {
        return 1;
    }
    argc = 1;
    QCoreApplication app{argc, argv};
    qDBusRegisterMetaType<QMap<quint16, QDBusVariant>>();
    qDBusRegisterMetaType<Interfaces>();
    qDBusRegisterMetaType<Objects>();
    if (!QDBusConnection::systemBus().registerService("org.bluez")) {
        return 1;
    }
    BluezTest test;
    const int result = QTest::qExec(&test, argc, argv);
    daemon.terminate();
    daemon.waitForFinished();
    return result;
}

#include "bluez.moc"
