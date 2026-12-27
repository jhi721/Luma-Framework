#include "Resources/Vulkan/VulkanCommandArena.hpp"

#include <atomic>
#include <iterator>

#include "Log/Log.hpp"

namespace Luma {
namespace Resources {
namespace Vulkan {
namespace {
using Allocator::Vulkan::MappedBuffer;
using Hooks::Vulkan::DeviceFunctions;

constexpr VkDeviceSize PAGE_SIZE = 64 * 1024;
constexpr VkDeviceSize ALIGNMENT = 256; // The most a device can ask for
constexpr uint32_t POOL_SETS = 32;

void LogFailure(std::string_view what, VkResult result)
{
   static std::atomic<bool> logged = false;
   if (!logged.exchange(true))
      Log::Error("Vulkan: {} for Luma's passes couldn't be created ({}), they don't run", what, int32_t(result));
}
} // namespace

template <typename Info, typename Handle>
Handle CommandArena::Create(std::string_view what, VkResult (VKAPI_PTR* DeviceFunctions::*create)(VkDevice, const Info*, const VkAllocationCallbacks*, Handle*),
   void (VKAPI_PTR* DeviceFunctions::*destroy)(VkDevice, Handle, const VkAllocationCallbacks*), const Info& info)
{
   Hooks::Scope::Guard scope;
   Handle created = VK_NULL_HANDLE;
   if (const VkResult result = (owner->functions.*create)(owner->device, &info, nullptr, &created); result != VK_SUCCESS)
   {
      LogFailure(what, result);
      return VK_NULL_HANDLE;
   }
   objects.emplace_back(owner, destroy, created);
   return created;
}

VkDescriptorSet CommandArena::AllocateSet(VkDescriptorSetLayout layout)
{
   Hooks::Scope::Guard scope;
   while (true)
   {
      // Vulkan 1.0 doesn't let a full pool refuse
      if (pool < pools.size() && pools[pool].sets == POOL_SETS)
         pool++;
      const bool is_new = pool == pools.size();
      if (is_new)
      {
         const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, POOL_SETS * 9},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, POOL_SETS * MAX_SET_BUFFERS},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, POOL_SETS * MAX_SET_DYNAMIC_UNIFORM_BUFFERS},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, POOL_SETS * MAX_SET_DYNAMIC_STORAGE_BUFFERS},
            {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, POOL_SETS * MAX_SET_BUFFERS},
            {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, POOL_SETS * MAX_SET_BUFFERS},
            {VK_DESCRIPTOR_TYPE_SAMPLER, POOL_SETS * 12},
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, POOL_SETS * 24},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, POOL_SETS * 8}};
         const VkDescriptorPoolCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = POOL_SETS, .poolSizeCount = uint32_t(std::size(sizes)), .pPoolSizes = sizes};
         VkDescriptorPool created = VK_NULL_HANDLE;
         if (const VkResult result = owner->functions.CreateDescriptorPool(owner->device, &info, nullptr, &created); result != VK_SUCCESS)
         {
            LogFailure("a descriptor pool", result);
            return VK_NULL_HANDLE;
         }
         pools.push_back({.handle = created, .owned = Owned(owner, &DeviceFunctions::DestroyDescriptorPool, created)});
      }
      const VkDescriptorSetAllocateInfo info = {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pools[pool].handle, .descriptorSetCount = 1, .pSetLayouts = &layout};
      VkDescriptorSet set = VK_NULL_HANDLE;
      const VkResult result = owner->functions.AllocateDescriptorSets(owner->device, &info, &set);
      if (result == VK_SUCCESS)
      {
         pools[pool].sets++;
         return set;
      }
      if (is_new)
      {
         LogFailure("a descriptor set", result);
         return VK_NULL_HANDLE;
      }
      pool++; // Fragmented
   }
}

VkDescriptorSet CommandArena::AllocateSet(VkDescriptorSetLayout layout, std::span<const VkDescriptorPoolSize> sizes)
{
   Hooks::Scope::Guard scope;
   const VkDescriptorPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = uint32_t(sizes.size()), .pPoolSizes = sizes.data()};
   const VkDescriptorPool created = Create("a descriptor pool", &DeviceFunctions::CreateDescriptorPool, &DeviceFunctions::DestroyDescriptorPool, pool_info);
   if (created == VK_NULL_HANDLE)
      return VK_NULL_HANDLE;
   const VkDescriptorSetAllocateInfo info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = created, .descriptorSetCount = 1, .pSetLayouts = &layout};
   VkDescriptorSet set = VK_NULL_HANDLE;
   if (const VkResult result = owner->functions.AllocateDescriptorSets(owner->device, &info, &set); result != VK_SUCCESS)
   {
      LogFailure("a descriptor set", result);
      return VK_NULL_HANDLE;
   }
   return set;
}

Constants CommandArena::AllocateConstants(size_t size)
{
   const VkDeviceSize aligned = (VkDeviceSize(size) + ALIGNMENT - 1) / ALIGNMENT * ALIGNMENT;
   // Before a page is taken: one of an earlier recording may follow, and is no larger
   if (aligned > PAGE_SIZE)
   {
      LogFailure("a constant buffer of more than 64 KB", VK_ERROR_OUT_OF_DEVICE_MEMORY);
      return {};
   }
   if (page < pages.size() && used + aligned > PAGE_SIZE)
   {
      page++;
      used = 0;
   }
   if (page == pages.size())
   {
      std::expected<MappedBuffer, VkResult> created =
         Allocator::Vulkan::CreateMappedBuffer(owner, PAGE_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      if (!created)
      {
         LogFailure("a constant buffer", created.error());
         return {};
      }
      pages.push_back(std::move(*created));
   }
   const VkDeviceSize offset = used;
   used += aligned;
   return {pages[page].handle, offset, pages[page].data + size_t(offset)};
}

VkImageView CommandArena::CreateView(const VkImageViewCreateInfo& info)
{
   return Create("a view", &DeviceFunctions::CreateImageView, &DeviceFunctions::DestroyImageView, info);
}

VkBufferView CommandArena::CreateView(const VkBufferViewCreateInfo& info)
{
   return Create("a buffer's view", &DeviceFunctions::CreateBufferView, &DeviceFunctions::DestroyBufferView, info);
}

VkFramebuffer CommandArena::CreateFramebuffer(const VkFramebufferCreateInfo& info)
{
   return Create("a framebuffer", &DeviceFunctions::CreateFramebuffer, &DeviceFunctions::DestroyFramebuffer, info);
}

void CommandArena::Reset()
{
   objects.clear();
   Hooks::Scope::Guard scope;
   for (size_t i = 0; i < pools.size() && i <= pool; i++)
   {
      owner->functions.ResetDescriptorPool(owner->device, pools[i].handle, 0);
      pools[i].sets = 0;
   }
   pool = 0;
   page = 0;
   used = 0;
}
} // namespace Vulkan
} // namespace Resources
} // namespace Luma
