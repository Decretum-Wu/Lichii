// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <cerrno>
#include <future>

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusVirtualObject>
#include <QProcess>
#include <QTimer>
#include <QtTest/QtTest>

#include "common/joycon2link_optical.h"
#include "common/scope_exit.h"
#include "input_common/drivers/joycon2_ble.h"

using namespace InputCommon;
using Interfaces = QMap<QString, QVariantMap>;
using Objects = QMap<QDBusObjectPath, Interfaces>;

namespace {
std::atomic_int next_socket{-1};
std::atomic_int connect_error{};
std::atomic_int socket_count{};
thread_local int current_socket{-1};
} // namespace

extern "C" int __real_socket(int, int, int);
extern "C" int __real_bind(int, const sockaddr*, socklen_t);
extern "C" int __real_connect(int, const sockaddr*, socklen_t);
extern "C" int __wrap_socket(int, int, int);
extern "C" int __wrap_bind(int, const sockaddr*, socklen_t);
extern "C" int __wrap_connect(int, const sockaddr*, socklen_t);

extern "C" int __wrap_socket(int family, int type, int protocol) {
    if (family != AF_BLUETOOTH) {
        return __real_socket(family, type, protocol);
    }
    ++socket_count;
    if (type != (SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK) || protocol != 0) {
        errno = EPROTONOSUPPORT;
        return -1;
    }
    current_socket = next_socket.exchange(-1);
    if (current_socket < 0) {
        errno = EACCES;
    }
    return current_socket;
}

extern "C" int __wrap_bind(int fd, const sockaddr* addr, socklen_t length) {
    if (fd != current_socket || addr->sa_family != AF_BLUETOOTH) {
        return __real_bind(fd, addr, length);
    }
    const auto* bytes = reinterpret_cast<const u8*>(addr);
    if (length != 14 || bytes[4] != 0x11 || bytes[10] != 4 || bytes[12] != 1) {
        errno = EADDRNOTAVAIL;
        return -1;
    }
    return 0;
}

extern "C" int __wrap_connect(int fd, const sockaddr* addr, socklen_t length) {
    if (fd != current_socket || addr->sa_family != AF_BLUETOOTH) {
        return __real_connect(fd, addr, length);
    }
    const auto* bytes = reinterpret_cast<const u8*>(addr);
    if (length != 14 || bytes[10] != 4 || (bytes[4] != 1 && bytes[4] != 2) ||
        bytes[12] != bytes[4]) {
        errno = EADDRNOTAVAIL;
        return -1;
    }
    errno = connect_error ? connect_error.load() : EINPROGRESS;
    return -1;
}

class Peer {
public:
    Peer() {
        int sockets[2];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sockets) == 0) {
            next_socket = sockets[0];
            fd = sockets[1];
        }
    }

    ~Peer() {
        close(fd);
        const int unused = next_socket.exchange(-1);
        if (unused >= 0) {
            close(unused);
        }
    }

    void Exchange(const char* request, const QByteArray& response) {
        pollfd pfd{fd, POLLIN, 0};
        QTRY_VERIFY_WITH_TIMEOUT(poll(&pfd, 1, 0) > 0, 1000);
        char data[512];
        const auto n = recv(fd, data, sizeof(data), 0);
        QVERIFY(n > 0);
        QCOMPARE(QByteArray(data, n).toHex(), QByteArray(request));
        Send(response);
    }

    void Send(const QByteArray& bytes) {
        QCOMPARE(send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL), bytes.size());
    }

    void Discover(const char* rate = "13") {
        Exchange("020002", QByteArray::fromHex("030001"));
        Exchange("100100ffff0028", QByteArray::fromHex("110601000f000018"));
        Exchange("101000ffff0028",
                 QByteArray::fromHex("111410003000d07fdf098f118f82ad49fe89bee97dab"));
        Exchange("08100030000328",
                 QByteArray::fromHex("09151100121200d27fdf098f118f82ad49fe89bee97dab"
                                     "15000416004182f1140c24f4a85d4871a4cb269328"
                                     "170004180005f0e54fa51e44af6c4eb78ec94a9d64"));
        Exchange("08190030000328",
                 QByteArray::fromHex("09151a00101b006a8311b115530aa2364dd8d961a965c7"));
        Exchange("081c0030000328", QByteArray::fromHex("01081c000a"));
        Exchange("041c003000", QByteArray::fromHex("05011c0001291d000229"));
        Exchange("0413001400", QByteArray::fromHex("050113000229"));
        const bool has_rate = rate[0] != 0;
        Exchange("0414001400",
                 QByteArray::fromHex(has_rate ? "05021400cb6e4880df955795ee4d245a10559d67"
                                              : "010414000a"));
        Exchange("121d000100", QByteArray::fromHex("13"));
        if (has_rate) {
            Exchange("1214008500", QByteArray::fromHex(rate));
        }
        Exchange("1213000100", QByteArray::fromHex("13"));
    }

    void Configure(bool right) {
        const int count = right ? 7 : 6;
        for (int i = 0; i < count; ++i) {
            pollfd pfd{fd, POLLIN, 0};
            QTRY_VERIFY_WITH_TIMEOUT(poll(&pfd, 1, 0) > 0, 1000);
            char data[512];
            const auto n = recv(fd, data, sizeof(data), 0);
            QVERIFY(n >= 11);
            QCOMPARE(QByteArray(data, 3).toHex(), QByteArray("521800"));
            const QByteArray command{data + 3, n - 3};
            if (i == count - 1) {
                QCOMPARE(command.toHex(), QByteArray("089101020004000001000000"));
            }
            const bool flash = i < (right ? 3 : 2);
            QCOMPARE(command[0] == 2, flash);
            QByteArray response(8, 0);
            response[0] = command[0];
            response[1] = 1;
            response[2] = flash ? 0 : 1;
            response[3] = command[3];
            if (flash) {
                QVERIFY(command.size() >= 16);
                response.append(QByteArray::fromHex("40000000"));
                response.append(command.mid(12, 4));
                response.append(QByteArray(64, static_cast<char>(0xff)));
            }
            Send(QByteArray::fromHex("1b1b00") + response);
        }
    }

    int fd{-1};
};

