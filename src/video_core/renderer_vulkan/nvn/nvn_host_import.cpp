// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <bit>
#include <chrono>

#ifdef __linux__
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <objc/message.h>
#include <objc/runtime.h>
#include <unistd.h>
#endif

#include <fmt/format.h>

#include "video_core/renderer_vulkan/nvn/nvn_host_import.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vma.h"

namespace Vulkan::Nvn {

namespace {

#ifdef __APPLE__
// MoltenVK has no VK_EXT_external_memory_host. An MTLBuffer made over the guest pages is imported
// through VK_EXT_metal_objects instead, which needs no external handle type on the buffer.
constexpr const void* ExternalBufferInfo() {
    return nullptr;
}
#else
constexpr VkExternalMemoryBufferCreateInfo HOST_BUFFER_INFO{
    .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
    .pNext = nullptr,
    .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
};
constexpr const void* ExternalBufferInfo() {
    return &HOST_BUFFER_INFO;
}
#endif

} // Anonymous namespace

void HostImporter::MakeResident(const u8* ptr, VkDeviceSize size) {
    constexpr VkDeviceSize PageSize = 4096;
    const auto touch = [](const u8* begin, const u8* end) {
        for (const u8* page = begin; page < end; page += PageSize) {
            static_cast<void>(*reinterpret_cast<const volatile u8*>(page));
        }
    };
#ifdef _WIN32
    const u8* const end = ptr + size;
    for (const u8* cursor = ptr; cursor < end;) {
        MEMORY_BASIC_INFORMATION region{};
        if (VirtualQuery(cursor, &region, sizeof(region)) == 0) {
            return;
        }
        const u8* const region_end =
            (std::min)(static_cast<const u8*>(region.BaseAddress) + region.RegionSize, end);
        constexpr DWORD Readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                   PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                   PAGE_EXECUTE_WRITECOPY;
        if (region.State == MEM_COMMIT && (region.Protect & Readable) != 0 &&
            (region.Protect & PAGE_GUARD) == 0) {
            touch(cursor, region_end);
        }
        cursor = region_end;
    }
#else
    touch(ptr, ptr + size);
#endif
}

HostImporter::HostImporter(const Device& device_, VmaAllocator allocator_)
    : device{device_}, allocator{allocator_} {
#ifdef __APPLE__
    const auto export_objects =
        device.IsExtMetalObjectsSupported()
            ? reinterpret_cast<PFN_vkExportMetalObjectsEXT>(
                  device.GetDispatchLoader().vkGetDeviceProcAddr(*device.GetLogical(),
                                                                 "vkExportMetalObjectsEXT"))
            : nullptr;
    if (!export_objects) {
        return;
    }
    VkExportMetalDeviceInfoEXT device_info{
        .sType = VK_STRUCTURE_TYPE_EXPORT_METAL_DEVICE_INFO_EXT,
        .pNext = nullptr,
        .mtlDevice = nullptr,
    };
    VkExportMetalObjectsInfoEXT objects_info{
        .sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT,
        .pNext = &device_info,
    };
    export_objects(*device.GetLogical(), &objects_info);
    metal_device = (void*)device_info.mtlDevice;
    min_alignment = static_cast<u64>(getpagesize());
    return;
#endif
    if (!device.IsExtExternalMemoryHostSupported()) {
        return;
    }
    const auto& dld = device.GetDispatchLoader();
    get_properties = reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(
        dld.vkGetDeviceProcAddr(*device.GetLogical(), "vkGetMemoryHostPointerPropertiesEXT"));
    if (!get_properties) {
        return;
    }
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_properties{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT,
        .pNext = nullptr,
        .minImportedHostPointerAlignment = 0,
    };
    VkPhysicalDeviceProperties2 properties2{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &host_properties,
        .properties = {},
    };
    device.GetPhysical().GetProperties2(properties2);
    min_alignment = host_properties.minImportedHostPointerAlignment;
    if (min_alignment == 0 || !std::has_single_bit(min_alignment)) {
        get_properties = nullptr;
        min_alignment = 0;
    }
}

bool HostImporter::IsAligned(const void* ptr, u64 size) const noexcept {
    if (!Available() || size == 0) {
        return false;
    }
    return reinterpret_cast<uintptr_t>(ptr) % min_alignment == 0 && size % min_alignment == 0;
}

VkResult HostImporter::PointerMemoryTypes([[maybe_unused]] const void* ptr, u32& type_bits) const {
#ifdef __APPLE__
    type_bits = ~0u;
    return VK_SUCCESS;
#else
    VkMemoryHostPointerPropertiesEXT properties{
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
        .pNext = nullptr,
        .memoryTypeBits = 0,
    };
    const VkResult result =
        get_properties(*device.GetLogical(), VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                       ptr, &properties);
    type_bits = properties.memoryTypeBits;
    return result;
#endif
}

VkResult HostImporter::AllocateImported(void* ptr, VkDeviceSize size, VkBufferUsageFlags usage,
                                        u32 type_index, VkDeviceMemory& out) const {
    const VkMemoryAllocateFlagsInfo address_flags{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .pNext = nullptr,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
        .deviceMask = 0,
    };
    const void* const next =
        (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0 ? &address_flags : nullptr;
#ifdef __APPLE__
    // MTLResourceStorageModeManaged. For a shared buffer, MoltenVK also creates a heap of the same
    // size and reads that instead. On unified memory the two modes address the same pages.
    constexpr unsigned long StorageModeManaged = 1 << 4;
    using MakeBuffer = id (*)(id, SEL, void*, unsigned long, unsigned long, id);
    using Release = void (*)(id, SEL);
    const id buffer = reinterpret_cast<MakeBuffer>(objc_msgSend)(
        static_cast<id>(metal_device),
        sel_registerName("newBufferWithBytesNoCopy:length:options:deallocator:"), ptr, size,
        StorageModeManaged, nullptr);
    if (buffer == nullptr) {
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    const VkImportMetalBufferInfoEXT import_info{
        .sType = VK_STRUCTURE_TYPE_IMPORT_METAL_BUFFER_INFO_EXT,
        .pNext = next,
        .mtlBuffer = (MTLBuffer_id)buffer,
    };
#else
    const VkImportMemoryHostPointerInfoEXT import_info{
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .pNext = next,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = ptr,
    };
#endif
    const VkMemoryAllocateInfo allocate_info{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &import_info,
        .allocationSize = size,
        .memoryTypeIndex = type_index,
    };
    const VkResult result = device.GetDispatchLoader().vkAllocateMemory(
        *device.GetLogical(), &allocate_info, nullptr, &out);
#ifdef __APPLE__
    reinterpret_cast<Release>(objc_msgSend)(buffer, sel_registerName("release"));
#endif
    return result;
}

VkResult HostImporter::Import(void* ptr, VkDeviceSize size, VkBufferUsageFlags usage,
                              ImportedBuffer& out, std::string& error) const {
    if (!Available()) {
        error = "VK_EXT_external_memory_host is not available";
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    if (!IsAligned(ptr, size)) {
        error = fmt::format("pointer {:p} / size {:#x} not aligned to {:#x}", static_cast<const void*>(ptr), size,
                            min_alignment);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const auto& dld = device.GetDispatchLoader();
    const VkDevice logical = *device.GetLogical();
    MakeResident(static_cast<const u8*>(ptr), size);

    u32 pointer_types{};
    VkResult result = PointerMemoryTypes(ptr, pointer_types);
    if (result != VK_SUCCESS) {
        error = "vkGetMemoryHostPointerPropertiesEXT failed";
        return result;
    }

    const VkBufferCreateInfo buffer_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = ExternalBufferInfo(),
        .flags = 0,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    VkBuffer raw_buffer{};
    result = dld.vkCreateBuffer(logical, &buffer_ci, nullptr, &raw_buffer);
    if (result != VK_SUCCESS) {
        error = "vkCreateBuffer failed";
        return result;
    }
    vk::Buffer buffer{raw_buffer, logical, allocator, VK_NULL_HANDLE, {}, false, {}, dld};

    const VkMemoryRequirements requirements =
        device.GetLogical().GetBufferMemoryRequirements(raw_buffer);
    const auto memory_properties = device.GetPhysical().GetMemoryProperties().memoryProperties;
    const u32 candidates = requirements.memoryTypeBits & pointer_types;
    u32 type_index = ~0u;
    for (u32 i = 0; i < memory_properties.memoryTypeCount; ++i) {
        if (!(candidates & (1u << i))) {
            continue;
        }
        const VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
            (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            type_index = i;
            break;
        }
    }
    if (type_index == ~0u) {
        error = fmt::format("no host-coherent memory type (host pointer types {:#x}, buffer types "
                            "{:#x})",
                            pointer_types, requirements.memoryTypeBits);
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    if (requirements.size > size) {
        error = fmt::format("buffer needs {:#x} bytes, only {:#x} imported", requirements.size,
                            size);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    VkDeviceMemory raw_memory{};
    result = AllocateImported(ptr, size, usage, type_index, raw_memory);
    if (result != VK_SUCCESS) {
        error = "vkAllocateMemory (import) failed";
        return result;
    }
    vk::DeviceMemory memory{raw_memory, logical, dld};
    result = dld.vkBindBufferMemory(logical, raw_buffer, raw_memory, 0);
    if (result != VK_SUCCESS) {
        error = "vkBindBufferMemory failed";
        return result;
    }
    out.buffer = std::move(buffer);
    out.memory = std::move(memory);
    out.size = size;
    return VK_SUCCESS;
}

VkResult HostImporter::ImportChunk(u8* ptr, VkDeviceSize size, VkBufferUsageFlags usage,
                                   ImportedChunk& out, std::string& error,
                                   ImportTiming* timing) const {
    using Clock = std::chrono::steady_clock;
    const auto ns_since = [](Clock::time_point begin) {
        return static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count());
    };
    if (!Available()) {
        error = "VK_EXT_external_memory_host is not available";
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    if (!IsAligned(ptr, size)) {
        error = fmt::format("chunk {:p} / size {:#x} not aligned to {:#x}", static_cast<const void*>(ptr), size,
                            min_alignment);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const auto& dld = device.GetDispatchLoader();
    const VkDevice logical = *device.GetLogical();
    auto begin = Clock::now();
    MakeResident(ptr, size);
    if (timing) {
        timing->resident_ns = ns_since(begin);
    }
    u32 pointer_types{};
    begin = Clock::now();
    VkResult result = PointerMemoryTypes(ptr, pointer_types);
    if (timing) {
        timing->props_ns = ns_since(begin);
    }
    if (result != VK_SUCCESS) {
        error = "vkGetMemoryHostPointerPropertiesEXT failed";
        return result;
    }
    const VkBufferCreateInfo probe_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = ExternalBufferInfo(),
        .flags = 0,
        .size = min_alignment,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    VkBuffer raw_probe{};
    result = dld.vkCreateBuffer(logical, &probe_ci, nullptr, &raw_probe);
    if (result != VK_SUCCESS) {
        error = "vkCreateBuffer (probe) failed";
        return result;
    }
    vk::Buffer probe{raw_probe, logical, allocator, VK_NULL_HANDLE, {}, false, {}, dld};
    const VkMemoryRequirements requirements =
        device.GetLogical().GetBufferMemoryRequirements(raw_probe);
    const auto memory_properties = device.GetPhysical().GetMemoryProperties().memoryProperties;
    const u32 candidates = requirements.memoryTypeBits & pointer_types;
    u32 type_index = ~0u;
    for (u32 i = 0; i < memory_properties.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags flags = memory_properties.memoryTypes[i].propertyFlags;
        if ((candidates & (1u << i)) && (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
            (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            type_index = i;
            break;
        }
    }
    if (type_index == ~0u) {
        error = "no host-coherent memory type for the imported chunk";
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    VkDeviceMemory raw_memory{};
    begin = Clock::now();
    result = AllocateImported(ptr, size, usage, type_index, raw_memory);
    if (timing) {
        timing->alloc_ns = ns_since(begin);
    }
    if (result != VK_SUCCESS) {
        error = "vkAllocateMemory (chunk import) failed";
        return result;
    }
    out.memory = vk::DeviceMemory{raw_memory, logical, dld};
    out.host = ptr;
    out.size = size;
    out.memory_type_bits = candidates;
    out.type_index = type_index;
    return VK_SUCCESS;
}

VkResult HostImporter::CreateBufferInChunk(const ImportedChunk& chunk, VkDeviceSize offset,
                                           VkDeviceSize size, VkBufferUsageFlags usage,
                                           vk::Buffer& out, std::string& error) const {
    const auto& dld = device.GetDispatchLoader();
    const VkDevice logical = *device.GetLogical();
    const VkBufferCreateInfo buffer_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = ExternalBufferInfo(),
        .flags = 0,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    VkBuffer raw_buffer{};
    VkResult result = dld.vkCreateBuffer(logical, &buffer_ci, nullptr, &raw_buffer);
    if (result != VK_SUCCESS) {
        error = "vkCreateBuffer failed";
        return result;
    }
    vk::Buffer buffer{raw_buffer, logical, allocator, VK_NULL_HANDLE, {}, false, {}, dld};
    const VkMemoryRequirements requirements =
        device.GetLogical().GetBufferMemoryRequirements(raw_buffer);
    if (!(requirements.memoryTypeBits & (1u << chunk.type_index)) || offset >= chunk.size ||
        (std::max)(size, requirements.size) > chunk.size - offset ||
        (requirements.alignment != 0 && offset % requirements.alignment != 0)) {
        error = fmt::format("pool at chunk offset {:#x} (+{:#x}) does not fit the chunk's memory "
                            "type/alignment {:#x}",
                            offset, size, requirements.alignment);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    result = dld.vkBindBufferMemory(logical, raw_buffer, *chunk.memory, offset);
    if (result != VK_SUCCESS) {
        error = "vkBindBufferMemory (chunk) failed";
        return result;
    }
    out = std::move(buffer);
    return VK_SUCCESS;
}

bool HostImporter::ProbeSharedMapping(VkBufferUsageFlags usage, std::string& error,
                                      VkResult& out_result) const {
    if (!Available()) {
        error = "VK_EXT_external_memory_host is not available";
        out_result = VK_ERROR_EXTENSION_NOT_PRESENT;
        return false;
    }
#if defined(__linux__) && defined(__NR_memfd_create)
#ifndef MFD_CLOEXEC
    constexpr unsigned int MFD_CLOEXEC = 0x0001U;
#endif
    const VkDeviceSize size = min_alignment;
    const long raw_fd = syscall(__NR_memfd_create, "nvn-import-probe", MFD_CLOEXEC);
    if (raw_fd < 0) {
        out_result = VK_SUCCESS;
        return true;
    }
    const int fd = static_cast<int>(raw_fd);
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        out_result = VK_SUCCESS;
        return true;
    }
    void* const ptr = mmap(nullptr, static_cast<size_t>(size), PROT_READ | PROT_WRITE, MAP_SHARED,
                           fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        out_result = VK_SUCCESS;
        return true;
    }
    static_cast<volatile u8*>(ptr)[0] = 0;
    ImportedBuffer probe_buf;
    const VkResult result = Import(ptr, size, usage, probe_buf, error);
    probe_buf = {};
    munmap(ptr, static_cast<size_t>(size));
    close(fd);
    out_result = result;
    return result == VK_SUCCESS;
#else
    error.clear();
    out_result = VK_SUCCESS;
    return true;
#endif
}

}
