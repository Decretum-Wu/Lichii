// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-FileCopyrightText: GPL-2.0-or-later

#include <QMetaObject>
#include <QWidget>

#include "common/settings_input.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "lichii/util/controller_navigation.h"

namespace {
constexpr int RepeatInitialDelayMs = 360;
constexpr int RepeatIntervalMs = 110;
} // namespace

ControllerNavigation::ControllerNavigation(Core::HID::HIDCore& hid_core, QWidget* parent)
    : QObject(parent) {
    repeat_delay_timer.setSingleShot(true);
    repeat_delay_timer.setInterval(RepeatInitialDelayMs);
    repeat_interval_timer.setInterval(RepeatIntervalMs);
    connect(&repeat_delay_timer, &QTimer::timeout, this, [this] {
        std::optional<ControllerNavAction> dir;
        {
            std::scoped_lock lock{mutex};
            dir = held_direction;
        }
        if (dir.has_value() && Settings::values.controller_navigation) {
            DispatchAction(*dir);
            repeat_interval_timer.start();
        }
    });
    connect(&repeat_interval_timer, &QTimer::timeout, this, [this] {
        std::optional<ControllerNavAction> dir;
        {
            std::scoped_lock lock{mutex};
            dir = held_direction;
        }
        if (dir.has_value() && Settings::values.controller_navigation) {
            DispatchAction(*dir);
        } else {
            repeat_interval_timer.stop();
        }
    });

    player1_controller = hid_core.GetEmulatedController(Core::HID::NpadIdType::Player1);
    handheld_controller = hid_core.GetEmulatedController(Core::HID::NpadIdType::Handheld);
    Core::HID::ControllerUpdateCallback engine_callback{
        .on_change = [this](Core::HID::ControllerTriggerType type) { ControllerUpdateEvent(type); },
        .is_npad_service = false,
    };
    player1_callback_key = player1_controller->SetCallback(engine_callback);
    handheld_callback_key = handheld_controller->SetCallback(engine_callback);
    is_controller_set = true;
}

ControllerNavigation::~ControllerNavigation() {
    UnloadController();
}

void ControllerNavigation::UnloadController() {
    StopRepeat();
    if (is_controller_set) {
        player1_controller->DeleteCallback(player1_callback_key);
        handheld_controller->DeleteCallback(handheld_callback_key);
        is_controller_set = false;
    }
}

void ControllerNavigation::SetRepeatEnabled(bool enabled) {
    {
        std::scoped_lock lock{mutex};
        repeat_enabled = enabled;
    }
    if (!enabled) {
        StopRepeat();
    }
}

std::optional<Qt::Key> ControllerNavigation::KeyForAction(ControllerNavAction action) {
    switch (action) {
    case ControllerNavAction::Up:
        return Qt::Key_Up;
    case ControllerNavAction::Down:
        return Qt::Key_Down;
    case ControllerNavAction::Left:
        return Qt::Key_Left;
    case ControllerNavAction::Right:
        return Qt::Key_Right;
    case ControllerNavAction::Confirm:
        return Qt::Key_Enter;
    case ControllerNavAction::Back:
        return Qt::Key_Escape;
    default:
        return std::nullopt;
    }
}

void ControllerNavigation::DispatchAction(ControllerNavAction action) {
    if (const auto key = KeyForAction(action); key.has_value()) {
        emit TriggerKeyboardEvent(*key);
    }
    emit TriggerAction(action);
}

void ControllerNavigation::StopRepeat() {
    {
        std::scoped_lock lock{mutex};
        held_direction.reset();
    }
    QMetaObject::invokeMethod(
        this,
        [this] {
            repeat_delay_timer.stop();
            repeat_interval_timer.stop();
        },
        Qt::QueuedConnection);
}

void ControllerNavigation::UpdateHeldDirection(std::optional<ControllerNavAction> direction) {
    if (!repeat_enabled) {
        return;
    }
    if (held_direction == direction) {
        return;
    }
    held_direction = direction;
    QMetaObject::invokeMethod(
        this,
        [this, has_dir = direction.has_value()] {
            repeat_interval_timer.stop();
            if (has_dir) {
                repeat_delay_timer.start();
            } else {
                repeat_delay_timer.stop();
            }
        },
        Qt::QueuedConnection);
}

