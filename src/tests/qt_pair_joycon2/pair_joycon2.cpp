// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include <QAbstractButton>
#include <QDir>
#include <QPainter>
#include <QPixmap>
#include <QtTest/QtTest>

#include "input_common/drivers/joycon2_ble.h"
#include "input_common/helpers/switch2_protocol.h"
#include "lichii/configuration/pair_joycon2_page.h"
#include "lichii/spotlight/theme.h"

namespace {

using namespace InputCommon;
using namespace InputCommon::Switch2;
using namespace JoyCon2UI;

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
    WriteStick12(report, side == JoyCon2Side::Left ? 10 : 13, stick_x, stick_y);
    WriteLe16(report, 31, 3900);
    WriteLe32(report, 42, imu_timestamp);
    for (std::size_t i = 0; i < 3; ++i) {
        WriteLe16(report, 48 + i * 2, static_cast<u16>(accel[i]));
        WriteLe16(report, 54 + i * 2, static_cast<u16>(gyro[i]));
    }
    return report;
}

class UiMockTransport final : public JoyCon2BleTransport {
public:
    BluetoothAvailability availability{BluetoothAvailability::Ready};
    std::string platform{"Linux"};
    bool scanning{};
    bool delay_connect{};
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
        if (!delay_connect && cb.on_connected) {
            cb.on_connected(handle, side);
        }
        return true;
    }
    void Disconnect(const std::string&) override {}
    bool WriteCommand(const std::string& handle, std::span<const u8> data) override {
        if (!cb.on_command_response || data.size() < 4) {
            return true;
        }
        const u8 cmd = data[0];
        const u8 sub = data[3];
        if (cmd == 0x02 && sub == 0x04 && data.size() >= 16) {
            std::vector<u8> resp(80, 0xFF);
            resp[0] = 0x02;
            resp[1] = 0x01;
            resp[2] = 0x00;
            resp[3] = 0x04;
            resp[8] = 0x40;
            std::copy(data.begin() + 12, data.begin() + 16, resp.begin() + 12);
            cb.on_command_response(handle, resp);
        } else {
            cb.on_command_response(handle, std::array<u8, 8>{cmd, 0x01, 0x01, sub, 0, 0, 0, 0});
        }
        return true;
    }
    void WriteRumble(const std::string&, std::span<const u8>) override {}
    bool OpenOsBluetoothSettings() override {
        return true;
    }
    std::string PlatformName() const override {
        return platform;
    }
};

void MaybeRender(QWidget& widget, const QString& filename) {
    const char* dir_env = std::getenv("LICHII_PAIR_JC2_RENDER_DIR");
    if (!dir_env || dir_env[0] == 0) {
        return;
    }
    QDir().mkpath(QString::fromUtf8(dir_env));
    widget.resize(740, 580);
    widget.show();
    QCoreApplication::processEvents();
    constexpr int pad = 24;
    QPixmap shot(widget.width() + pad * 2, widget.height() + pad * 2);
    QPainter p(&shot);
    QLinearGradient bg(0, 0, 0, shot.height());
    bg.setColorAt(0.0, Spotlight::Color::SettingsTop());
    bg.setColorAt(1.0, Spotlight::Color::SettingsBottom());
    p.fillRect(shot.rect(), bg);
    widget.render(&p, QPoint(pad, pad), QRegion(), QWidget::DrawChildren);
    p.end();
    shot.save(QDir(QString::fromUtf8(dir_env)).filePath(filename));
}

} // namespace