class FakeBluez final : public QDBusVirtualObject {
public:
    QString introspect(const QString&) const override {
        return {};
    }

    bool handleMessage(const QDBusMessage& call, const QDBusConnection& bus) override {
        auto reply = call.createReply();
        if (call.member() == "GetManagedObjects") {
            Objects objects;
            auto& adapter = objects[QDBusObjectPath("/org/bluez/hci0")]["org.bluez.Adapter1"];
            adapter["Powered"] = true;
            adapter["Address"] = "00:00:00:00:00:11";
            reply << QVariant::fromValue(objects);
        } else if (call.member() == "GetAll") {
            const bool right = call.path().endsWith("right");
            reply << QVariantMap{{"Connected", connected},
                                 {"Blocked", blocked},
                                 {"ManufacturerData", Advertisement(right)},
                                 {"ServicesResolved", early_resolved},
                                 {"Address", right ? "00:00:00:00:00:02" : "00:00:00:00:00:01"},
                                 {"AddressType", right ? "random" : "public"}};
        } else if (call.member() == "StartDiscovery") {
            ++starts;
        } else if (call.member() == "StopDiscovery") {
            ++stops;
            if (hold_stop) {
                pending_stop = reply;
                return true;
            }
        } else if (call.member() != "SetDiscoveryFilter") {
            unexpected << call.member();
        }
        return bus.send(reply);
    }

    QVariant Advertisement(bool right) const {
        const auto payload = QByteArray::fromHex(right ? "0000007e056620000000000000000000"
                                                       : "0000007e056720000000000000000000");
        return QVariant::fromValue(QMap<quint16, QDBusVariant>{{0x0553, QDBusVariant{payload}}});
    }

    void Offer(bool right = false) {
        auto signal = QDBusMessage::createSignal(
            right ? "/org/bluez/hci0/dev_right" : "/org/bluez/hci0/dev_left",
            "org.freedesktop.DBus.Properties", "PropertiesChanged");
        signal << QString{"org.bluez.Device1"}
               << QVariantMap{{"ManufacturerData", Advertisement(right)}} << QStringList{};
        QVERIFY(QDBusConnection::systemBus().send(signal));
    }

    bool connected{};
    bool blocked{};
    bool early_resolved{};
    bool hold_stop{};
    QDBusMessage pending_stop;
    int starts{};
    int stops{};
    QStringList unexpected;
};

class BluezTest final : public QObject {
    Q_OBJECT
private slots:
    void init() {
        socket_count = 0;
        connect_error = 0;
        bluez = std::make_unique<FakeBluez>();
        QVERIFY(QDBusConnection::systemBus().registerVirtualObject("/", bluez.get(),
                                                                   QDBusConnection::SubPath));
        driver = std::make_unique<JoyCon2Ble>("joycon2ble");
        auto scan = std::async(std::launch::async, [&] { return driver->StartDiscovery(); });
        QTRY_VERIFY(scan.wait_for(std::chrono::seconds{0}) == std::future_status::ready);
        QVERIFY(scan.get());
    }

