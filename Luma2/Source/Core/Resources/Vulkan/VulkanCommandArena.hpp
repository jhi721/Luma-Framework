#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "Resources/Vulkan/VulkanResourceAllocator.hpp"

namespace Luma {
namespace Resources {
namespace Vulkan {
// Where constants are, for a descriptor
struct Constants
{
   VkBuffer buffer = VK_NULL_HANDLE; // Null when there is no memory
   VkDeviceSize offset = 0;
   std::byte* data = nullptr; // To write them
};

// What Luma's commands on a game's command buffer read: descriptor sets, constants, views and framebuffers. They last until the game records it
// again or frees it, which it may only do once the GPU is done with it. One thread at a time, the one recording.
class CommandArena
{
public:
   // Of each kind of storage and texel buffers in a set, for AllocateSet
   static constexpr uint32_t MAX_SET_BUFFERS = 16;
   // Those with dynamic offsets
   static constexpr uint32_t MAX_SET_DYNAMIC_UNIFORM_BUFFERS = 4;
   static constexpr uint32_t MAX_SET_DYNAMIC_STORAGE_BUFFERS = 1;

   explicit CommandArena(std::shared_ptr<Owner> owner)
       : owner(std::move(owner))
   {
   }

   // Null if there is no memory
   VkDescriptorSet AllocateSet(VkDescriptorSetLayout layout);
   // From a pool of its own, for a layout of the game's
   VkDescriptorSet AllocateSet(VkDescriptorSetLayout layout, std::span<const VkDescriptorPoolSize> sizes);
   // Up to 64 KB
   Constants AllocateConstants(size_t size);
   VkImageView CreateView(const VkImageViewCreateInfo& info);
   VkBufferView CreateView(const VkBufferViewCreateInfo& info);
   VkFramebuffer CreateFramebuffer(const VkFramebufferCreateInfo& info);
   // For another command buffer
   void Reset();

private:
   // An object of `objects`, null after a failure, which is logged
   template <typename Info, typename Handle>
   Handle Create(std::string_view what, VkResult (VKAPI_PTR* Hooks::Vulkan::DeviceFunctions::*create)(VkDevice, const Info*, const VkAllocationCallbacks*, Handle*),
      void (VKAPI_PTR* Hooks::Vulkan::DeviceFunctions::*destroy)(VkDevice, Handle, const VkAllocationCallbacks*), const Info& info);

   struct Pool
   {
      VkDescriptorPool handle = VK_NULL_HANDLE;
      uint32_t sets = 0; // Allocated from it
      Owned owned;
   };

   std::shared_ptr<Owner> owner;
   std::vector<Pool> pools;
   size_t pool = 0; // The one to allocate from
   std::vector<Allocator::Vulkan::MappedBuffer> pages;
   size_t page = 0;
   VkDeviceSize used = 0; // Of it
   std::vector<Owned> objects;
};
} // namespace Vulkan
} // namespace Resources
} // namespace Luma