class PairJoyCon2Test final : public QObject {
    Q_OBJECT

private slots:
    void ConnectionFailureAndRetry() {
        auto transport = std::make_unique<UiMockTransport>();
        auto* mock = transport.get();
        mock->delay_connect = true;
        JoyCon2Ble driver{"joycon2ble", std::move(transport)};
        PairJoyCon2Page page{&driver, {}};
        const auto has_label = [&](const QString& text) {
            for (const auto* label : page.findChildren<QLabel*>()) {
                if (label->text() == text && label->isVisibleTo(&page)) {
                    return true;
                }
            }
            return false;
        };
        page.OnPageActivated();
        page.StartSearching();
        mock->cb.on_candidate({"left", JoyCon2Side::Left, -48});
        page.RefreshFromBackend();
        page.ConfirmPendingCandidate();
        QVERIFY(has_label(QStringLiteral("Connecting the left Joy-Con")));
        QCOMPARE(page.HeroWidget()->Pose(), HeroPose::FrontPair);
        mock->cb.on_connect_failed("left", "Bluetooth connection lost during setup.");
        page.RefreshFromBackend();
        QVERIFY(has_label(QStringLiteral("Left Joy-Con connection failed")));
        QVERIFY(has_label(QStringLiteral("Bluetooth connection lost during setup.")));
        QVERIFY(!has_label(QStringLiteral("Hold SYNC on the left Joy-Con")));
        for (auto* button : page.findChildren<QAbstractButton*>()) {
            if (button->text() == QStringLiteral("Try again") && button->isVisibleTo(&page)) {
                button->click();
                break;
            }
        }
        QCOMPARE(driver.GetSnapshot().left.status, JoyCon2HandStatus::NotConnected);
        QVERIFY(has_label(QStringLiteral("Hold SYNC on the left Joy-Con")));
        QCOMPARE(page.HeroWidget()->Pose(), HeroPose::EdgeLeft);
    }