    void cleanup() {
        driver->DisconnectAll();
        QTRY_COMPARE(bluez->starts, bluez->stops);
        driver.reset();
        QDBusConnection::systemBus().unregisterObject("/");
        QVERIFY(bluez->unexpected.isEmpty());
        bluez.reset();
    }

    void ServiceDiscovery_data() {
        QTest::addColumn<bool>("early_resolved");
        QTest::addColumn<QString>("fault");
        QTest::addColumn<QString>("reason");
        QTest::newRow("late characteristics without resolved signal")
            << false << QString{} << QString{};
        QTest::newRow("resolved before characteristics are exported")
            << true << QString{} << QString{};
        QTest::newRow("disconnect while resolving") << false << "drop" << "lost";
        QTest::newRow("cancel while pausing") << false << "cancel" << "";
        QTest::newRow("device owned") << false << "owned" << "already connected";
        QTest::newRow("device blocked") << false << "blocked" << "blocked";
        QTest::newRow("permission denied") << false << "denied" << "denied";
        QTest::newRow("channel busy") << false << "busy" << "busy";
        QTest::newRow("invalid primary range") << false << "invalid" << "range";
        QTest::newRow("ATT error") << false << "error" << "ATT error";
    }

    void ServiceDiscovery() {
        QFETCH(bool, early_resolved);
        QFETCH(QString, fault);
        QFETCH(QString, reason);
        bluez->early_resolved = early_resolved;
        bluez->hold_stop = true;
        bluez->connected = fault == "owned";
        bluez->blocked = fault == "blocked";
        if (fault == "busy") {
            connect_error = EBUSY;
        }
        Peer peer;
        if (fault == "denied") {
            close(next_socket.exchange(-1));
        }
        Confirm(false);
        QTRY_COMPARE(bluez->stops, 1);
        QCOMPARE(socket_count.load(), 0);
        if (fault == "cancel") {
            driver->DisconnectHand(Switch2::JoyCon2Side::Left);
        }
        bluez->hold_stop = false;
        QVERIFY(QDBusConnection::systemBus().send(bluez->pending_stop));
        if (fault == "drop") {
            peer.Exchange("020002", QByteArray::fromHex("030001"));
            shutdown(peer.fd, SHUT_RDWR);
        } else if (fault == "invalid" || fault == "error") {
            peer.Exchange("020002", QByteArray::fromHex("030001"));
            peer.Exchange(
                "100100ffff0028",
                QByteArray::fromHex(fault == "invalid" ? "1106010000000018" : "0110010006"));
        } else if (fault.isEmpty()) {
            peer.Discover();
            QTRY_COMPARE(driver->GetSnapshot().left.status, JoyCon2HandStatus::Configuring);
        }
        QTRY_COMPARE(bluez->starts, 2);
        if (!reason.isEmpty()) {
            QTRY_COMPARE(driver->GetSnapshot().left.status, JoyCon2HandStatus::Error);
            QVERIFY(
                QString::fromStdString(driver->GetSnapshot().left.error_message).contains(reason));
        }
        if (fault == "cancel" || fault == "owned" || fault == "blocked") {
            QCOMPARE(socket_count.load(), 0);
        }
    }

    void ReportRateIsOptional_data() {
        QTest::addColumn<QByteArray>("reply");
        QTest::newRow("accepted") << QByteArray{"13"};
        QTest::newRow("refused") << QByteArray{"0112140003"};
        QTest::newRow("missing") << QByteArray{};
    }

    void ReportRateIsOptional() {
        QFETCH(QByteArray, reply);
        Peer left;
        Confirm(false);
        left.Discover(reply.constData());
        left.Configure(false);
        QTRY_COMPARE(driver->GetSnapshot().left.status, JoyCon2HandStatus::Connected);
    }

    void RumbleNeverQueuesBehindASlowLink() {
        Peer left;
        Confirm(false);
        left.Discover();
        left.Configure(false);
        QTRY_COMPARE(driver->GetSnapshot().left.status, JoyCon2HandStatus::Connected);
        const auto id = JoyCon2Ble::IdentifierForSide(Switch2::JoyCon2Side::Left);
        Common::Input::VibrationStatus tone{.low_amplitude = 1.0f, .low_frequency = 160.0f};
        const auto play = [&](int packets) {
            for (int i = 0; i < packets * 3; ++i) {
                tone.low_frequency = i % 2 ? 160.0f : 170.0f;
                driver->SetVibration(id, tone);
                QTest::qWait(5);
            }
        };
        const auto drain = [&] {
            int count = 0;
            char data[512];
            for (ssize_t n; (n = recv(left.fd, data, sizeof(data), 0)) > 0; ++count) {
                if (n != 20 || QByteArray(data, 5).toHex().first(8) != "52160000") {
                    return -1;
                }
            }
            return count;
        };
        play(40);
        const int queued = drain();
        QVERIFY(queued > 0);
        QVERIFY2(queued <= 12, qPrintable(QString::number(queued)));
        QCOMPARE(driver->GetSnapshot().left.status, JoyCon2HandStatus::Connected);
        play(4);
        QVERIFY(drain() > 0);
        tone.low_amplitude = 0.0f;
        driver->SetVibration(id, tone);
        QTest::qWait(150);
        QVERIFY(drain() > 0);
        QTest::qWait(60);
        QCOMPARE(drain(), 0);
    }

