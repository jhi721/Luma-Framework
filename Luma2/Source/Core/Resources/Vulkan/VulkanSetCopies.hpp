#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

#include "Resources/Vulkan/VulkanOwner.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"

namespace Luma {
namespace Resources {
namespace Vulkan {
// What a copy of a set has in a descriptor's place. Neither: the descriptor, unless `skip`.
struct SetWrite
{
   std::optional<VkDescriptorImageInfo> image;
   std::optional<VkDescriptorBufferInfo> buffer;
   bool skip = false;
};

using SetEdit = std::function<SetWrite(uint32_t slot, uint32_t element, VkDescriptorType type, const Tracking::Vulkan::Descriptor& descriptor)>;

// A copy of `source`, which has the descriptors of `set`, in a pool of its own: a set the GPU may read can't be written. `set` is locked, and its
// layout has a copy (Samplers::Vulkan::AddLayoutCopy). Null when it can't be made. `on_destroy` runs with the pool's destruction.
std::shared_ptr<Tracking::Vulkan::DescriptorSet::Substitute> CopySet(const std::shared_ptr<Owner>& owner, const Hooks::Vulkan::DeviceDispatch& dispatch,
   VkDescriptorSet source, const Tracking::Vulkan::DescriptorSet& set, const SetEdit& edit, std::move_only_function<void()> on_destroy = {});
} // namespace Vulkan
} // namespace Resources
} // namespace Luma
