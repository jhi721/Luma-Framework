#pragma once

#include <array>
#include <optional>
#include <utility>

#include "Effects/SuperResolution/SuperResolutionFallback.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

namespace Luma::Effects::SR::Vulkan {
// What a provider can refuse a draw for
struct Request
{
   struct Input
   {
      VkFormat format = VK_FORMAT_UNDEFINED;
      VkImageType type = VK_IMAGE_TYPE_2D;
      VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
      VkImageUsageFlags usage = 0;
      Math::uint2 size;
      Math::uint2 mips_and_layers;
      bool has_layout = false;

      bool operator==(const Input&) const = default;
   };

   SettingsData settings; // Without those that only one provider has
   std::array<Input, INPUT_BINDINGS<int>.size()> inputs; // As they are for an image the game didn't give
   bool has_graphics = true; // The queue
   bool can_leave_pass = true;

   bool operator==(const Request&) const = default;
};

// None on a lost device: no provider can help, and the game makes another device
inline std::optional<Refusal> GetRefusal(const Hooks::Vulkan::DeviceDispatch& dispatch, std::optional<Refusal> refusal)
{
   return dispatch.is_lost ? std::nullopt : std::move(refusal);
}
} // namespace Luma::Effects::SR::Vulkan
