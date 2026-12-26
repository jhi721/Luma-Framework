#pragma once

#include <cstdint>

#include <vulkan/vulkan.h>

// What ReShadeLayer.dll, the test's ReShade, got from the layer above it
struct ReShadeSeen
{
   VkFormat format = VK_FORMAT_UNDEFINED; // The last swapchain's
   VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
   uint32_t texel = 0; // Of the last present's image, before the effect, in the middle of its left half
   uint32_t instances = 0; // Created by the same module
   uint32_t addon_loads = 0; // How often the add-ons were loaded...
   uint32_t early_addons = 0; // ...with one that was registered before
};

using ReShadeLayerGetSeen = void (*)(ReShadeSeen* seen);
// As its key does. False when an add-on keeps it as it is.
using ReShadeLayerOpenOverlay = bool (*)(bool open);