    void FullPairFlowAndExplicitAssignment() {
        Spotlight::SetLight(false);
        auto mock_ptr = std::make_unique<UiMockTransport>();
        auto* mock = mock_ptr.get();
        JoyCon2Ble driver{"joycon2ble", std::move(mock_ptr), std::chrono::milliseconds{60000}};

        bool global_motion = false;
        int assigned_player = -1;
        int assigned_mode = -1;
        bool assign_should_succeed = true;
        bool closed = false;

        PairJoyCon2Page page{
            &driver,
            PairJoyCon2Callbacks{
                .current_player_summary =
                    [](int p) {
                        return QStringLiteral("Pro Controller · Keyboard (P%1)").arg(p + 1);
                    },
                .is_global_motion_enabled = [&] { return global_motion; },
                .enable_global_motion = [&] { global_motion = true; },
                .assign_to_player =
                    [&](int p, int mode) {
                        if (!assign_should_succeed) {
                            return false;
                        }
                        assigned_player = p;
                        assigned_mode = mode;
                        return true;
                    },
                .close_page = [&] { closed = true; },
            },
        };
        page.HeroWidget()->SetAnimationPhaseForTest(1.0, 0.35);
        page.OnPageActivated();
        QCOMPARE(page.CurrentStep(), PairJoyCon2Page::Step::GetReady);
        MaybeRender(page, QStringLiteral("01-get-ready-dark.png"));

        // Start searching -> Front + enlarged edge SYNC cue; statuses reflect searching, not idle
        page.StartSearching();
        QCOMPARE(page.CurrentStep(), PairJoyCon2Page::Step::Connect);
        QVERIFY(mock->scanning);
        QCOMPARE(page.HeroWidget()->Pose(), HeroPose::EdgeLeft);
        MaybeRender(page, QStringLiteral("02-connect-edge-sync-dark.png"));

        // Candidate discovered -> explicit confirmation required; Reject keeps scanning
        mock->cb.on_candidate({"wrong-left", JoyCon2Side::Left, -65});
        page.RefreshFromBackend();
        page.RejectPendingCandidate();
        QVERIFY(mock->scanning);

        mock->cb.on_candidate({"left-ok", JoyCon2Side::Left, -48});
        page.RefreshFromBackend();
        QCOMPARE(page.HeroWidget()->Pose(), HeroPose::EdgeLeft);
        MaybeRender(page, QStringLiteral("03-candidate-found-dark.png"));
        page.ConfirmPendingCandidate();
        QCOMPARE(driver.GetSnapshot().left.status, JoyCon2HandStatus::Connected);

        // Reopening Manage Joy-Con 2 with only one hand connected resumes discovery automatically
        page.OnPageDeactivated();
        QVERIFY(!mock->scanning);
        page.OnPageActivated();
        QCOMPARE(page.CurrentStep(), PairJoyCon2Page::Step::Connect);
        QVERIFY(mock->scanning);

        // Right appears and connects -> auto-advances to Check step
        mock->cb.on_candidate({"right-ok", JoyCon2Side::Right, -50});
        page.RefreshFromBackend();
        page.ConfirmPendingCandidate();
        QCOMPARE(page.CurrentStep(), PairJoyCon2Page::Step::Check);
        QVERIFY(!mock->scanning);

        // Continue stays disabled until BOTH shoulders and BOTH independent tilts pass
        global_motion = true;
        QVERIFY(!page.CanContinueToReady());
        mock->cb.on_input_report(
            "left-ok", MakeBleReport(JoyCon2Side::Left, Button::L, 0xB00, 0x900, 1000,
                                     {0, 0, 4096}, {0, 0, 0}));
        page.RefreshFromBackend();
        QVERIFY(!page.CanContinueToReady());

        mock->cb.on_input_report(
            "left-ok", MakeBleReport(JoyCon2Side::Left, Button::L, 0xB00, 0x900, 9000,
                                     {2100, 0, 3500}, {500, 0, 0}));
        mock->cb.on_input_report(
            "right-ok", MakeBleReport(JoyCon2Side::Right, Button::R | Button::A, 0x600, 0xA00, 1000,
                                      {0, 0, 4096}, {0, 0, 0}));
        page.RefreshFromBackend();
        QCOMPARE(driver.GetSnapshot().left.motion_status, JoyCon2MotionStatus::Verified);
        QVERIFY(!page.CanContinueToReady());

        mock->cb.on_input_report(
            "right-ok", MakeBleReport(JoyCon2Side::Right, Button::R | Button::A, 0x600, 0xA00, 9000,
                                      {-2100, 0, 3500}, {-500, 0, 0}));
        page.RefreshFromBackend();
        QCOMPARE(driver.GetSnapshot().left.motion_status, JoyCon2MotionStatus::Verified);
        QCOMPARE(driver.GetSnapshot().right.motion_status, JoyCon2MotionStatus::Verified);
        QVERIFY(page.CanContinueToReady());
        MaybeRender(page, QStringLiteral("04-check-live-dark.png"));

        // Explicit Back to Connect with both hands live must NOT auto-advance back to Check
        page.GoBackToConnect();
        QCOMPARE(page.CurrentStep(), PairJoyCon2Page::Step::Connect);
        page.RefreshFromBackend();
        QCOMPARE(page.CurrentStep(), PairJoyCon2Page::Step::Connect);
        page.GoToCheck();
        // Re-verify shoulder + tilt after ResetChecks so Ready stays strictly gated
        mock->cb.on_input_report(
            "left-ok", MakeBleReport(JoyCon2Side::Left, Button::L, 0xB00, 0x900, 17000,
                                     {0, 0, 4096}, {0, 0, 0}));
        mock->cb.on_input_report(
            "left-ok", MakeBleReport(JoyCon2Side::Left, Button::L, 0xB00, 0x900, 25000,
                                     {2100, 0, 3500}, {500, 0, 0}));
        mock->cb.on_input_report(
            "right-ok", MakeBleReport(JoyCon2Side::Right, Button::R | Button::A, 0x600, 0xA00,
                                      17000, {0, 0, 4096}, {0, 0, 0}));
        mock->cb.on_input_report(
            "right-ok", MakeBleReport(JoyCon2Side::Right, Button::R | Button::A, 0x600, 0xA00,
                                      25000, {-2100, 0, 3500}, {-500, 0, 0}));
        page.RefreshFromBackend();

        // Ready step with explicit player slot & replacement preview
        page.GoToReady();
        QCOMPARE(page.CurrentStep(), PairJoyCon2Page::Step::Ready);
        page.SetTargetPlayer(1); // Player 2
        MaybeRender(page, QStringLiteral("05-ready-assign-dark.png"));

        // Failed assignment keeps the setup page open instead of silently closing
        assign_should_succeed = false;
        page.ApplyAssignment();
        QCOMPARE(assigned_player, -1);
        QVERIFY(!closed);
        QCOMPARE(page.CurrentStep(), PairJoyCon2Page::Step::Ready);
        assign_should_succeed = true;

        // Cancel leaves assignment untouched
        page.CancelFlow();
        QCOMPARE(assigned_player, -1);
        QVERIFY(closed);

        // Explicit Apply assigns Player 2 as Dual Pair (pad_mode = 2)
        closed = false;
        page.ApplyAssignment();
        QCOMPARE(assigned_player, 1);
        QCOMPARE(assigned_mode, 2);
        QVERIFY(closed);
    }

