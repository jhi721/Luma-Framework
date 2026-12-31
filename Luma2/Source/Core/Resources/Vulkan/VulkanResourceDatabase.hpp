#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Resources/Resources.hpp"
#include "Resources/Vulkan/VulkanCommandArena.hpp"
#include "Resources/Vulkan/VulkanLumaCBuffers.hpp"
#include "Resources/Vulkan/VulkanResourceAllocator.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"

namespace Luma {
namespace Resources {
namespace Database {
// Presenting thread, once a frame is presented
void ClearFrameTags(VkDevice device);
void Invalidate(VkDevice device, Invalidation reason);

namespace Vulkan {
using Hooks::Vulkan::DeviceDispatch;

// The game's module gives its replaced shaders textures: files, or ones it registered
bool IsNeeded();
// Loads the Textures folder's files. Nothing without the tracking of the command buffers.
void OnCreateDevice(VkDevice device);
// While the device lives, after the command buffers are forgotten (Tracking::Vulkan)
void OnDestroyDevice(const DeviceDispatch& dispatch);

// ---- Passes of Luma's ----

// What Luma records on the command buffer reads from it. Null without textures (OnCreateDevice).
Resources::Vulkan::CommandArena* GetArena(const DeviceDispatch& dispatch, Tracking::Vulkan::CommandBuffer& command_buffer);
const std::shared_ptr<Resources::Vulkan::Owner>& GetOwner(const DeviceDispatch& dispatch);
// A texture of Luma's without an entry, its holder keeps it alive: `data` or zero, once the command buffer it's first used on runs. Null, with a log, if
// the device can't have it.
Image CreateTexture(const DeviceDispatch& dispatch, const Allocator::Vulkan::ImageDesc& desc, std::vector<std::byte> data = {});

// What the entry is now, a tagged image of the game's in the layout it has on the command buffer
Image FindResource(const DeviceDispatch& dispatch, const Tracking::Vulkan::CommandBuffer& command_buffer, uint64_t name_hash);
// The image of the entry's last tag that the game submitted since the last present, for what Luma does at the present: another thread may be
// recording the next frame's tags already. Null without one.
Image FindSubmitted(VkDevice device, uint64_t name_hash);
// How a shader reads or writes an image: the view for it, in the arena or kept by Luma's image. The error says why there is none.
std::expected<VkImageView, std::string> GetView(Resources::Vulkan::CommandArena& arena, const Image& image, const Shaders::Spirv::Descriptor& descriptor);
// The same for one described in a heap: a binding without the view itself
std::expected<LumaCBuffers::Vulkan::TextureBinding, std::string> DescribeView(const Image& image, const Shaders::Spirv::Descriptor& descriptor);
// The binding `element` of the set for the stage, dynamic offset applied. None without one.
std::optional<Tracking::Vulkan::Descriptor> FindBoundDescriptor(const DeviceDispatch& dispatch, const Tracking::Vulkan::CommandBuffer& command_buffer, ShaderStage stage,
   uint32_t set, uint32_t binding, uint32_t element = 0);
// One texel of zero that fits the descriptor, of Luma's. Null if the device can't have it.
Image GetZero(const DeviceDispatch& dispatch, const Shaders::Spirv::Descriptor& descriptor);
// Sampled in the layout?
bool IsReadable(VkImageLayout layout);

// A texture of Luma's descriptor set, for the entry now: this frame's tag if it can be read where the command buffer has it, Luma's own, or zero.
// The error is a .dds that couldn't be loaded: the shader can't run. `in_heap`: without a view (DescribeView).
std::expected<LumaCBuffers::Vulkan::TextureBinding, std::string> GetTextureBinding(const DeviceDispatch& dispatch, Tracking::Vulkan::CommandBuffer& command_buffer,
   uint32_t entry, const Shaders::Spirv::Descriptor& descriptor, bool in_heap = false);

// ---- The game's calls ----

// Before a draw or a dispatch: Luma's textures for the variant bound. False when it can't have them: the game's own pipeline is bound for the
// call, BindVariant brings the variant back after it.
bool BindForCall(const DeviceDispatch& dispatch, Tracking::Vulkan::CommandBuffer& command_buffer, bool compute);
void BindVariant(const DeviceDispatch& dispatch, const Tracking::Vulkan::CommandBuffer& command_buffer, bool compute);
// The primary command buffer uses what the secondaries do (Reference) and has their tags, for its submission
void OnExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries);
// Before the game submits to `queue`, on its thread: the contents of the textures made since the last submission are there for the command
// buffers, and their tags are the frame's. Without a wait on the CPU: the game may submit work before what it waits for.
void OnSubmit(const DeviceDispatch& dispatch, VkQueue queue, std::span<const VkCommandBuffer> command_buffers);
// Whether the submission may write one of the `objects` (Image::object): it uses or tags one, or has a command buffer that isn't known. Before OnSubmit,
// on a device with DeviceDispatch::follows_fg_inputs.
bool MayWrite(const DeviceDispatch& dispatch, std::span<const VkCommandBuffer> command_buffers, std::span<const void* const> objects);
// Before a submission of Luma's own that uses the image
void OnSubmit(const DeviceDispatch& dispatch, VkQueue queue, const Image& used);

// ---- Dev tools ----

struct ManagedTexture
{
   std::string_view name;
   Image image;
   uint64_t bytes = 0;
   bool tagged = false;
   bool reference = false;
   bool loaded = false; // From a file
};

// The entries that have a texture or a tag now
std::vector<ManagedTexture> GetTextures(const DeviceDispatch& dispatch);
} // namespace Vulkan
} // namespace Database
} // namespace Resources
} // namespace Luma