    void OpticalAfterPairing() {
        namespace Optical = Common::JoyCon2LinkOptical;
        Peer left;
        Confirm(false);
        left.Discover();
        left.Configure(false);
        QTRY_COMPARE(driver->GetSnapshot().left.status, JoyCon2HandStatus::Connected);
        Optical::SetSource(0, Optical::Source::Native);
        Optical::SetNativeFocus(true);
        SCOPE_EXIT {
            Optical::SetNativeFocus(false);
            Optical::SetSource(0, Optical::Source::Direct);
        };
        QTimer renew;
        connect(&renew, &QTimer::timeout, [] { Optical::Request(0, false); });
        renew.start(30);
        left.Exchange("5218000c91010200040000b7000000",
                      QByteArray::fromHex("1b1b000c01010210780000"));
        left.Exchange("5218000c91010400040000b7000000",
                      QByteArray::fromHex("1b1b000c01010410780000"));
        QByteArray report = QByteArray::fromHex("1b1200") + QByteArray(63, 0);
        report.replace(3 + 0x10, 8, QByteArray::fromHex("ff7f34063d118200"));
        left.Send(report);
        QVERIFY(QTest::qWaitFor([&] { return driver->GetSnapshot().left.report_count == 1; }));
        const auto first = Optical::Read(0, 0, false);
        QVERIFY(first && first->on_surface);
        report.replace(3 + 0x10, 4, QByteArray::fromHex("02803006"));
        left.Send(report);
        QVERIFY(QTest::qWaitFor([&] { return driver->GetSnapshot().left.report_count == 2; }));
        const auto moved = Optical::Read(0, first->sequence, false);
        QVERIFY(moved);
        QCOMPARE(moved->dx, 3);
        QCOMPARE(moved->dy, -4);
        renew.stop();
        left.Exchange("5218000c9101050004000010000000",
                      QByteArray::fromHex("1b1b000c01010510780000"));
        const auto stopped = Optical::Read(0, moved->sequence, true);
        QVERIFY(stopped && !stopped->on_surface);
        QCOMPARE(driver->GetSnapshot().left.status, JoyCon2HandStatus::Connected);
    }

    void BothHands() {
        Peer left;
        Confirm(false);
        left.Discover();
        QTRY_COMPARE(driver->GetSnapshot().left.status, JoyCon2HandStatus::Configuring);
        left.Configure(false);
        QTRY_COMPARE(driver->GetSnapshot().left.status, JoyCon2HandStatus::Connected);
        QTRY_COMPARE(bluez->starts, 2);
        Peer right;
        Confirm(true);
        right.Discover();
        QTRY_COMPARE(driver->GetSnapshot().right.status, JoyCon2HandStatus::Configuring);
        right.Configure(true);
        QTRY_COMPARE(driver->GetSnapshot().right.status, JoyCon2HandStatus::Connected);
        QByteArray report = QByteArray::fromHex("1b1200") + QByteArray(63, 0);
        left.Send(report);
        QTRY_COMPARE(driver->GetSnapshot().left.report_count, 1ULL);
        QCOMPARE(driver->GetSnapshot().right.report_count, 0ULL);
        shutdown(left.fd, SHUT_RDWR);
        QTRY_COMPARE(driver->GetSnapshot().left.status, JoyCon2HandStatus::Error);
        right.Send(report);
        QTRY_COMPARE(driver->GetSnapshot().right.report_count, 1ULL);
        QCOMPARE(socket_count.load(), 2);
    }

private:
    void Confirm(bool right) {
        bluez->Offer(right);
        QTRY_VERIFY(driver->GetSnapshot().pending_candidate.has_value());
        const auto candidate = driver->GetSnapshot().pending_candidate;
        QVERIFY(candidate);
        QVERIFY(driver->ConfirmCandidate(candidate->handle));
    }

    std::unique_ptr<FakeBluez> bluez;
    std::unique_ptr<JoyCon2Ble> driver;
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