    void RecoveryAndSingleHandSidewaysAndLightTheme() {
        Spotlight::SetLight(true);
        auto mock_ptr = std::make_unique<UiMockTransport>();
        auto* mock = mock_ptr.get();
        mock->availability = BluetoothAvailability::PoweredOff;
        mock->platform = "macOS";
        JoyCon2Ble driver{"joycon2ble", std::move(mock_ptr), std::chrono::milliseconds{60000}};

        int assigned_mode = -1;
        PairJoyCon2Page page{
            &driver,
            PairJoyCon2Callbacks{
                .current_player_summary = [](int) { return QStringLiteral("Not connected"); },
                .is_global_motion_enabled = [] { return true; },
                .enable_global_motion = [] {},
                .assign_to_player =
                    [&](int, int mode) {
                        assigned_mode = mode;
                        return true;
                    },
                .close_page = [] {},
            },
        };
        page.OnPageActivated();
        QCOMPARE(driver.GetSnapshot().availability, BluetoothAvailability::PoweredOff);
        MaybeRender(page, QStringLiteral("06-recovery-bt-off-light.png"));

        // Turn Bluetooth back on and connect Left only -> Sideways check
        mock->availability = BluetoothAvailability::Ready;
        page.StartSearching();
        mock->cb.on_candidate({"left-solo", JoyCon2Side::Left, -52});
        page.RefreshFromBackend();
        page.ConfirmPendingCandidate();
        page.ContinueSingleHand();
        QCOMPARE(page.CurrentStep(), PairJoyCon2Page::Step::Check);
        QCOMPARE(page.HeroWidget()->Pose(), HeroPose::SidewaysLeft);

        // Pressing SL alone checks ONLY SL; SR remains required (no simultaneity needed).
        mock->cb.on_input_report(
            "left-solo", MakeBleReport(JoyCon2Side::Left, Button::SL_L, 0x800, 0x800, 1000,
                                       {0, 0, 4096}, {0, 0, 0}));
        page.RefreshFromBackend();
        QVERIFY(driver.GetSnapshot().left.sl_check_passed);
        QVERIFY(!driver.GetSnapshot().left.sr_check_passed);
        QVERIFY(!page.CanContinueToReady());
        MaybeRender(page, QStringLiteral("07a-single-hand-sl-only-light.png"));

        // Releasing SL and pressing SR verifies both rail buttons independently; Continue MUST
        // still stay disabled while tilt is pending without explicit buttons-only consent.
        mock->cb.on_input_report(
            "left-solo", MakeBleReport(JoyCon2Side::Left, Button::SR_L, 0x800, 0x800, 9000,
                                       {0, 0, 4096}, {0, 0, 0}));
        page.RefreshFromBackend();
        QVERIFY(driver.GetSnapshot().left.sl_check_passed);
        QVERIFY(driver.GetSnapshot().left.sr_check_passed);
        QVERIFY(!page.CanContinueToReady());
        page.GoToReady();
        QCOMPARE(page.CurrentStep(), PairJoyCon2Page::Step::Check);
        MaybeRender(page, QStringLiteral("07-single-hand-sideways-light.png"));

        // Retry motion keeps Continue disabled; explicit Use buttons only unlocks Continue
        page.RetryUnverifiedMotion();
        QVERIFY(!page.CanContinueToReady());
        page.AcceptButtonsOnly();
        QVERIFY(page.IsButtonsOnlyConsented());
        QVERIFY(page.CanContinueToReady());
        MaybeRender(page, QStringLiteral("08-buttons-only-consent-light.png"));

        page.GoToReady();
        QCOMPARE(page.CurrentStep(), PairJoyCon2Page::Step::Ready);
        page.ApplyAssignment();
        QCOMPARE(assigned_mode, 0);
        Spotlight::SetLight(false);
    }
};

QTEST_MAIN(PairJoyCon2Test)
#include "pair_joycon2.moc"

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif
