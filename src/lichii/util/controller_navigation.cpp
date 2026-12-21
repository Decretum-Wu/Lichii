// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QMetaObject>
#include <QWidget>

#include "common/settings_input.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "lichii/util/controller_navigation.h"

namespace {
constexpr int RepeatInitialDelayMs = 360;
constexpr int RepeatIntervalMs = 110;
constexpr auto GuideMaxTapDuration = std::chrono::milliseconds(800);
} // namespace

ControllerNavigation::ControllerNavigation(Core::HID::HIDCore& hid_core, QWidget* parent)
    : QObject(parent) {
    repeat_delay_timer.setSingleShot(true);
    repeat_delay_timer.setInterval(RepeatInitialDelayMs);
    repeat_interval_timer.setInterval(RepeatIntervalMs);
    connect(&repeat_delay_timer, &QTimer::timeout, this, [this] {
        std::optional<ControllerNavAction> dir;
        bool bp = false;
        {
            std::scoped_lock lock{mutex};
            dir = held_direction;
            bp = big_picture_enabled;
        }
        if (bp && dir.has_value() && Settings::values.controller_navigation) {
            emit TriggerAction(*dir);
            repeat_interval_timer.start();
        }
    });
    connect(&repeat_interval_timer, &QTimer::timeout, this, [this] {
        std::optional<ControllerNavAction> dir;
        bool bp = false;
        {
            std::scoped_lock lock{mutex};
            dir = held_direction;
            bp = big_picture_enabled;
        }
        if (bp && dir.has_value() && Settings::values.controller_navigation) {
            emit TriggerAction(*dir);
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

void ControllerNavigation::SetBigPictureEnabled(bool enabled) {
    {
        std::scoped_lock lock{mutex};
        big_picture_enabled = enabled;
        home_pressed = false;
        home_chord_used = false;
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
    if (!big_picture_enabled) {
        if (const auto key = KeyForAction(action); key.has_value()) {
            emit TriggerKeyboardEvent(*key);
        }
        return;
    }
    emit TriggerAction(action);
}

void ControllerNavigation::StopRepeat() {
    {
        std::scoped_lock lock{mutex};
        held_dpad.reset();
        held_stick.reset();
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

void ControllerNavigation::UpdateHeldDpad(std::optional<ControllerNavAction> direction) {
    held_dpad = direction;
    SyncHeldDirection();
}

void ControllerNavigation::UpdateHeldStick(std::optional<ControllerNavAction> direction) {
    held_stick = direction;
    SyncHeldDirection();
}

void ControllerNavigation::SyncHeldDirection() {
    if (!big_picture_enabled) {
        return;
    }
    const auto combined = held_dpad.has_value() ? held_dpad : held_stick;
    if (held_direction == combined) {
        return;
    }
    held_direction = combined;
    QMetaObject::invokeMethod(
        this,
        [this, active = combined.has_value()] {
            repeat_interval_timer.stop();
            if (active) {
                repeat_delay_timer.start();
            } else {
                repeat_delay_timer.stop();
            }
        },
        Qt::QueuedConnection);
}

void ControllerNavigation::QueueAction(ControllerNavAction action) {
    QMetaObject::invokeMethod(
        this, [this, action] { emit TriggerAction(action); }, Qt::QueuedConnection);
}

void ControllerNavigation::QueueKeyboardEvent(Qt::Key key) {
    QMetaObject::invokeMethod(
        this, [this, key] { emit TriggerKeyboardEvent(key); }, Qt::QueuedConnection);
}

void ControllerNavigation::TriggerButton(Settings::NativeButton::Values native_button, Qt::Key key,
                                         ControllerNavAction action) {
    if (button_values[native_button].value && !button_values[native_button].locked) {
        if (big_picture_enabled) {
            QueueAction(action);
        } else {
            QueueKeyboardEvent(key);
        }
    }
}

void ControllerNavigation::TriggerExtraButton(Settings::NativeButton::Values native_button,
                                              ControllerNavAction action) {
    if (big_picture_enabled && button_values[native_button].value &&
        !button_values[native_button].locked) {
        QueueAction(action);
    }
}

void ControllerNavigation::ControllerUpdateEvent(Core::HID::ControllerTriggerType type) {
    std::scoped_lock lock{mutex};
    if (!Settings::values.controller_navigation && !big_picture_enabled) {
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

    bool any_other_button_held = false;
    for (std::size_t i = 0; i < player1_buttons.size(); ++i) {
        const bool button = player1_buttons[i].value || handheld_buttons[i].value;
        // Trigger only once
        button_values[i].locked = button == button_values[i].value;
        button_values[i].value = button;
        if (button && i != Settings::NativeButton::Home) {
            any_other_button_held = true;
        }
    }

    if (big_picture_enabled) {
        const bool home_now = button_values[Settings::NativeButton::Home].value;
        if (home_now) {
            if (!home_pressed) {
                home_pressed = true;
                home_chord_used = any_other_button_held;
                home_press_time = std::chrono::steady_clock::now();
            } else if (any_other_button_held) {
                home_chord_used = true;
            }
            // Never emit ordinary navigation while Home/Guide is held in Big Picture.
            held_dpad.reset();
            held_stick.reset();
            SyncHeldDirection();
            return;
        }
        if (home_pressed) {
            const bool solo_tap =
                !home_chord_used &&
                (std::chrono::steady_clock::now() - home_press_time) <= GuideMaxTapDuration;
            home_pressed = false;
            home_chord_used = false;
            if (solo_tap) {
                QueueAction(ControllerNavAction::Guide);
                return;
            }
        }
    } else {
        home_pressed = false;
        home_chord_used = false;
    }

    if (!Settings::values.controller_navigation) {
        held_dpad.reset();
        held_stick.reset();
        SyncHeldDirection();
        return;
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
        TriggerExtraButton(Settings::NativeButton::Minus, ControllerNavAction::Settings);
        TriggerExtraButton(Settings::NativeButton::SLLeft, ControllerNavAction::PagePrev);
        TriggerExtraButton(Settings::NativeButton::SRLeft, ControllerNavAction::PageNext);
        break;
    case Core::HID::NpadStyleIndex::JoyconRight:
        TriggerButton(Settings::NativeButton::X, Qt::Key_Enter, ControllerNavAction::Confirm);
        TriggerButton(Settings::NativeButton::A, Qt::Key_Escape, ControllerNavAction::Back);
        TriggerExtraButton(Settings::NativeButton::Y, ControllerNavAction::ContextMenu);
        TriggerExtraButton(Settings::NativeButton::Plus, ControllerNavAction::Settings);
        TriggerExtraButton(Settings::NativeButton::SLRight, ControllerNavAction::PagePrev);
        TriggerExtraButton(Settings::NativeButton::SRRight, ControllerNavAction::PageNext);
        break;
    default:
        break;
    }

    UpdateHeldDpad(active_dpad);
}

void ControllerNavigation::ControllerUpdateStick() {
    if (!Settings::values.controller_navigation || home_pressed) {
        return;
    }
    const auto controller_type = player1_controller->GetNpadStyleIndex();
    const auto& player1_sticks = player1_controller->GetSticksValues();
    const auto& handheld_sticks = handheld_controller->GetSticksValues();
    std::optional<ControllerNavAction> active_stick{};

    for (std::size_t i = 0; i < player1_sticks.size(); ++i) {
        const auto& stick = player1_sticks[i].down || player1_sticks[i].left ||
                                    player1_sticks[i].right || player1_sticks[i].up
                                ? player1_sticks[i]
                                : handheld_sticks[i];
        stick_values[i].down = stick.down && !stick_values[i].down;
        stick_values[i].left = stick.left && !stick_values[i].left;
        stick_values[i].right = stick.right && !stick_values[i].right;
        stick_values[i].up = stick.up && !stick_values[i].up;

        const auto emit_dir = [this](Qt::Key key, ControllerNavAction action) {
            if (big_picture_enabled) {
                QueueAction(action);
            } else {
                QueueKeyboardEvent(key);
            }
        };

        if (i == Settings::NativeAnalog::LStick) {
            switch (controller_type) {
            case Core::HID::NpadStyleIndex::Fullkey:
            case Core::HID::NpadStyleIndex::JoyconDual:
            case Core::HID::NpadStyleIndex::Handheld:
            case Core::HID::NpadStyleIndex::GameCube:
                if (stick_values[i].down) {
                    emit_dir(Qt::Key_Down, ControllerNavAction::Down);
                } else if (stick_values[i].left) {
                    emit_dir(Qt::Key_Left, ControllerNavAction::Left);
                } else if (stick_values[i].right) {
                    emit_dir(Qt::Key_Right, ControllerNavAction::Right);
                } else if (stick_values[i].up) {
                    emit_dir(Qt::Key_Up, ControllerNavAction::Up);
                }
                if (stick.down) {
                    active_stick = ControllerNavAction::Down;
                } else if (stick.left) {
                    active_stick = ControllerNavAction::Left;
                } else if (stick.right) {
                    active_stick = ControllerNavAction::Right;
                } else if (stick.up) {
                    active_stick = ControllerNavAction::Up;
                }
                break;
            case Core::HID::NpadStyleIndex::JoyconLeft:
                if (stick_values[i].left) {
                    emit_dir(Qt::Key_Down, ControllerNavAction::Down);
                } else if (stick_values[i].up) {
                    emit_dir(Qt::Key_Left, ControllerNavAction::Left);
                } else if (stick_values[i].down) {
                    emit_dir(Qt::Key_Right, ControllerNavAction::Right);
                } else if (stick_values[i].right) {
                    emit_dir(Qt::Key_Up, ControllerNavAction::Up);
                }
                if (stick.left) {
                    active_stick = ControllerNavAction::Down;
                } else if (stick.up) {
                    active_stick = ControllerNavAction::Left;
                } else if (stick.down) {
                    active_stick = ControllerNavAction::Right;
                } else if (stick.right) {
                    active_stick = ControllerNavAction::Up;
                }
                break;
            default:
                break;
            }
        }

        if (i == Settings::NativeAnalog::RStick &&
            controller_type == Core::HID::NpadStyleIndex::JoyconRight) {
            if (stick_values[i].right) {
                emit_dir(Qt::Key_Down, ControllerNavAction::Down);
            } else if (stick_values[i].down) {
                emit_dir(Qt::Key_Left, ControllerNavAction::Left);
            } else if (stick_values[i].up) {
                emit_dir(Qt::Key_Right, ControllerNavAction::Right);
            } else if (stick_values[i].left) {
                emit_dir(Qt::Key_Up, ControllerNavAction::Up);
            }
            if (stick.right) {
                active_stick = ControllerNavAction::Down;
            } else if (stick.down) {
                active_stick = ControllerNavAction::Left;
            } else if (stick.up) {
                active_stick = ControllerNavAction::Right;
            } else if (stick.left) {
                active_stick = ControllerNavAction::Up;
            }
        }
        stick_values[i] = stick;
    }
    UpdateHeldStick(active_stick);
}
