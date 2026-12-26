#include "Resources/Vulkan/VulkanResourceAllocator.hpp"

#include <algorithm>
#include <format>

#include "Log/Log.hpp"
#include "Resources/ResourceAllocator.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma {
namespace Resources {
namespace Allocator {
namespace Vulkan {
namespace {
// In the device's own memory if there is such a type
VkResult AllocateMemory(const Owner& owner, const VkMemoryRequirements& requirements, VkDeviceMemory& memory, bool has_address = false)
{
   const std::optional<uint32_t> type = owner.FindMemoryType(requirements.memoryTypeBits, {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0});
   if (!type)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   constexpr VkMemoryAllocateFlagsInfo FLAGS = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
   const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = has_address ? &FLAGS : nullptr,
      .allocationSize = requirements.size,
      .memoryTypeIndex = *type};
   return owner.functions.AllocateMemory(owner.device, &info, nullptr, &memory);
}
} // namespace

bool Fits(const ImageDesc& existing, const ImageDesc& requested)
{
   return existing.type == requested.type && existing.format == requested.format && existing.extent.width == requested.extent.width &&
      existing.extent.height == requested.extent.height && existing.extent.depth == requested.extent.depth && existing.mips == requested.mips &&
      existing.layers == requested.layers && existing.cube == requested.cube && (existing.usage & requested.usage) == requested.usage;
}

bool ViewDesc::operator==(const ViewDesc& other) const
{
   return type == other.type && format == other.format && range.aspectMask == other.range.aspectMask && range.baseMipLevel == other.range.baseMipLevel &&
      range.levelCount == other.range.levelCount && range.baseArrayLayer == other.range.baseArrayLayer && range.layerCount == other.range.layerCount && opaque == other.opaque;
}

Image::~Image()
{
   if (allocated.handle == VK_NULL_HANDLE)
      return;
   if (desc.transient)
      Internal::CountTransient(-1, allocated.size);
   else
      Internal::RemoveTexture(this);
}

VkImageSubresourceRange Image::GetRange() const
{
   return {Utils::Format::Vulkan::GetAspects(desc.format), 0, desc.mips, 0, desc.layers};
}

VkImageView Image::GetView(const ViewDesc& view) const
{
   std::scoped_lock lock(mutex);
   if (const auto it = std::ranges::find(views, view, &std::pair<ViewDesc, VkImageView>::first); it != views.end())
      return it->second;
   const VkImageViewCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = allocated.handle,
      .viewType = view.type,
      .format = view.format,
      .components = {.a = view.opaque ? VK_COMPONENT_SWIZZLE_ONE : VK_COMPONENT_SWIZZLE_IDENTITY},
      .subresourceRange = view.range};
   VkImageView created = VK_NULL_HANDLE;
   Hooks::Scope::Guard scope;
   if (const VkResult result = owner->functions.CreateImageView(owner->device, &info, nullptr, &created); result != VK_SUCCESS)
   {
      Log::Error("Vulkan: a view of Luma's texture \"{}\" couldn't be created ({})", desc.name, int32_t(result));
      created = VK_NULL_HANDLE;
   }
   else
      owned_views.emplace_back(owner, &Hooks::Vulkan::DeviceFunctions::DestroyImageView, created);
   views.emplace_back(view, created);
   return created;
}

std::expected<AllocatedImage, AllocationError> Allocate(const std::shared_ptr<Owner>& owner, VkImageCreateInfo info)
{
   if (const std::vector<uint32_t>& families = owner->creation.queue_families; families.size() > 1 && info.queueFamilyIndexCount == 0)
   {
      info.sharingMode = VK_SHARING_MODE_CONCURRENT;
      info.queueFamilyIndexCount = uint32_t(families.size());
      info.pQueueFamilyIndices = families.data();
   }
   Hooks::Scope::Guard scope;
   const Hooks::Vulkan::DeviceFunctions& functions = owner->functions;
   VkImage handle = VK_NULL_HANDLE;
   if (const VkResult result = functions.CreateImage(owner->device, &info, nullptr, &handle); result != VK_SUCCESS)
      return std::unexpected(AllocationError{"vkCreateImage", result});
   VkMemoryRequirements requirements = {};
   functions.GetImageMemoryRequirements(owner->device, handle, &requirements);
   VkDeviceMemory memory = VK_NULL_HANDLE;
   VkResult result = AllocateMemory(*owner, requirements, memory);
   if (result == VK_SUCCESS)
      result = functions.BindImageMemory(owner->device, handle, memory, 0);
   Owned owned(owner, [handle, memory](const Owner& owner) {
      owner.functions.DestroyImage(owner.device, handle, nullptr);
      owner.functions.FreeMemory(owner.device, memory, nullptr);
   });
   if (result != VK_SUCCESS)
      return std::unexpected(AllocationError{"its memory", result});
   return AllocatedImage{handle, requirements.size, std::move(owned)};
}

VkImageView CreateView(const std::shared_ptr<Owner>& owner, VkImage image, VkImageViewType type, VkFormat format, const VkImageSubresourceRange& range, Owned& owned)
{
   const VkImageViewCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image, .viewType = type, .format = format, .subresourceRange = range};
   VkImageView created = VK_NULL_HANDLE;
   Hooks::Scope::Guard scope;
   if (owner->functions.CreateImageView(owner->device, &info, nullptr, &created) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   owned = Owned(owner, &Hooks::Vulkan::DeviceFunctions::DestroyImageView, created);
   return created;
}

std::shared_ptr<Image> Create(const std::shared_ptr<Owner>& owner, const ImageDesc& desc)
{
   std::expected<AllocatedImage, AllocationError> allocated = Allocate(owner,
      {
         .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
         .flags = desc.cube ? VkImageCreateFlags(VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) : 0,
         .imageType = desc.type,
         .format = desc.format,
         .extent = desc.extent,
         .mipLevels = desc.mips,
         .arrayLayers = desc.layers,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .tiling = VK_IMAGE_TILING_OPTIMAL,
         .usage = desc.GetUsage(),
      });
   if (!allocated)
   {
      Log::Error("Vulkan: Luma's texture \"{}\" ({}x{}x{}, VkFormat {}) couldn't be created, {} failed ({})", desc.name, desc.extent.width, desc.extent.height,
         desc.extent.depth, uint32_t(desc.format), allocated.error().step, int32_t(allocated.error().result));
      return nullptr;
   }
   auto image = std::make_shared<Image>(owner, desc);
   image->allocated = std::move(*allocated);
   if (desc.transient)
   {
      Internal::CountTransient(1, image->allocated.size);
      return image;
   }
   Internal::AddTexture(image.get(), {.name = desc.name, .api = Api::Vulkan, .width = desc.extent.width, .height = desc.extent.height, .depth = desc.extent.depth, .format = Utils::Format::Vulkan::ToDXGI(desc.format), .bytes = image->allocated.size});
   return image;
}

std::expected<MappedBuffer, VkResult> CreateMappedBuffer(const std::shared_ptr<Owner>& owner, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags preferred)
{
   Hooks::Scope::Guard scope;
   const Hooks::Vulkan::DeviceFunctions& functions = owner->functions;
   const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
   VkBuffer buffer = VK_NULL_HANDLE;
   VkResult result = functions.CreateBuffer(owner->device, &info, nullptr, &buffer);
   if (result != VK_SUCCESS)
      return std::unexpected(result);
   VkMemoryRequirements requirements = {};
   functions.GetBufferMemoryRequirements(owner->device, buffer, &requirements);
   constexpr VkMemoryPropertyFlags MAPPED = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   VkDeviceMemory memory = VK_NULL_HANDLE;
   void* mapped = nullptr;
   result = Utils::Vulkan::AllocateMemory(owner->GetMemoryProperties(), requirements.size, requirements.memoryTypeBits, {MAPPED | preferred, MAPPED}, [&](uint32_t type) {
      const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size, .memoryTypeIndex = type};
      return functions.AllocateMemory(owner->device, &info, nullptr, &memory);
   });
   if (result == VK_SUCCESS)
      result = functions.BindBufferMemory(owner->device, buffer, memory, 0);
   if (result == VK_SUCCESS)
      result = functions.MapMemory(owner->device, memory, 0, VK_WHOLE_SIZE, 0, &mapped);
   Owned owned(owner, [buffer, memory](const Owner& owner) {
      owner.functions.DestroyBuffer(owner.device, buffer, nullptr);
      owner.functions.FreeMemory(owner.device, memory, nullptr);
   });
   if (result != VK_SUCCESS)
      return std::unexpected(result);
   return MappedBuffer{buffer, static_cast<std::byte*>(mapped), std::move(owned)};
}