void ControllerNavigation::TriggerButton(Settings::NativeButton::Values native_button, Qt::Key key,
                                         ControllerNavAction action) {
    if (button_values[native_button].value && !button_values[native_button].locked) {
        emit TriggerKeyboardEvent(key);
        emit TriggerAction(action);
    }
}

void ControllerNavigation::TriggerExtraButton(Settings::NativeButton::Values native_button,
                                              ControllerNavAction action) {
    if (button_values[native_button].value && !button_values[native_button].locked) {
        emit TriggerAction(action);
    }
}

void ControllerNavigation::ControllerUpdateEvent(Core::HID::ControllerTriggerType type) {
    std::scoped_lock lock{mutex};
    if (!Settings::values.controller_navigation) {
        return;
    }
    if (type == Core::HID::ControllerTriggerType::Button) {
        ControllerUpdateButton();
        return;
    }

    if (type == Core::HID::ControllerTriggerType::Stick) {
        ControllerUpdateStick();
        return;
    }
}

void ControllerNavigation::ControllerUpdateButton() {
    const auto controller_type = player1_controller->GetNpadStyleIndex();
    const auto& player1_buttons = player1_controller->GetButtonsValues();
    const auto& handheld_buttons = handheld_controller->GetButtonsValues();

    for (std::size_t i = 0; i < player1_buttons.size(); ++i) {
        const bool button = player1_buttons[i].value || handheld_buttons[i].value;
        // Trigger only once
        button_values[i].locked = button == button_values[i].value;
        button_values[i].value = button;
    }

    std::optional<ControllerNavAction> active_dpad{};
    switch (controller_type) {
    case Core::HID::NpadStyleIndex::Fullkey:
    case Core::HID::NpadStyleIndex::JoyconDual:
    case Core::HID::NpadStyleIndex::Handheld:
    case Core::HID::NpadStyleIndex::GameCube:
        TriggerButton(Settings::NativeButton::A, Qt::Key_Enter, ControllerNavAction::Confirm);
        TriggerButton(Settings::NativeButton::B, Qt::Key_Escape, ControllerNavAction::Back);
        TriggerButton(Settings::NativeButton::DDown, Qt::Key_Down, ControllerNavAction::Down);
        TriggerButton(Settings::NativeButton::DLeft, Qt::Key_Left, ControllerNavAction::Left);
        TriggerButton(Settings::NativeButton::DRight, Qt::Key_Right, ControllerNavAction::Right);
        TriggerButton(Settings::NativeButton::DUp, Qt::Key_Up, ControllerNavAction::Up);
        TriggerExtraButton(Settings::NativeButton::X, ControllerNavAction::ContextMenu);
        TriggerExtraButton(Settings::NativeButton::Plus, ControllerNavAction::Settings);
        TriggerExtraButton(Settings::NativeButton::Y, ControllerNavAction::Search);
        TriggerExtraButton(Settings::NativeButton::L, ControllerNavAction::PagePrev);
        TriggerExtraButton(Settings::NativeButton::R, ControllerNavAction::PageNext);
        if (button_values[Settings::NativeButton::DDown].value) {
            active_dpad = ControllerNavAction::Down;
        } else if (button_values[Settings::NativeButton::DUp].value) {
            active_dpad = ControllerNavAction::Up;
        } else if (button_values[Settings::NativeButton::DLeft].value) {
            active_dpad = ControllerNavAction::Left;
        } else if (button_values[Settings::NativeButton::DRight].value) {
            active_dpad = ControllerNavAction::Right;
        }
        break;
    case Core::HID::NpadStyleIndex::JoyconLeft:
        TriggerButton(Settings::NativeButton::DDown, Qt::Key_Enter, ControllerNavAction::Confirm);
        TriggerButton(Settings::NativeButton::DLeft, Qt::Key_Escape, ControllerNavAction::Back);
        TriggerExtraButton(Settings::NativeButton::DUp, ControllerNavAction::ContextMenu);
        TriggerExtraButton(Settings::NativeButton::Minus, ControllerNavAction::Search);
        TriggerExtraButton(Settings::NativeButton::SLLeft, ControllerNavAction::PagePrev);
        TriggerExtraButton(Settings::NativeButton::SRLeft, ControllerNavAction::PageNext);
        break;
    case Core::HID::NpadStyleIndex::JoyconRight:
        TriggerButton(Settings::NativeButton::X, Qt::Key_Enter, ControllerNavAction::Confirm);
        TriggerButton(Settings::NativeButton::A, Qt::Key_Escape, ControllerNavAction::Back);
        TriggerExtraButton(Settings::NativeButton::Y, ControllerNavAction::ContextMenu);
        TriggerExtraButton(Settings::NativeButton::Plus, ControllerNavAction::Search);
        TriggerExtraButton(Settings::NativeButton::SLRight, ControllerNavAction::PagePrev);
        TriggerExtraButton(Settings::NativeButton::SRRight, ControllerNavAction::PageNext);
        break;
    default:
        break;
    }

    const auto& lstick = stick_values[Settings::NativeAnalog::LStick];
    if (!lstick.down && !lstick.up && !lstick.left && !lstick.right) {
        UpdateHeldDirection(active_dpad);
    }
}

