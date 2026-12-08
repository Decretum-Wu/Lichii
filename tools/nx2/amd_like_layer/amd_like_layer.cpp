// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Makes any Vulkan device report the depth formats of AMD's proprietary driver: no D24S8 or X8D24,
// and no blit destination on D32_SFLOAT_S8_UINT. See README.md.
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

namespace {
std::mutex lock;
std::unordered_map<void*, PFN_vkGetInstanceProcAddr> instance_gipa;
std::unordered_map<void*, PFN_vkGetDeviceProcAddr> device_gdpa;
std::unordered_map<void*, VkInstance> physical_instance;
VkInstance last_instance{};

void* Key(const void* handle) {
    return *reinterpret_cast<void* const*>(handle);
}

void Strip(VkFormat format, VkFormatProperties& props) {
    switch (format) {
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
        props = {};
        break;
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        props.optimalTilingFeatures &= ~VK_FORMAT_FEATURE_BLIT_DST_BIT;
        break;
    default:
        break;
    }
}

PFN_vkVoidFunction NextInstanceProc(VkPhysicalDevice physical, const char* name) {
    std::scoped_lock l{lock};
    return instance_gipa.at(Key(physical))(last_instance, name);
}

VKAPI_ATTR void VKAPI_CALL GetFormatProperties(VkPhysicalDevice physical, VkFormat format,
                                               VkFormatProperties* props) {
    auto next = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(
        NextInstanceProc(physical, "vkGetPhysicalDeviceFormatProperties"));
    next(physical, format, props);
    Strip(format, *props);
}

VKAPI_ATTR void VKAPI_CALL GetFormatProperties2(VkPhysicalDevice physical, VkFormat format,
                                                VkFormatProperties2* props) {
    auto next = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(
        NextInstanceProc(physical, "vkGetPhysicalDeviceFormatProperties2"));
    next(physical, format, props);
    Strip(format, props->formatProperties);
    for (auto* ext = static_cast<VkBaseOutStructure*>(props->pNext); ext; ext = ext->pNext) {
        if (ext->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3) {
            auto* p3 = reinterpret_cast<VkFormatProperties3*>(ext);
            if (format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_X8_D24_UNORM_PACK32) {
                p3->optimalTilingFeatures = 0;
                p3->linearTilingFeatures = 0;
                p3->bufferFeatures = 0;
            } else if (format == VK_FORMAT_D32_SFLOAT_S8_UINT) {
                p3->optimalTilingFeatures &= ~VK_FORMAT_FEATURE_2_BLIT_DST_BIT;
            }
        }
    }
}

VKAPI_ATTR VkResult VKAPI_CALL GetImageFormatProperties(
    VkPhysicalDevice physical, VkFormat format, VkImageType type, VkImageTiling tiling,
    VkImageUsageFlags usage, VkImageCreateFlags flags, VkImageFormatProperties* props) {
    if (format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_X8_D24_UNORM_PACK32) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    auto next = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties>(
        NextInstanceProc(physical, "vkGetPhysicalDeviceImageFormatProperties"));
    return next(physical, format, type, tiling, usage, flags, props);
}

VKAPI_ATTR VkResult VKAPI_CALL EnumeratePhysicalDevices(VkInstance instance, uint32_t* count,
                                                        VkPhysicalDevice* devices) {
    PFN_vkGetInstanceProcAddr gipa;
    {
        std::scoped_lock l{lock};
        gipa = instance_gipa.at(Key(instance));
    }
    auto next = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
        gipa(instance, "vkEnumeratePhysicalDevices"));
    const VkResult result = next(instance, count, devices);
    if (devices && (result == VK_SUCCESS || result == VK_INCOMPLETE)) {
        std::scoped_lock l{lock};
        for (uint32_t i = 0; i < *count; ++i) {
            instance_gipa[Key(devices[i])] = gipa;
        }
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* info,
                                              const VkAllocationCallbacks* alloc,
                                              VkInstance* instance) {
    auto* chain = static_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(info->pNext));
    while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
                      chain->function == VK_LAYER_LINK_INFO)) {
        chain = static_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(chain->pNext));
    }
    if (!chain) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const PFN_vkGetInstanceProcAddr gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    const VkResult result = create(info, alloc, instance);
    if (result == VK_SUCCESS) {
        std::scoped_lock l{lock};
        instance_gipa[Key(*instance)] = gipa;
        last_instance = *instance;
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice physical,
                                            const VkDeviceCreateInfo* info,
                                            const VkAllocationCallbacks* alloc, VkDevice* device) {
    auto* chain = static_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(info->pNext));
    while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
                      chain->function == VK_LAYER_LINK_INFO)) {
        chain = static_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(chain->pNext));
    }
    if (!chain) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const PFN_vkGetInstanceProcAddr gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    const PFN_vkGetDeviceProcAddr gdpa = chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    VkInstance instance;
    {
        std::scoped_lock l{lock};
        instance = last_instance;
    }
    auto create = reinterpret_cast<PFN_vkCreateDevice>(gipa(instance, "vkCreateDevice"));
    const VkResult result = create(physical, info, alloc, device);
    if (result == VK_SUCCESS) {
        std::scoped_lock l{lock};
        device_gdpa[Key(*device)] = gdpa;
    }
    return result;
}
} // namespace

#define LAYER_EXPORT __attribute__((visibility("default"))) VKAPI_ATTR

extern "C" {
LAYER_EXPORT PFN_vkVoidFunction VKAPI_CALL LichiiAmdLike_GetDeviceProcAddr(VkDevice device,
                                                                         const char* name) {
    if (!std::strcmp(name, "vkGetDeviceProcAddr")) {
        return reinterpret_cast<PFN_vkVoidFunction>(&LichiiAmdLike_GetDeviceProcAddr);
    }
    std::scoped_lock l{lock};
    return device_gdpa.at(Key(device))(device, name);
}

LAYER_EXPORT PFN_vkVoidFunction VKAPI_CALL
LichiiAmdLike_GetInstanceProcAddr(VkInstance instance, const char* name) {
#define HOOK(fn, impl)                                                                             \
    if (!std::strcmp(name, fn)) {                                                                  \
        return reinterpret_cast<PFN_vkVoidFunction>(&impl);                                        \
    }
    HOOK("vkGetInstanceProcAddr", LichiiAmdLike_GetInstanceProcAddr)
    HOOK("vkGetDeviceProcAddr", LichiiAmdLike_GetDeviceProcAddr)
    HOOK("vkCreateInstance", CreateInstance)
    HOOK("vkCreateDevice", CreateDevice)
    HOOK("vkEnumeratePhysicalDevices", EnumeratePhysicalDevices)
    HOOK("vkGetPhysicalDeviceFormatProperties", GetFormatProperties)
    HOOK("vkGetPhysicalDeviceFormatProperties2", GetFormatProperties2)
    HOOK("vkGetPhysicalDeviceFormatProperties2KHR", GetFormatProperties2)
    HOOK("vkGetPhysicalDeviceImageFormatProperties", GetImageFormatProperties)
#undef HOOK
    if (!instance) {
        return nullptr;
    }
    std::scoped_lock l{lock};
    return instance_gipa.at(Key(instance))(instance, name);
}
}
