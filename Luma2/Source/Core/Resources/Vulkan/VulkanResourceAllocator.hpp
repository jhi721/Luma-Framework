#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Resources/Vulkan/VulkanOwner.hpp"

// Luma's own images and buffers. Between passes the images are in VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: a pass that needs another one brings them back.
namespace Luma {
namespace Resources {
namespace Allocator {
namespace Vulkan {
using Resources::Vulkan::Owned;
using Resources::Vulkan::Owner;

inline constexpr VkImageLayout REST_LAYOUT = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

struct ImageDesc
{
   std::string name; // For the logs
   VkImageType type = VK_IMAGE_TYPE_2D;
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkExtent3D extent = {1, 1, 1};
   uint32_t mips = 1;
   uint32_t layers = 1;
   VkImageUsageFlags usage = 0; // Besides sampling and copies
   bool cube = false;
   bool transient = false; // Of the pool (AcquireTransient): counted with the temporaries

   // The image's, whole
   VkImageUsageFlags GetUsage() const { return usage | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; }
};

// Whether an image made as `existing` can stay when `requested` is asked for: the same, with at least the usage
bool Fits(const ImageDesc& existing, const ImageDesc& requested);

struct ViewDesc
{
   VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D;
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkImageSubresourceRange range = {};
   bool opaque = false; // Its alpha reads as 1

   bool operator==(const ViewDesc& other) const;
};

struct AllocatedImage
{
   VkImage handle = VK_NULL_HANDLE;
   uint64_t size = 0;
   Owned owned; // The image and its memory
};

// What failed
struct AllocationError
{
   std::string_view step;
   VkResult result = VK_SUCCESS;
};

// Without a log. `info` without queue families: the game's passes on any of its queues may use the image. Else only those it names may.
std::expected<AllocatedImage, AllocationError> Allocate(const std::shared_ptr<Owner>& owner, VkImageCreateInfo info);
// Null, without a log, if the driver refuses it
VkImageView CreateView(const std::shared_ptr<Owner>& owner, VkImage image, VkImageViewType type, VkFormat format, const VkImageSubresourceRange& range, Owned& owned);

class Image
{
public:
   Image(std::shared_ptr<Owner> owner, ImageDesc desc)
       : owner(std::move(owner)), desc(std::move(desc))
   {
   }

   ~Image();
   Image(const Image&) = delete;
   Image& operator=(const Image&) = delete;

   VkImage GetHandle() const { return allocated.handle; }

   const ImageDesc& GetDesc() const { return desc; }

   uint64_t GetSize() const { return allocated.size; }

   // The whole of it
   VkImageSubresourceRange GetRange() const;
   // Any thread: kept as long as the image. Null if the driver refused it.
   VkImageView GetView(const ViewDesc& view) const;

private:
   friend std::shared_ptr<Image> Create(const std::shared_ptr<Owner>& owner, const ImageDesc& desc);

   std::shared_ptr<Owner> owner;
   ImageDesc desc;
   AllocatedImage allocated; // Released after its views
   mutable std::mutex mutex; // Before the owner's
   mutable std::vector<std::pair<ViewDesc, VkImageView>> views;
   mutable std::vector<Owned> owned_views;
};

// In VK_IMAGE_LAYOUT_UNDEFINED: Database::Vulkan's uploads bring it to its own. Null, with a log, if the device can't have it.
std::shared_ptr<Image> Create(const std::shared_ptr<Owner>& owner, const ImageDesc& desc);

// In memory the CPU writes without flushes
struct MappedBuffer
{
   VkBuffer handle = VK_NULL_HANDLE;
   std::byte* data = nullptr;
   Owned owned; // The buffer and its memory
};

// `preferred`: what else its memory is where the device has such a type
std::expected<MappedBuffer, VkResult> CreateMappedBuffer(const std::shared_ptr<Owner>& owner, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags preferred = 0);

// In the GPU's own memory
struct DeviceBuffer
{
   VkBuffer handle = VK_NULL_HANDLE;
   VkDeviceSize size = 0;
   Owned owned; // The buffer and its memory
   VkDeviceAddress address = 0; // With VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
};

// The game's passes on any of its queues may use it
std::expected<DeviceBuffer, VkResult> CreateDeviceBuffer(const std::shared_ptr<Owner>& owner, VkDeviceSize size, VkBufferUsageFlags usage);
} // namespace Vulkan
} // namespace Allocator
} // namespace Resources
} // namespace Luma
