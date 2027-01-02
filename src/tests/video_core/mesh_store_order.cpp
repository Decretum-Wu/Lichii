// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/mesh_store_order.h"

using Vulkan::DescriptorUpdateEntry;
using Vulkan::MeshStoreOrder;

namespace {
const VkBuffer Memory = reinterpret_cast<VkBuffer>(0x1000);
const VkBuffer Other = reinterpret_cast<VkBuffer>(0x2000);

Shader::ConstantBufferDescriptor Cbuf() {
    Shader::ConstantBufferDescriptor desc{};
    desc.count = 1;
    return desc;
}

Shader::StorageBufferDescriptor Ssbo(bool is_written) {
    Shader::StorageBufferDescriptor desc{};
    desc.count = 1;
    desc.is_written = is_written;
    return desc;
}

/// A task program that reads entry 0 and writes entry 1, a mesh program that writes entry 2, and
/// a pixel program that reads entry 3 as constants.
std::array<Shader::Info, 3> Programs() {
    std::array<Shader::Info, 3> infos{};
    infos[0].is_task = true;
    infos[0].constant_buffer_descriptors.push_back(Cbuf());
    infos[0].storage_buffers_descriptors.push_back(Ssbo(true));
    infos[1].is_mesh = true;
    infos[1].storage_buffers_descriptors.push_back(Ssbo(true));
    infos[2].constant_buffer_descriptors.push_back(Cbuf());
    return infos;
}

std::array<DescriptorUpdateEntry, 4> Payload(VkDescriptorBufferInfo task_cbuf,
                                             VkDescriptorBufferInfo task_store,
                                             VkDescriptorBufferInfo mesh_store,
                                             VkDescriptorBufferInfo pixel_cbuf) {
    return {task_cbuf, task_store, mesh_store, pixel_cbuf};
}
} // Anonymous namespace

TEST_CASE("Mesh stores may pass draws that don't read them", "[video_core][mesh_store_order]") {
    const auto infos = Programs();
    auto order = MeshStoreOrder::Make(infos);
    REQUIRE(order);

    // The same buffer written by every dispatch, next to the constants the draws read.
    const auto draw = Payload({Memory, 0, 64}, {Memory, 256, 256}, {Memory, 512, 64},
                              {Memory, 128, 128});
    order->NoteDraw(draw.data());
    REQUIRE_FALSE(order->WritesWhatPassReads(draw.data()));

    const auto touching = Payload({Memory, 0, 64}, {Memory, 1024, 64}, {Memory, 255, 64},
                                  {Memory, 2048, 64});
    REQUIRE(order->WritesWhatPassReads(touching.data()));
    const auto whole = Payload({Memory, 0, 64}, {Memory, 0, VK_WHOLE_SIZE}, {Other, 0, 64},
                               {Memory, 2048, 64});
    REQUIRE(order->WritesWhatPassReads(whole.data()));
    const auto other = Payload({Memory, 128, 64}, {Other, 128, 64}, {Other, 0, 64},
                               {Memory, 2048, 64});
    REQUIRE_FALSE(order->WritesWhatPassReads(other.data()));

    order->BeginPass();
    REQUIRE_FALSE(order->WritesWhatPassReads(touching.data()));

    // A long pass ends now and then instead of comparing every draw with all before it.
    for (VkDeviceSize index = 0; index < 512; ++index) {
        REQUIRE_FALSE(order->WritesWhatPassReads(other.data()));
        const auto constants = Payload({Memory, 0, 64}, {Other, 0, 64}, {Other, 0, 64},
                                       {Memory, 4096 + index * 64, 64});
        order->NoteDraw(constants.data());
    }
    REQUIRE(order->WritesWhatPassReads(other.data()));
}

TEST_CASE("Mesh stores keep their place where the draw's own accesses are unknown",
          "[video_core][mesh_store_order]") {
    auto infos = Programs();
    SECTION("The pixel program writes") {
        infos[2].storage_buffers_descriptors.push_back(Ssbo(true));
    }
    SECTION("The pixel program reads through an address") {
        infos[2].uses_global_memory = true;
    }
    SECTION("The mesh program writes through an address") {
        infos[1].stores_global_memory = true;
    }
    SECTION("The mesh program writes an image") {
        Shader::ImageDescriptor image{};
        image.count = 1;
        image.is_written = true;
        infos[1].image_descriptors.push_back(image);
    }
    REQUIRE_FALSE(MeshStoreOrder::Make(infos));
}
