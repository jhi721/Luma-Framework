#include "Resources/Vulkan/VulkanImports.hpp"

#include <algorithm>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include "Hooks/HookScope.hpp"

namespace Luma::Resources::Imports::Vulkan {
namespace {
template <typename Function>
Function Find(const Hooks::Vulkan::InstanceDispatch& instance, const char* name)
{
   return instance.get_instance_proc_addr ? reinterpret_cast<Function>(instance.get_instance_proc_addr(instance.instance, name)) : nullptr;
}

VkImageCreateInfo GetImageInfo(const ImageDesc& desc)
{
   return {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = desc.format,
      .extent = {desc.extent.width, desc.extent.height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = desc.usage,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE}; // The hand-overs name the families
}

void ChangeOwner(const Hooks::Vulkan::DeviceFunctions& functions, VkCommandBuffer commands, std::span<const VkImage> images, const VkImageMemoryBarrier& change)
{
   std::vector<VkImageMemoryBarrier> barriers(images.size(), change);
   for (size_t i = 0; i < images.size(); i++)
   {
      barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      barriers[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
      barriers[i].image = images[i];
      barriers[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
   }
   Hooks::Scope::Guard scope;
   functions.CmdPipelineBarrier(
      commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, uint32_t(barriers.size()), barriers.data());
}
} // namespace

std::expected<LUID, std::string> FindAdapter(const Hooks::Vulkan::InstanceDispatch& instance, VkPhysicalDevice physical_device)
{
   const auto get_properties = Find<PFN_vkGetPhysicalDeviceProperties2>(instance, "vkGetPhysicalDeviceProperties2");
   if (instance.api_version < VK_API_VERSION_1_1 || !get_properties)
      return std::unexpected("the instance is older than Vulkan 1.1");
   VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
   VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};
   get_properties(physical_device, &properties);
   if (!id.deviceLUIDValid)
      return std::unexpected("the device is no adapter of D3D's");
   LUID adapter;
   std::memcpy(&adapter, id.deviceLUID, sizeof(adapter));
   return adapter;
}

std::expected<LUID, std::string> GetAdapter(const Hooks::Vulkan::InstanceDispatch& instance, const Hooks::Vulkan::DeviceDispatch& dispatch)
{
   // First: an instance that is too old is also why the device has no extensions
   std::expected<LUID, std::string> adapter = FindAdapter(instance, dispatch.physical_device);
   if (!adapter)
      return adapter;
   for (const char* const extension : DEVICE_EXTENSIONS)
   {
      if (!std::ranges::contains(dispatch.creation.extensions, extension))
         return std::unexpected(std::string("the device was made without ") + extension);
   }
   if (!dispatch.creation.Has(Hooks::Vulkan::UpscalerFeature::TimelineSemaphore))
      return std::unexpected("the device was made without timelineSemaphore");
   const auto get_semaphore_properties = Find<PFN_vkGetPhysicalDeviceExternalSemaphoreProperties>(instance, "vkGetPhysicalDeviceExternalSemaphoreProperties");
   if (!get_semaphore_properties)
      return std::unexpected("the device can't be asked what it shares");

   const VkSemaphoreTypeCreateInfo type = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
   const VkPhysicalDeviceExternalSemaphoreInfo semaphore = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, .pNext = &type, .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT};
   VkExternalSemaphoreProperties shared = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
   get_semaphore_properties(dispatch.physical_device, &semaphore, &shared);
   if (!(shared.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT))
      return std::unexpected("the device can't import D3D's fences");
   return adapter;
}

bool CanImport(const Hooks::Vulkan::InstanceDispatch& instance, VkPhysicalDevice physical_device, const ImageDesc& desc)
{
   const auto get_properties = Find<PFN_vkGetPhysicalDeviceImageFormatProperties2>(instance, "vkGetPhysicalDeviceImageFormatProperties2");
   if (!get_properties || desc.format == VK_FORMAT_UNDEFINED)
      return false;
   const VkImageCreateInfo info = GetImageInfo(desc);
   const VkPhysicalDeviceExternalImageFormatInfo external = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, .handleType = desc.type};
   const VkPhysicalDeviceImageFormatInfo2 format = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
      .pNext = &external,
      .format = info.format,
      .type = info.imageType,
      .tiling = info.tiling,
      .usage = info.usage,
      .flags = info.flags};
   VkExternalImageFormatProperties shared = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
   VkImageFormatProperties2 properties = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &shared};
   const VkExtent3D& largest = properties.imageFormatProperties.maxExtent;
   return get_properties(physical_device, &format, &properties) == VK_SUCCESS &&
      (shared.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) && desc.extent.width <= largest.width &&
      desc.extent.height <= largest.height;
}

