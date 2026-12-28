// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>

#include <QApplication>
#include <QMouseEvent>
#include <QTemporaryDir>
#include <QTest>
#include <QWidget>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/file_sys/program_metadata.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/k_transfer_memory.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/memory.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/frontend/emulated_devices.h"
#include "hid_core/hid_core.h"
#include "hid_core/resources/applet_resource.h"
#include "hid_core/resources/mouse/jcms.h"
#include "hid_core/resources/mouse/nmouse.h"
#include "hid_core/resources/npad/npad.h"
#include "hid_core/resources/shared_memory_format.h"
#include "hid_core/resources/six_axis/six_axis.h"
#include "input_common/drivers/mouse.h"
#include "input_common/main.h"
#include "lichii/bootmanager.h"
#include "lichii/main_window.h"
#include "qt_common/qt_common.h"
#include "qt_common/render/emu_thread.h"

void MainWindow::OnLoadComplete() {}
void MainWindow::OnExecuteProgram(std::size_t) {}
void MainWindow::OnExit() {}
void MainWindow::OnTasStateChanged() {}

namespace {

void SendMouse(QWidget& widget, QEvent::Type type, const QPointF& local, Qt::MouseButton button,
               Qt::MouseButtons buttons, Qt::MouseEventSource source = Qt::MouseEventNotSynthesized,
               bool flush = true) {
    const auto global = QPointF{widget.mapToGlobal(local.toPoint())};
    QMouseEvent event{type, local, local, global, button, buttons, Qt::NoModifier, source};
    QApplication::sendEvent(&widget, &event);
    if (flush) {
        QCoreApplication::processEvents();
    }
}

void SendHover(QWidget& widget, const QPointF& local) {
    const auto global = QPointF{widget.mapToGlobal(local.toPoint())};
    QHoverEvent event{QEvent::HoverMove, local, global, local};
    QApplication::sendEvent(&widget, &event);
}

class Environment final {
public:
    Environment() {
        const auto old_nand = Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir);
        const auto old_sdmc = Common::FS::GetEdenPath(Common::FS::EdenPath::SDMCDir);
        const std::filesystem::path root{temp.path().toStdU16String()};
        std::filesystem::create_directories(root / "sdmc");
        Common::FS::SetEdenPath(Common::FS::EdenPath::NANDDir, root);
        Common::FS::SetEdenPath(Common::FS::EdenPath::SDMCDir, root / "sdmc");
        restore_paths = [old_nand, old_sdmc] {
            Common::FS::SetEdenPath(Common::FS::EdenPath::NANDDir, old_nand);
            Common::FS::SetEdenPath(Common::FS::EdenPath::SDMCDir, old_sdmc);
        };
        old_panning = Settings::values.mouse_panning.GetValue();
        Settings::values.mouse_panning.SetValue(false);
        old_mouse_enabled = Settings::values.mouse_enabled.GetValue();
        Settings::values.mouse_enabled.SetValue(false);
        old_backend = Settings::values.renderer_backend.GetValue();
        Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
        old_multicore = Settings::values.use_multi_core.GetValue();
        Settings::values.use_multi_core.SetValue(false);
        old_memory = Settings::values.memory_layout_mode.GetValue();
        Settings::values.memory_layout_mode.SetValue(Settings::MemoryLayout::Memory_4Gb);
    }

    ~Environment() {
        Settings::values.memory_layout_mode.SetValue(old_memory);
        Settings::values.use_multi_core.SetValue(old_multicore);
        Settings::values.renderer_backend.SetValue(old_backend);
        Settings::values.mouse_enabled.SetValue(old_mouse_enabled);
        Settings::values.mouse_panning.SetValue(old_panning);
        restore_paths();
    }

    bool Valid() const {
        return temp.isValid();
    }

private:
    QTemporaryDir temp;
    std::function<void()> restore_paths;
    bool old_panning{};
    bool old_mouse_enabled{};
    Settings::RendererBackend old_backend{};
    bool old_multicore{};
    Settings::MemoryLayout old_memory{};
};

} // namespace