std::expected<DeviceBuffer, VkResult> CreateDeviceBuffer(const std::shared_ptr<Owner>& owner, VkDeviceSize size, VkBufferUsageFlags usage)
{
   Hooks::Scope::Guard scope;
   const Hooks::Vulkan::DeviceFunctions& functions = owner->functions;
   const std::vector<uint32_t>& families = owner->creation.queue_families;
   const bool shared = families.size() > 1;
   const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = size,
      .usage = usage,
      .sharingMode = shared ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
      .queueFamilyIndexCount = shared ? uint32_t(families.size()) : 0,
      .pQueueFamilyIndices = shared ? families.data() : nullptr};
   VkBuffer buffer = VK_NULL_HANDLE;
   VkResult result = functions.CreateBuffer(owner->device, &info, nullptr, &buffer);
   if (result != VK_SUCCESS)
      return std::unexpected(result);
   VkMemoryRequirements requirements = {};
   functions.GetBufferMemoryRequirements(owner->device, buffer, &requirements);
   const bool has_address = usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
   VkDeviceMemory memory = VK_NULL_HANDLE;
   result = AllocateMemory(*owner, requirements, memory, has_address);
   if (result == VK_SUCCESS)
      result = functions.BindBufferMemory(owner->device, buffer, memory, 0);
   Owned owned(owner, [buffer, memory](const Owner& owner) {
      owner.functions.DestroyBuffer(owner.device, buffer, nullptr);
      owner.functions.FreeMemory(owner.device, memory, nullptr);
   });
   if (result != VK_SUCCESS)
      return std::unexpected(result);
   const VkBufferDeviceAddressInfo address = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buffer};
   return DeviceBuffer{buffer, size, std::move(owned), has_address ? functions.GetBufferDeviceAddress(owner->device, &address) : 0};
}
} // namespace Vulkan
} // namespace Allocator
} // namespace Resources
} // namespace Luma
