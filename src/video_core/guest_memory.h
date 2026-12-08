// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "common/scratch_buffer.h"
#include "core/guest_memory.h"
#include "video_core/memory_manager.h"

namespace Tegra::Memory {

using GuestMemoryFlags = Core::Memory::GuestMemoryFlags;

template <typename T, GuestMemoryFlags FLAGS>
using DeviceGuestMemory = Core::Memory::GuestMemory<Tegra::MaxwellDeviceMemoryManager, T, FLAGS>;
template <typename T, GuestMemoryFlags FLAGS>
using DeviceGuestMemoryScoped =
    Core::Memory::GuestMemoryScoped<Tegra::MaxwellDeviceMemoryManager, T, FLAGS>;
template <typename T, GuestMemoryFlags FLAGS>
using GpuGuestMemory = Core::Memory::GuestMemory<Tegra::MemoryManager, T, FLAGS>;
template <typename T, GuestMemoryFlags FLAGS>
using GpuGuestMemoryScoped = Core::Memory::GuestMemoryScoped<Tegra::MemoryManager, T, FLAGS>;

template <GuestMemoryFlags Flags, typename Write>
void WriteBlockLinear(MemoryManager& memory, GPUVAddr address, size_t size,
                      Common::ScratchBuffer<u8>& scratch, bool keep_native_gob, Write&& write) {
    if (!keep_native_gob) {
        GpuGuestMemoryScoped<u8, Flags> output(memory, address, size, &scratch);
        write(output);
        return;
    }
    using GuestBuffer = GpuGuestMemory<u8, Flags>;
    struct Output : GuestBuffer {
        using GuestBuffer::GuestBuffer;
        using GuestBuffer::IsDataCopy;
    };
    Output output(memory, address, size, &scratch);
    write(output);
    if (size == 0) {
        return;
    }
    if (output.IsDataCopy()) {
        memory.WriteBlockUnsafe(address, output.data(), size);
    }
    memory.InvalidateNativeGobWrite(address, size);
}

} // namespace Tegra::Memory