class RenderMouseTests final : public QObject {
    Q_OBJECT

private slots:
    void SyntheticMouseEventsReachEmulatedDevices() {
        Environment environment;
        QVERIFY(environment.Valid());

        auto input = std::make_shared<InputCommon::InputSubsystem>();
        QtCommon::system = std::make_unique<Core::System>();
        QtCommon::emu_thread = std::make_unique<EmuThread>();
        GRenderWindow window(nullptr, input);
        window.resize(1280, 720);
        window.OnFramebufferSizeChanged();
        window.show();
        window.activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QTRY_VERIFY(window.isActiveWindow());

        auto& hid = QtCommon::system->HIDCore();
        auto* devices = hid.GetEmulatedDevices();
        devices->ReloadFromSettings();

        SendMouse(window, QEvent::MouseMove, QPointF{320, 180}, Qt::NoButton, Qt::NoButton);
        const auto moved = devices->GetMousePosition();
        QVERIFY(std::abs(moved.x - 0.25f) < 0.01f);
        QVERIFY(std::abs(moved.y - 0.25f) < 0.01f);
        QVERIFY(hid.IsNmouseHostActive());

        SendMouse(window, QEvent::MouseButtonPress, QPointF{400, 200}, Qt::LeftButton,
                  Qt::LeftButton);
        QVERIFY(devices->GetMouseButtons().left != 0);
        const auto pressed = devices->GetMousePosition();
        QVERIFY(std::abs(pressed.x - 400.0f / 1280.0f) < 0.01f);
        QVERIFY(std::abs(pressed.y - 200.0f / 720.0f) < 0.01f);

        SendMouse(window, QEvent::MouseButtonRelease, QPointF{400, 200}, Qt::LeftButton,
                  Qt::NoButton);
        QVERIFY(devices->GetMouseButtons().left == 0);

        SendMouse(window, QEvent::MouseMove, QPointF{1000, 600}, Qt::NoButton, Qt::NoButton,
                  Qt::MouseEventSynthesizedBySystem);
        const auto ignored = devices->GetMousePosition();
        QVERIFY(std::abs(ignored.x - 400.0f / 1280.0f) < 0.01f);
        QVERIFY(std::abs(ignored.y - 200.0f / 720.0f) < 0.01f);
    }

    void HoverDoesNotDoubleCountMousePanning() {
        Environment environment;
        QVERIFY(environment.Valid());
        Settings::values.mouse_panning.SetValue(true);

        auto input = std::make_shared<InputCommon::InputSubsystem>();
        QtCommon::system = std::make_unique<Core::System>();
        QtCommon::emu_thread = std::make_unique<EmuThread>();
        GRenderWindow window(nullptr, input);
        window.resize(1280, 720);
        window.OnFramebufferSizeChanged();
        window.show();
        window.activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QTRY_VERIFY(window.isActiveWindow());
        window.installEventFilter(&window);
        window.setAttribute(Qt::WA_Hover, true);

        SendMouse(window, QEvent::MouseMove, QPointF{650, 360}, Qt::NoButton, Qt::NoButton,
                  Qt::MouseEventNotSynthesized, false);
        SendHover(window, QPointF{650, 360});
        QCoreApplication::processEvents();

        const PadIdentifier panning_identifier{.guid = Common::UUID{}, .port = 0, .pad = 0};
        auto* mouse = input->GetMouse();
        mouse->NotifyChanged();
        QVERIFY(std::abs(mouse->GetAxis(panning_identifier, 0) - 0.5f) < 0.01f);

        SendHover(window, QPointF{660, 360});
        mouse->NotifyChanged();
        QVERIFY(mouse->GetAxis(panning_identifier, 0) > 1.0f);
    }

