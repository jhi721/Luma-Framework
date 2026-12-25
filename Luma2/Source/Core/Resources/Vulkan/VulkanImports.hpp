#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>

#include <Windows.h>
#include <wrl/wrappers/corewrappers.h>

#include "Resources/Vulkan/VulkanResourceAllocator.hpp"

// Textures and fences made in D3D, as images and semaphores of the game's device: a 32 bit game's helper makes them in its process, and XeSS-FG's
// provider in this one, as Vulkan can't share its own with D3D. The device needs DEVICE_EXTENSIONS and UpscalerFeature::TimelineSemaphore.
namespace Luma::Resources::Imports::Vulkan {
using Allocator::Vulkan::AllocatedImage;
using Allocator::Vulkan::AllocationError;
using Resources::Vulkan::Owned;
using Resources::Vulkan::Owner;
using Handle = Microsoft::WRL::Wrappers::HandleT<Microsoft::WRL::Wrappers::HandleTraits::HANDLETraits>;

inline constexpr const char* DEVICE_EXTENSIONS[] = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME};

// Of the card, for a device that isn't made yet
std::expected<LUID, std::string> FindAdapter(const Hooks::Vulkan::InstanceDispatch& instance, VkPhysicalDevice physical_device);
// The adapter the other device has to use, or why the device can't import anything
std::expected<LUID, std::string> GetAdapter(const Hooks::Vulkan::InstanceDispatch& instance, const Hooks::Vulkan::DeviceDispatch& dispatch);

struct ImageDesc
{
   VkExternalMemoryHandleTypeFlagBits type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT; // Or D3D12_RESOURCE_BIT
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkExtent2D extent = {};
   VkImageUsageFlags usage = 0;
};

// Whether the device can import such a texture. To ask before the other process makes it, on a device with an adapter.
bool CanImport(const Hooks::Vulkan::InstanceDispatch& instance, VkPhysicalDevice physical_device, const ImageDesc& desc);
// A texture with one mip and one layer. In VK_IMAGE_LAYOUT_UNDEFINED, see BeginImages. The handle is closed, whatever the result.
std::expected<AllocatedImage, AllocationError> ImportImage(const std::shared_ptr<Owner>& owner, Handle handle, const ImageDesc& desc);

struct Semaphore
{
   VkSemaphore handle = VK_NULL_HANDLE;
   Owned owned;
};

// A D3D11 or D3D12 fence, as a timeline semaphore with its values. It reads UINT64_MAX once the process that made it has ended, which also
// ends every wait for it. The handle is closed, whatever the result.
std::expected<Semaphore, AllocationError> ImportFence(const std::shared_ptr<Owner>& owner, Handle handle);

// One of the device's own, at 0
std::expected<Semaphore, AllocationError> CreateTimeline(const std::shared_ptr<Owner>& owner);

// A handle that the other process gave this one in their message, which has 0 for none from then on
Handle TakeHandle(uint64_t& value);

// The images stay in VK_IMAGE_LAYOUT_GENERAL, where the other device expects them. Each hand-over needs the fence too: signaled after GiveImages,
// waited for before TakeImages. `family`: the command buffer's.
void BeginImages(const Hooks::Vulkan::DeviceFunctions& functions, VkCommandBuffer commands, std::span<const VkImage> images);
void GiveImages(const Hooks::Vulkan::DeviceFunctions& functions, VkCommandBuffer commands, uint32_t family, std::span<const VkImage> images);
void TakeImages(const Hooks::Vulkan::DeviceFunctions& functions, VkCommandBuffer commands, uint32_t family, std::span<const VkImage> images);
} // namespace Luma::Resources::Imports::Vulkan
