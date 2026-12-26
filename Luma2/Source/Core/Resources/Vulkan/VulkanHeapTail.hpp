#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Resources/Vulkan/VulkanLumaCBuffers.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"

namespace Luma {
namespace Tracking {
namespace Vulkan {
struct CommandBuffer;
} // namespace Vulkan
} // namespace Tracking

namespace Resources {
namespace HeapTail {
// Luma's descriptors in a game with descriptor heaps (VK_EXT_descriptor_heap). Only those of the bound heaps can be read, and the game may use
// every byte of its own: the buffers its heaps are in are made larger, and the heaps are bound with that end. It has the static samplers, and blocks
// of a set's textures, each kept by the command buffers that use it.
namespace Vulkan {
using Hooks::Vulkan::DeviceDispatch;

inline constexpr uint32_t BLOCKS = 256;

// How the device wants the descriptors in a heap
struct Layout
{
   VkDeviceSize sampler_alignment = 1;
   VkDeviceSize sampler_stride = 0;
   VkDeviceSize image_alignment = 1;
   VkDeviceSize image_stride = 0;

   explicit Layout(const VkPhysicalDeviceDescriptorHeapPropertiesEXT& properties);
};

// Of a buffer, after the game's bytes
class Tail;

// What a game's buffer gets behind its end, 0 for one that has no heaps or can't have it
VkDeviceSize GetSize(const DeviceDispatch& dispatch, const VkBufferCreateInfo& info);
// Of a new buffer, null for one that wasn't made larger
std::shared_ptr<Tail> MakeTail(const DeviceDispatch& dispatch, const VkBufferCreateInfo& game, bool larger);
// The driver refused the larger buffer: the game's is made
void OnRefused(VkResult result);
// A buffer has one: the game's mappings are to reach it
bool HasTails(const DeviceDispatch& dispatch);
// The game's fill of a whole buffer, without Luma's end of it
VkDeviceSize GetSizeToFill(const DeviceDispatch& dispatch, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size);

enum class Heap : uint8_t
{
   Resources,
   Samplers,
};

// The heap to bind in place of the game's, always the same for one: secondary command buffers have to inherit just what is bound
VkBindHeapInfoEXT Extend(const DeviceDispatch& dispatch, Heap heap, const VkBindHeapInfoEXT& game);

// The begin of a secondary command buffer that inherits heaps. Points into the game's and into itself.
class BeginRequest
{
public:
   BeginRequest(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo& game);
   BeginRequest(const BeginRequest&) = delete;
   BeginRequest& operator=(const BeginRequest&) = delete;

   const VkCommandBufferBeginInfo& Get() const { return info; }

private:
   VkCommandBufferBeginInfo info = {};
   VkCommandBufferInheritanceInfo inheritance = {};
   std::vector<Upgrade::Vulkan::InheritedStructure> chain;
   VkBindHeapInfoEXT resources = {};
   VkBindHeapInfoEXT samplers = {};
};

// Puts the textures and the static samplers in the bound heaps for what the command buffer runs next. The error says why they can't be there.
std::expected<LumaCBuffers::Vulkan::HeapIndices, std::string> Write(const DeviceDispatch& dispatch, Tracking::Vulkan::CommandBuffer& command_buffer,
   std::span<const LumaCBuffers::Vulkan::TextureBinding> textures, bool reads_samplers);

struct Stats
{
   uint32_t heaps = 0; // Buffers with a tail
   uint32_t without_tail = 0; // Made so far
   uint32_t blocks = 0; // In use
   uint32_t refusals = 0; // Of Write
   std::string error; // The last one
};

// Of all devices
Stats GetStats();
} // namespace Vulkan
} // namespace HeapTail
} // namespace Resources
} // namespace Luma
