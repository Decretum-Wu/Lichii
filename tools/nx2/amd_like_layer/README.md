# AMD-like depth formats on any Vulkan device

\`VK_LAYER_LICHII_amd_like_depth\` makes a device report the depth format support of AMD's proprietary driver, so lavapipe (or an NVIDIA GPU) takes the paths an AMD user hits.

It masks three things in \`vkGetPhysicalDeviceFormatProperties\`/\`2\`, including \`VkFormatProperties3\`:
- \`VK_FORMAT_D24_UNORM_S8_UINT\` and \`VK_FORMAT_X8_D24_UNORM_PACK32\` report no features, and \`vkGetPhysicalDeviceImageFormatProperties\` refuses them. The device logs "No D24S8 depth attachments" and stores guest Z24 as \`D32_SFLOAT_S8_UINT\`/\`D32_SFLOAT\`.
- \`VK_FORMAT_D32_SFLOAT_S8_UINT\` loses \`BLIT_DST\`, as in AMD's Windows driver, so rescaled depth-stencil images go through \`BlitScaleHelper\` instead of \`vkCmdBlitImage\` (#3222).

It changes nothing else: driver id, extensions, limits and the actual image formats the driver supports stay the same. The test logs \`D24S8 attachments 0, D32S8 blits 0\` when the layer is active.

Build it, then point the loader at this directory:

\`\`\`sh
g++ -std=c++20 -O2 -shared -fPIC -I<vulkan-headers>/include \
    -o tools/nx2/amd_like_layer/libVkLayer_lichii_amd_like_depth.so \
    tools/nx2/amd_like_layer/amd_like_layer.cpp
VK_LAYER_PATH=$PWD/tools/nx2/amd_like_layer \
VK_INSTANCE_LAYERS=VK_LAYER_LICHII_amd_like_depth \
    build/bin/tests '[rescale],[d24s8]'
\`\`\`

\`<vulkan-headers>\` is any Vulkan-Headers checkout with \`vk_layer.h\`, such as CPM's \`.cache/cpm/vulkanheaders/<version>\`. Add \`VK_LAYER_KHRONOS_validation\` to \`VK_INSTANCE_LAYERS\` (and its directory to \`VK_LAYER_PATH\`) to validate under the same paths. The same variables work for \`eden-cli --replay\` on a GPU trace and for a full emulator run. The layer assumes one Vulkan instance per process.
