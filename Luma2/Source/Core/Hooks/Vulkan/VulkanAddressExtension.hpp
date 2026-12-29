#pragma once

#include <cstddef>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Utils/Vulkan/VulkanArena.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
// Of a device with VK_KHR_buffer_device_address in place of the game's VK_EXT_buffer_device_address (DeviceCreation::replaces_address_extension)

// Whether a device of this process may become one
bool CanReplaceAddressExtension();
// What it needs hooked besides the features' functions, null for the others
PFN_vkVoidFunction LookupAddressDetour(std::string_view name);
// Its shaders may name the EXT version's SPIR-V extension, which the KHR one doesn't have. Only the driver gets them renamed: the game's code is what
// Luma hashes, dumps and replaces. Before the game gets the device.
void RenameShaderExtensions(VkDevice device);
// The same for the code that pipeline stages have in place of a module. False when they stay.
bool RenameInlineCode(std::span<VkPipelineShaderStageCreateInfo> stages, Utils::Vulkan::Arena& arena);
// Tells once that the code in the stages stays, if it needed that
void ReportInlineCode(std::span<const VkPipelineShaderStageCreateInfo> stages);

// The game's allocation, for buffers with an address too: only the KHR version asks for the flag. Points into the game's and itself.
class AddressableMemory
{
public:
   explicit AddressableMemory(const VkMemoryAllocateInfo& game);
   AddressableMemory(const AddressableMemory&) = delete;
   AddressableMemory& operator=(const AddressableMemory&) = delete;

   const VkMemoryAllocateInfo& Get() const { return info; }

private:
   VkMemoryAllocateInfo info;
   VkMemoryAllocateFlagsInfo flags = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
   std::vector<std::unique_ptr<std::byte[]>> copies; // Of the game's structures ahead of its own flags
};
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