    void SyntheticQtMouseReachesSelectedJoyCon2Side() {
        using namespace Service::HID;
        using Core::HID::NpadButton;
        using Core::HID::NpadIdType;
        using Core::HID::NpadStyleIndex;
        using Core::HID::NpadStyleSet;

        Environment environment;
        QVERIFY(environment.Valid());

        auto input = std::make_shared<InputCommon::InputSubsystem>();
        QtCommon::system = std::make_unique<Core::System>();
        QtCommon::emu_thread = std::make_unique<EmuThread>();
        GRenderWindow window(nullptr, input);
        window.resize(1280, 720);
        window.OnFramebufferSizeChanged();
        window.show();
        window.activateWindow();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QTRY_VERIFY(window.isActiveWindow());

        auto& system = *QtCommon::system;
        QVERIFY(system.Initialize());
        auto& kernel = system.Kernel();
        Kernel::KThread bootstrap{kernel};
        QVERIFY(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(&bootstrap);
        QVERIFY(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
        SCOPE_EXIT {
            system.ShutdownMainProcess();
            kernel.SetCurrentEmuThread(nullptr);
            kernel.UnregisterKernelObject(&bootstrap);
        };
        auto* process = Kernel::KProcess::Create(kernel);
        QVERIFY(process);
        QVERIFY(process->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {}, 0)
                    .IsSuccess());
        Kernel::KProcess::Register(kernel, process);
        SCOPE_EXIT {
            process->Close(kernel);
        };
        Kernel::KThread client{kernel};
        Kernel::KAutoObject::Create(&client);
        QVERIFY(Kernel::KThread::InitializeDummyThread(system, &client, process).IsSuccess());
        kernel.SetCurrentEmuThread(&client);
        SCOPE_EXIT {
            kernel.SetCurrentEmuThread(&bootstrap);
            process->UnregisterThread(kernel, &client);
            process->Close(kernel);
            kernel.UnregisterKernelObject(&client);
        };
        Kernel::KProcessAddress heap{};
        QVERIFY(process->GetPageTable().SetMaxHeapSize(0x200000).IsSuccess());
        QVERIFY(process->GetPageTable().SetHeapSize(&heap, 0x200000).IsSuccess());
        const auto transfer = [&](u64 address, u64 size) -> Kernel::KTransferMemory* {
            auto* object = Kernel::KTransferMemory::Create(kernel);
            if (!object) {
                return nullptr;
            }
            if (object->Initialize(kernel, address, size, Kernel::Svc::MemoryPermission::None)
                    .IsFailure()) {
                object->Close(kernel);
                return nullptr;
            }
            Kernel::KTransferMemory::Register(kernel, object);
            return object;
        };
        const u64 sensor_base = GetInteger(heap);
        const u64 pointer_base = sensor_base + JcmsTransferMemorySize;
        auto* sensor = transfer(sensor_base, JcmsTransferMemorySize);
        QVERIFY(sensor);
        SCOPE_EXIT {
            sensor->Close(kernel);
        };
        auto* pointer = transfer(pointer_base, 0x9000);
        QVERIFY(pointer);
        SCOPE_EXIT {
            pointer->Close(kernel);
        };
        const auto aruid = process->GetProcessId();
        auto& hid = system.HIDCore();
        hid.GetEmulatedDevices()->ReloadFromSettings();
        Service::KernelHelpers::ServiceContext context{system, "qt-render-mouse"};
        auto applets = std::make_shared<AppletResource>(system);
        std::recursive_mutex mutex;
        auto nmouse = std::make_shared<Nmouse>(hid);
        auto jcms = std::make_shared<Jcms>(hid);
        auto npad = std::make_shared<NPad>(hid, context);
        npad->SetNpadExternals(applets, &mutex, std::make_shared<HandheldConfig>(), nullptr, nullptr,
                               nullptr, nmouse, jcms);
        QVERIFY(applets->RegisterAppletResourceUserId(aruid, true).IsSuccess());
        QVERIFY(applets->CreateAppletResource(aruid).IsSuccess());
        QVERIFY(npad->RegisterAppletResourceUserId(aruid).IsSuccess());
        QVERIFY(npad->ActivateNpadResource(aruid).IsSuccess());
        QVERIFY(npad->Activate().IsSuccess());
        QVERIFY(npad->Activate(aruid).IsSuccess());
        applets->EnablePadInput(aruid, true);
        SixAxis motion{hid, npad};
        motion.SetAppletResource(applets, &mutex);
        QVERIFY(motion.Activate().IsSuccess());
        SharedMemoryFormat* shared{};
        QVERIFY(applets->GetSharedMemoryFormat(&shared, aruid).IsSuccess());
        auto& state = shared->npad.npad_entry[0].internal_state;
        constexpr auto player = NpadIdType::Player1;
        auto* controller = hid.GetEmulatedController(player);
        controller->Disconnect();
        Kernel::KReadableEvent* event{};
        QVERIFY(npad->AcquireNpadStyleSetUpdateEventHandle(kernel, aruid, &event, player).IsSuccess());
        const auto sample = [&] {
            system.CoreTiming().AddTicks(30'000'000);
            npad->OnUpdate(kernel);
            motion.OnUpdate(system.CoreTiming());
        };
        const auto read = [&]<typename T>(u64 address, T& dest) {
            QVERIFY(process->GetMemory().ReadBlock(address, &dest, sizeof(dest)));
        };
        JcmsTransferMemoryLayout sensors;
        NmouseWire::DeviceLifo cursor;
        QVERIFY(jcms->Initialize(aruid, JcmsTransferMemorySize, sensor, JcmsHand::Left).IsSuccess());
        QVERIFY(nmouse->Initialize(aruid, *pointer, 0x9000, 800, 600, true).IsSuccess());
        QVERIFY(jcms->SetStarted(aruid, 0, true).IsSuccess());
        QVERIFY(jcms->SetStarted(aruid, 0x100, true).IsSuccess());
        hid.SetNmouseHostActive(true);
        for (const bool left : {true, false}) {
            const auto legacy = left ? NpadStyleSet::JoyLeft : NpadStyleSet::JoyRight;
            const auto single = static_cast<NpadStyleSet>(left ? 0x2000 : 0x4000);
            const auto side = left ? NpadStyleIndex::JoyconLeft : NpadStyleIndex::JoyconRight;
            const auto& pad = left ? state.joy_left_lifo : state.joy_right_lifo;
            const auto& hand = sensors.rings[left ? 0 : 1];
            const auto& other = sensors.rings[left ? 1 : 0];
            controller->Disconnect();
            QVERIFY(npad->SetSupportedNpadStyleSet(kernel, aruid, single).IsSuccess());
            controller->EnableConfiguration();
            controller->SetNpadStyleIndex(side);
            controller->Connect(true);
            controller->DisableConfiguration();
            QVERIFY(controller->IsConnected());
            sample();
            sample();
            SendMouse(window, QEvent::MouseMove, QPointF{640, 360}, Qt::NoButton, Qt::NoButton);
            sample();
            SendMouse(window, QEvent::MouseMove, QPointF{800, 450}, Qt::NoButton, Qt::NoButton);
            SendMouse(window, QEvent::MouseButtonPress, QPointF{800, 450}, Qt::LeftButton,
                      Qt::LeftButton);
            SendMouse(window, QEvent::MouseButtonPress, QPointF{800, 450}, Qt::RightButton,
                      Qt::LeftButton | Qt::RightButton);
            sample();
            read(sensor_base, sensors);
            const auto hand_state = hand.ReadCurrentEntry().state;
            const auto other_state = other.ReadCurrentEntry().state;
            NmouseWire::Info info{};
            read(pointer_base + NmouseWire::InfoOffset, info);
            read(pointer_base + NmouseWire::LifoOffset, cursor);
            const auto cursor_state = cursor.ReadCurrentEntry().state;
            QVERIFY(hand_state.attributes == 3);
            QVERIFY(hand_state.dx == 400);
            QVERIFY(hand_state.dy == 300);
            QVERIFY(other_state.attributes == 0);
            QVERIFY(info.type_set == (left ? 2u : 4u));
            QVERIFY(cursor_state.attributes == 3);
            QVERIFY(cursor_state.x == 500);
            QVERIFY(cursor_state.y == 375);
            QVERIFY(cursor_state.buttons == 3);
            const auto clicks = left ? NpadButton::L | NpadButton::ZL : NpadButton::R | NpadButton::ZR;
            QVERIFY(pad.ReadCurrentEntry().state.npad_buttons.raw == clicks);
            SendMouse(window, QEvent::MouseButtonRelease, QPointF{800, 450}, Qt::LeftButton,
                      Qt::RightButton);
            SendMouse(window, QEvent::MouseButtonRelease, QPointF{800, 450}, Qt::RightButton,
                      Qt::NoButton);
            sample();
            QVERIFY(pad.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::None);
            controller->Disconnect();
        }
    }
};

QTEST_MAIN(RenderMouseTests)
#include "render_mouse.moc"

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif
