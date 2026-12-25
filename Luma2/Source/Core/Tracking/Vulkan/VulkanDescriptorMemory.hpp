#pragma once

#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "Shaders/ShaderDatabase.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"

// VK_EXT_descriptor_buffer and VK_EXT_descriptor_heap: the game writes its descriptors in buffers, and tells the draws where they are
namespace Luma {
namespace Tracking {
namespace Vulkan {
struct BoundHeaps
{
   VkDeviceAddress resources = 0;
   VkDeviceAddress samplers = 0;
};

// ---- What the hooks saw written, after the driver did ----

void AddDescriptor(Objects& objects, const VkDescriptorGetInfoEXT& info, std::span<const std::byte> bytes);
void AddDescriptor(const DeviceDispatch& dispatch, const VkResourceDescriptorInfoEXT& info, const VkHostAddressRangeEXT& written);
void AddDescriptor(const DeviceDispatch& dispatch, const VkSamplerCreateInfo& info, const VkHostAddressRangeEXT& written);

HeapMapping MakeMapping(const VkDescriptorSetAndBindingMappingEXT& mapping);

// ---- What a call reads, as it's in memory now ----

// The set at `address` of a descriptor buffer: up to `max_elements` of each binding
void VisitDescriptorBuffer(const Objects& objects, const SetLayout& layout, VkDeviceAddress address, uint32_t max_elements,
   const std::function<void(uint32_t slot, uint32_t element, VkDescriptorType type, const Descriptor& descriptor)>& visit);
// The bindings of `shader`, the first element of an array
void VisitHeaps(const Objects& objects, const Shaders::Database::Shader& shader, std::span<const HeapMapping> mappings, const BoundHeaps& heaps,
   std::span<const std::byte> push_data, const std::function<void(uint32_t space, uint32_t slot, VkDescriptorType type, const Descriptor& descriptor)>& visit);
} // namespace Vulkan
} // namespace Tracking
} // namespace Luma
