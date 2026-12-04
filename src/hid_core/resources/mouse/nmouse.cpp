// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <vector>

#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_transfer_memory.h"
#include "core/hle/kernel/svc_results.h"
#include "core/memory.h"
#include "hid_core/frontend/emulated_devices.h"
#include "hid_core/hid_core.h"
#include "hid_core/resources/mouse/nmouse.h"

namespace Service::HID {

std::vector<u8> NmouseWire::MakeLayout(bool use_left) {
    std::vector<u8> image(MinimumSize);
    const DeviceLifo lifo{};
    for (std::size_t index = 0; index < 2; ++index) {
        const HandleEntry handle{.handle = 0x4e4d0000 + index, .valid = 1};
        const Info info{.type_set = index == 0 ? (use_left ? 2u : 4u) : 1u,
                        .type_valid = 1,
                        .npad_id_valid = index == 0 ? u8{1} : u8{0},
                        .pointer_enabled = 1};
        std::memcpy(image.data() + index * sizeof(handle), &handle, sizeof(handle));
        std::memcpy(image.data() + InfoOffset + index * sizeof(info), &info, sizeof(info));
        std::memcpy(image.data() + LifoOffset + index * sizeof(lifo), &lifo, sizeof(lifo));
    }
    image[ShowCursorOffset] = 1;
    return image;
}

void NmouseWire::Pointer::SetRange(s32 new_width, s32 new_height) {
    width = new_width > 0 ? new_width : 1920;
    height = new_height > 0 ? new_height : 1080;
    last.attributes = 0;
}

NmouseWire::DeviceState NmouseWire::Pointer::Sample(f32 x, f32 y, bool primary, bool secondary,
                                                   bool enabled) {
    DeviceState state{};
    state.sampling_number = last.sampling_number + 1;
    state.width = width;
    state.height = height;
    if (enabled && std::isfinite(x) && std::isfinite(y)) {
        state.x = static_cast<s32>(std::lround(std::clamp<f64>(x, 0, 1) * width));
        state.y = static_cast<s32>(std::lround(std::clamp<f64>(y, 0, 1) * height));
        state.buttons = (primary ? 1u : 0u) | (secondary ? 2u : 0u);
        state.attributes = 3;
    }
    last = state;
    return state;
}

struct Nmouse::Session {
    Kernel::KScopedAutoObject<Kernel::KTransferMemory> transfer;
    NmouseWire::Pointer pointer;
    std::array<NmouseWire::DeviceLifo, 2> lifos{};
    bool use_left;
    s64 last_update_ns{};

    Session(Kernel::KernelCore& kernel, Kernel::KTransferMemory& memory, bool left)
        : transfer{kernel, &memory}, use_left{left} {}

    bool Write(std::size_t offset, const void* data, std::size_t size) {
        return transfer->GetOwner()->GetMemory().WriteBlock(transfer->GetSourceAddress() + offset,
                                                           data, size);
    }
};

Nmouse::Nmouse(Core::HID::HIDCore& hid_core_) : hid_core{hid_core_} {}
Nmouse::~Nmouse() = default;

Result Nmouse::Initialize(u64 aruid, Kernel::KTransferMemory& memory, u64 size, s32 width, s32 height,
                          bool use_left) {
    using namespace NmouseWire;
    R_UNLESS(size >= MinimumSize && size <= memory.GetSize(), Kernel::ResultInvalidSize);
    R_UNLESS(memory.GetOwner() && memory.GetOwner()->GetProcessId() == aruid,
             Kernel::ResultInvalidHandle);

    auto session = std::make_unique<Session>(hid_core.kernel, memory, use_left);
    session->pointer.SetRange(width, height);
    std::scoped_lock lock{mutex};
    const auto image = MakeLayout(use_left);
    R_UNLESS(session->Write(0, image.data(), image.size()), Kernel::ResultInvalidAddress);
    sessions.insert_or_assign(aruid, std::move(session));
    R_SUCCEED();
}

void Nmouse::Finalize(u64 aruid) {
    std::scoped_lock lock{mutex};
    sessions.erase(aruid);
}

void Nmouse::SetRange(u64 aruid, s32 width, s32 height) {
    std::scoped_lock lock{mutex};
    if (const auto it = sessions.find(aruid); it != sessions.end()) {
        it->second->pointer.SetRange(width, height);
    }
}

std::pair<s32, s32> Nmouse::GetRange(u64 aruid) {
    std::scoped_lock lock{mutex};
    if (const auto it = sessions.find(aruid); it != sessions.end()) {
        return {it->second->pointer.width, it->second->pointer.height};
    }
    return {};
}

std::optional<Core::HID::NpadButton> Nmouse::Update(u64 aruid, bool pair_active) {
    using Core::HID::NpadButton;
    using namespace NmouseWire;
    std::scoped_lock lock{mutex};
    const auto it = sessions.find(aruid);
    if (it == sessions.end()) {
        return std::nullopt;
    }
    auto& session = *it->second;
    const auto now_ns = hid_core.kernel.System().CoreTiming().GetGlobalTimeNs().count();
    const bool enabled = pair_active && hid_core.IsNmouseHostActive();
    const auto* devices = hid_core.GetEmulatedDevices();
    const auto buttons = devices->GetMouseButtons();
    const bool primary = buttons.left != 0;
    const bool secondary = buttons.right != 0;
    if (now_ns - session.last_update_ns >= 8'000'000 ||
        enabled != (session.pointer.last.attributes != 0)) {
        const auto position = devices->GetMousePosition();
        const auto sample =
            session.pointer.Sample(position.x, position.y, primary, secondary, enabled);
        session.last_update_ns = now_ns;
        for (std::size_t index = 0; index < session.lifos.size(); ++index) {
            auto& lifo = session.lifos[index];
            lifo.timestamp = now_ns;
            lifo.WriteNextEntry(sample);
            const auto offset = LifoOffset + index * sizeof(DeviceLifo);
            const auto& entry = lifo.ReadCurrentEntry();
            const auto entry_offset =
                offset + offsetof(DeviceLifo, entries) + lifo.buffer_tail * sizeof(entry);
            const auto busy = entry.sampling_number | 1;
            if (!session.Write(entry_offset, &busy, sizeof(busy))) {
                sessions.erase(it);
                return std::nullopt;
            }
            std::atomic_thread_fence(std::memory_order_release);
            if (!session.Write(entry_offset + offsetof(AtomicStorage<DeviceState>, state),
                               &entry.state, sizeof(entry.state))) {
                sessions.erase(it);
                return std::nullopt;
            }
            std::atomic_thread_fence(std::memory_order_release);
            if (!session.Write(entry_offset, &entry.sampling_number, sizeof(entry.sampling_number))) {
                sessions.erase(it);
                return std::nullopt;
            }
            std::atomic_thread_fence(std::memory_order_release);
            if (!session.Write(offset, &lifo, offsetof(DeviceLifo, entries))) {
                sessions.erase(it);
                return std::nullopt;
            }
        }
    }
    if (!pair_active) {
        return std::nullopt;
    }
    if (!enabled) {
        return NpadButton::None;
    }
    return (primary ? (session.use_left ? NpadButton::L : NpadButton::R) : NpadButton::None) |
           (secondary ? (session.use_left ? NpadButton::ZL : NpadButton::ZR) : NpadButton::None);
}

} // namespace Service::HID