void ControllerNavigation::ControllerUpdateStick() {
    const auto controller_type = player1_controller->GetNpadStyleIndex();
    const auto& player1_sticks = player1_controller->GetSticksValues();
    const auto& handheld_sticks = handheld_controller->GetSticksValues();
    bool update = false;

    for (std::size_t i = 0; i < player1_sticks.size(); ++i) {
        const Common::Input::StickStatus stick{
            .left = player1_sticks[i].left || handheld_sticks[i].left,
            .right = player1_sticks[i].right || handheld_sticks[i].right,
            .up = player1_sticks[i].up || handheld_sticks[i].up,
            .down = player1_sticks[i].down || handheld_sticks[i].down,
        };
        // Trigger only once
        if (stick.down != stick_values[i].down || stick.left != stick_values[i].left ||
            stick.right != stick_values[i].right || stick.up != stick_values[i].up) {
            update = true;
        }
        stick_values[i] = stick;
    }

    if (!update) {
        return;
    }

    std::optional<ControllerNavAction> direction{};
    switch (controller_type) {
    case Core::HID::NpadStyleIndex::Fullkey:
    case Core::HID::NpadStyleIndex::JoyconDual:
    case Core::HID::NpadStyleIndex::Handheld:
    case Core::HID::NpadStyleIndex::GameCube:
        if (stick_values[Settings::NativeAnalog::LStick].down) {
            direction = ControllerNavAction::Down;
        } else if (stick_values[Settings::NativeAnalog::LStick].left) {
            direction = ControllerNavAction::Left;
        } else if (stick_values[Settings::NativeAnalog::LStick].right) {
            direction = ControllerNavAction::Right;
        } else if (stick_values[Settings::NativeAnalog::LStick].up) {
            direction = ControllerNavAction::Up;
        }
        break;
    case Core::HID::NpadStyleIndex::JoyconLeft:
        if (stick_values[Settings::NativeAnalog::LStick].left) {
            direction = ControllerNavAction::Down;
        } else if (stick_values[Settings::NativeAnalog::LStick].up) {
            direction = ControllerNavAction::Left;
        } else if (stick_values[Settings::NativeAnalog::LStick].down) {
            direction = ControllerNavAction::Right;
        } else if (stick_values[Settings::NativeAnalog::LStick].right) {
            direction = ControllerNavAction::Up;
        }
        break;
    case Core::HID::NpadStyleIndex::JoyconRight:
        if (stick_values[Settings::NativeAnalog::RStick].right) {
            direction = ControllerNavAction::Down;
        } else if (stick_values[Settings::NativeAnalog::RStick].down) {
            direction = ControllerNavAction::Left;
        } else if (stick_values[Settings::NativeAnalog::RStick].up) {
            direction = ControllerNavAction::Right;
        } else if (stick_values[Settings::NativeAnalog::RStick].left) {
            direction = ControllerNavAction::Up;
        }
        break;
    default:
        break;
    }

    UpdateHeldDirection(direction);
    if (direction.has_value()) {
        DispatchAction(*direction);
    }
}
