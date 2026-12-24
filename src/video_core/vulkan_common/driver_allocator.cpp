// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef _WIN32
#include <algorithm>
#include <cstddef>
#include <dxgi.h>
#include <malloc.h>
#include <windows.h>
#endif

#include "video_core/vulkan_common/driver_allocator.h"

namespace Vulkan::vk {
namespace {

thread_local bool building{};
thread_local bool exhausted{};

#ifdef _WIN32
constexpr size_t MinAlignment = 16; // What HeapAlloc gives

void* VKAPI_PTR Allocate(void*, size_t size, size_t alignment, VkSystemAllocationScope) {
    if (PipelineBuildMemory::Exhausted()) {
        return nullptr;
    }
    void* const memory =
        _aligned_malloc((std::max)(size, size_t{1}), (std::max)(alignment, MinAlignment));
    if (memory == nullptr) {
        PipelineBuildMemory::MarkExhausted();
    }
    return memory;
}

void VKAPI_PTR Free(void*, void* memory) {
    _aligned_free(memory);
}

void* VKAPI_PTR Reallocate(void* user_data, void* original, size_t size, size_t alignment,
                           VkSystemAllocationScope scope) {
    if (original == nullptr) {
        return Allocate(user_data, size, alignment, scope);
    }
    if (size == 0) {
        Free(user_data, original);
        return nullptr;
    }
    if (PipelineBuildMemory::Exhausted()) {
        return nullptr;
    }
    void* const memory = _aligned_realloc(original, size, (std::max)(alignment, MinAlignment));
    if (memory == nullptr) {
        PipelineBuildMemory::MarkExhausted();
    }
    return memory;
}

bool HasAmdAdapter() {
    const HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    if (dxgi == nullptr) {
        return false;
    }
    using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
    const auto create = reinterpret_cast<CreateFactory>(
        reinterpret_cast<void*>(GetProcAddress(dxgi, "CreateDXGIFactory1")));
    IDXGIFactory1* factory{};
    bool found = false;
    if (create != nullptr &&
        SUCCEEDED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
        IDXGIAdapter1* adapter{};
        for (UINT i = 0; !found && SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i) {
            constexpr UINT amd_vendor_id = 0x1002;
            DXGI_ADAPTER_DESC1 desc{};
            found = SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == amd_vendor_id;
            adapter->Release();
        }
        factory->Release();
    }
    FreeLibrary(dxgi);
    return found;
}
#endif

} // Anonymous namespace

const VkAllocationCallbacks* DriverAllocator() {
#ifdef _WIN32
    static constexpr VkAllocationCallbacks callbacks{
        .pUserData = nullptr,
        .pfnAllocation = Allocate,
        .pfnReallocation = Reallocate,
        .pfnFree = Free,
        .pfnInternalAllocation = nullptr,
        .pfnInternalFree = nullptr,
    };
    static const bool has_amd = HasAmdAdapter();
    return has_amd ? &callbacks : nullptr;
#else
    return nullptr;
#endif
}

PipelineBuildMemory::PipelineBuildMemory() noexcept
    : outer_building{building}, outer_exhausted{exhausted} {
    building = true;
    exhausted = false;
}

PipelineBuildMemory::~PipelineBuildMemory() {
    building = outer_building;
    exhausted = outer_exhausted;
}

bool PipelineBuildMemory::Exhausted() noexcept {
    return exhausted;
}

void PipelineBuildMemory::MarkExhausted() noexcept {
    exhausted = building;
}

} // namespace Vulkan::vk
