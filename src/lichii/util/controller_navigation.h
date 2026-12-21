// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-FileCopyrightText: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <optional>

#include <QKeyEvent>
#include <QObject>
#include <QTimer>

#include "common/input.h"
#include "common/settings_input.h"

namespace Core::HID {
using ButtonValues = std::array<Common::Input::ButtonStatus, Settings::NativeButton::NumButtons>;
using SticksValues = std::array<Common::Input::StickStatus, Settings::NativeAnalog::NumAnalogs>;
enum class ControllerTriggerType;
class EmulatedController;
class HIDCore;
} // namespace Core::HID

enum class ControllerNavAction {
    Up,
    Down,
    Left,
    Right,
    Confirm,
    Back,
    ContextMenu,
    Search,
    PagePrev,
    PageNext,
    Settings,
    ExitBigPicture,
};

class ControllerNavigation : public QObject {
    Q_OBJECT

public:
    explicit ControllerNavigation(Core::HID::HIDCore& hid_core, QWidget* parent = nullptr);
    ~ControllerNavigation() override;

    /// Disables events from the emulated controller
    void UnloadController();

    /// Enables held-direction auto-repeat (for Big Picture scrolling).
    void SetRepeatEnabled(bool enabled);

    /// Emits a navigation action directly (used for virtual controller input and tests).
    void DispatchAction(ControllerNavAction action);

signals:
    void TriggerKeyboardEvent(Qt::Key key);
    void TriggerAction(ControllerNavAction action);

private:
    void TriggerButton(Settings::NativeButton::Values native_button, Qt::Key key,
                       ControllerNavAction action);
    void TriggerExtraButton(Settings::NativeButton::Values native_button,
                            ControllerNavAction action);
    void ControllerUpdateEvent(Core::HID::ControllerTriggerType type);

    void ControllerUpdateButton();
    void ControllerUpdateStick();
    void UpdateHeldDirection(std::optional<ControllerNavAction> direction);
    void StopRepeat();

    static std::optional<Qt::Key> KeyForAction(ControllerNavAction action);

    Core::HID::ButtonValues button_values{};
    Core::HID::SticksValues stick_values{};

    int player1_callback_key{};
    int handheld_callback_key{};
    bool is_controller_set{};
    bool repeat_enabled{};
    std::optional<ControllerNavAction> held_direction{};
    QTimer repeat_delay_timer;
    QTimer repeat_interval_timer;
    mutable std::mutex mutex;
    Core::HID::EmulatedController* player1_controller;
    Core::HID::EmulatedController* handheld_controller;
};