std::expected<AllocatedImage, AllocationError> ImportImage(const std::shared_ptr<Owner>& owner, Handle handle, const ImageDesc& desc)
{
   if (!handle.IsValid())
      return std::unexpected(AllocationError{"the other process", VK_ERROR_INVALID_EXTERNAL_HANDLE});
   Hooks::Scope::Guard scope;
   const Hooks::Vulkan::DeviceFunctions& functions = owner->functions;
   VkMemoryWin32HandlePropertiesKHR importable = {.sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
   if (const VkResult result = functions.GetMemoryWin32HandlePropertiesKHR(owner->device, desc.type, handle.Get(), &importable); result != VK_SUCCESS)
      return std::unexpected(AllocationError{"vkGetMemoryWin32HandlePropertiesKHR", result});
   const VkExternalMemoryImageCreateInfo external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .handleTypes = VkExternalMemoryHandleTypeFlags(desc.type)};
   VkImageCreateInfo info = GetImageInfo(desc);
   info.pNext = &external;
   VkImage image = VK_NULL_HANDLE;
   if (const VkResult result = functions.CreateImage(owner->device, &info, nullptr, &image); result != VK_SUCCESS)
      return std::unexpected(AllocationError{"vkCreateImage", result});
   VkMemoryRequirements requirements = {};
   functions.GetImageMemoryRequirements(owner->device, image, &requirements);

   VkDeviceMemory memory = VK_NULL_HANDLE;
   VkResult result = VK_ERROR_FEATURE_NOT_PRESENT;
   if (const std::optional<uint32_t> type = owner->FindMemoryType(requirements.memoryTypeBits & importable.memoryTypeBits, {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0}))
   {
      // D3D's textures can only be the whole of their memory
      const VkMemoryDedicatedAllocateInfo dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = image};
      const VkImportMemoryWin32HandleInfoKHR import = {
         .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, .pNext = &dedicated, .handleType = desc.type, .handle = handle.Get()};
      const VkMemoryAllocateInfo memory_info = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import, .allocationSize = requirements.size, .memoryTypeIndex = *type};
      result = functions.AllocateMemory(owner->device, &memory_info, nullptr, &memory);
   }
   if (result == VK_SUCCESS)
      result = functions.BindImageMemory(owner->device, image, memory, 0);
   Owned owned(owner, [image, memory](const Owner& owner) {
      owner.functions.DestroyImage(owner.device, image, nullptr);
      owner.functions.FreeMemory(owner.device, memory, nullptr);
   });
   if (result != VK_SUCCESS)
      return std::unexpected(AllocationError{"its memory", result});
   return AllocatedImage{image, requirements.size, std::move(owned)};
}

std::expected<Semaphore, AllocationError> ImportFence(const std::shared_ptr<Owner>& owner, Handle handle)
{
   if (!handle.IsValid())
      return std::unexpected(AllocationError{"the other process", VK_ERROR_INVALID_EXTERNAL_HANDLE});
   std::expected<Semaphore, AllocationError> semaphore = CreateTimeline(owner);
   if (!semaphore)
      return semaphore;
   Hooks::Scope::Guard scope;
   const VkImportSemaphoreWin32HandleInfoKHR import = {.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR,
      .semaphore = semaphore->handle,
      .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT, // D3D11's too
      .handle = handle.Get()};
   if (const VkResult result = owner->functions.ImportSemaphoreWin32HandleKHR(owner->device, &import); result != VK_SUCCESS)
      return std::unexpected(AllocationError{"vkImportSemaphoreWin32HandleKHR", result});
   return semaphore;
}

std::expected<Semaphore, AllocationError> CreateTimeline(const std::shared_ptr<Owner>& owner)
{
   Hooks::Scope::Guard scope;
   const VkSemaphoreTypeCreateInfo type = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
   const VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
   VkSemaphore semaphore = VK_NULL_HANDLE;
   if (const VkResult result = owner->functions.CreateSemaphore(owner->device, &info, nullptr, &semaphore); result != VK_SUCCESS)
      return std::unexpected(AllocationError{"vkCreateSemaphore", result});
   return Semaphore{semaphore, Owned(owner, &Hooks::Vulkan::DeviceFunctions::DestroySemaphore, semaphore)};
}

Handle TakeHandle(uint64_t& value)
{
   const uint64_t taken = std::exchange(value, 0);
   return taken ? Handle(reinterpret_cast<HANDLE>(uintptr_t(taken))) : Handle();
}

void BeginImages(const Hooks::Vulkan::DeviceFunctions& functions, VkCommandBuffer commands, std::span<const VkImage> images)
{
   ChangeOwner(functions, commands, images,
      {.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
         .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED});
}

void GiveImages(const Hooks::Vulkan::DeviceFunctions& functions, VkCommandBuffer commands, uint32_t family, std::span<const VkImage> images)
{
   ChangeOwner(functions, commands, images,
      {.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
         .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
         .srcQueueFamilyIndex = family,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL});
}

void TakeImages(const Hooks::Vulkan::DeviceFunctions& functions, VkCommandBuffer commands, uint32_t family, std::span<const VkImage> images)
{
   ChangeOwner(functions, commands, images,
      {.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
         .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
         .dstQueueFamilyIndex = family});
}
} // namespace Luma::Resources::Imports::Vulkan
