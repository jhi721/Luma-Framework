#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

#include "Common/ShaderStage.hpp"
#include "Resources/ResourceTypes.hpp"

// Included by Resources.hpp, after the types all the APIs share. The entries' objects on a Vulkan device, for the game's draw events: a
// command buffer here is the one of a Game::Vulkan::Call.
namespace Luma {
namespace Resources {
namespace Allocator {
namespace Vulkan {
class Image;
} // namespace Vulkan
} // namespace Allocator

namespace Database {
namespace Vulkan {
// An image of the game's or of Luma's, or a part of it, for a pass or a tag
struct Image
{
   explicit operator bool() const { return image != VK_NULL_HANDLE; }

   // Of the first mip of the range
   VkExtent3D GetSize() const;

   VkImage image = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE; // The one the game bound, or the whole of Luma's. Draw::Vulkan makes the ones its passes need.
   VkFormat format = VK_FORMAT_UNDEFINED; // The view's
   VkImageType type = VK_IMAGE_TYPE_2D;
   VkExtent3D extent = {}; // Of the image's first mip
   VkImageSubresourceRange range = {}; // Without VK_REMAINING_*
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   VkImageUsageFlags usage = 0;
   bool cube = false; // Its layers can be a cube's faces
   // Where it is now, on the command buffer it was found on: passes and copies bring it back there. Luma's own textures are always in
   // SHADER_READ_ONLY_OPTIMAL between passes. UNDEFINED if it isn't known: no pass takes it then.
   VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
   // Luma's, kept alive. Null for the game's.
   std::shared_ptr<const Allocator::Vulkan::Image> object;
   bool opaque = false; // Shaders read its alpha as 1
};

// Luma's own texture for an entry. Its holder keeps it alive. What the game's command buffers use of it stays until they're done.
struct Texture : Image
{
   bool created = false; // By this call: it reads zero, or its initial data
};

struct TextureDesc
{
   uint32_t width = 0;
   uint32_t height = 0;
   uint32_t depth = 1; // More than 1: a 3D texture
   uint32_t mips = 1;
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkImageUsageFlags usage = 0; // Besides sampling and copies: VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, STORAGE_BIT...
   std::span<const std::byte> data = {}; // Of a new one: all its mips, tightly packed, the largest first
};

struct EntryResource : Image
{
   bool tagged = false; // Since the last present
   bool reference = false; // The game's image (a Reference tag of it), not Luma's texture or a copy
};

struct Buffer
{
   VkBuffer buffer = VK_NULL_HANDLE;
   VkDeviceSize offset = 0; // With the dynamic one
   VkDeviceSize size = 0;
};

// ---- What the game bound for the call ----

// The image at `binding` of descriptor set `set`, null without one there. A dispatch's with ShaderStage::Compute.
Image FindBoundImage(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t set, uint32_t binding, uint32_t element = 0);
// The color attachment at `slot` of the current pass, and its depth stencil
Image FindBoundTarget(VkCommandBuffer command_buffer, uint32_t slot);
Image FindBoundDepth(VkCommandBuffer command_buffer);
// A uniform or storage buffer
Buffer FindBoundBuffer(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t set, uint32_t binding, uint32_t element = 0);
// What the CPU wrote so far in the buffer bound there. False if the CPU can't read it or it's smaller.
bool ReadBoundCBuffer(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t set, uint32_t binding, std::span<std::byte> destination);
// By D3D's registers, for a game on DXVK: `shader` is the game's as a draw event has it (Call::hashes). The image at t`slot`, which is D3D9's s`slot`.
Image FindDxvkImage(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t shader, uint32_t slot);
// D3D9's float constants at `registers`: all that the shader reads of them, in ascending order (on AMD DXVK 3 has them in that order, without their numbers).
// DXVK 3 has them in video memory only: they are some frames old, and need Bindings::Options::read_buffers (CBufferReadback::Vulkan::ReadBytes).
// False if there's no copy yet, or the shader doesn't have these: the log and the dev MCP's status tell why.
bool ReadDxvkConstants(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t shader, std::span<const uint32_t> registers, std::span<std::array<float, 4>> values);
// The same as the call reads them (CBufferReadback::Vulkan::ReadNow), which needs Bindings::Options::track_uploads
bool ReadDxvkConstantsNow(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t shader, std::span<const uint32_t> registers, std::span<std::array<float, 4>> values);
// What the game pushed, by offset. Valid until its next push.
std::span<const std::byte> GetPushConstants(VkCommandBuffer command_buffer);

// Keeps an image's `object` (or any other) until the GPU is done with the command buffer, and has a new one's first contents there before it
// runs. Draw::Vulkan's passes do it themselves, the game's module must for its own commands.
void Reference(VkCommandBuffer command_buffer, std::shared_ptr<const void> object);
} // namespace Vulkan

// Whether Luma's shader of that name compiled on the device
bool HasShader(VkDevice device, uint64_t name_hash);

// A tag gives the entry's readers the game's image, or a copy of it (Tag). A Reference is read by the replaced shaders where the game has it
// in a layout they can read. A copy leaves the game's render pass, which is resumed before its next command: refused where it can't be.
void TagResource(VkCommandBuffer command_buffer, uint64_t name_hash, const Vulkan::Image& image, Tag tag = Tag::Reference);
// Tags the entry's managed texture after a pass writes it
void TagResource(VkCommandBuffer command_buffer, uint64_t name_hash, Tag tag = Tag::Reference);
// The bound image, null if there is none
Vulkan::Image TagBoundImage(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t set, uint32_t binding, uint64_t name_hash, Tag tag = Tag::Reference);
Vulkan::Image TagBoundTarget(VkCommandBuffer command_buffer, uint32_t slot, uint64_t name_hash, Tag tag = Tag::Reference);
Vulkan::Image TagBoundDepth(VkCommandBuffer command_buffer, uint64_t name_hash, Tag tag = Tag::Reference);

// Luma's own texture for the entry, made (again when the description changes) to what's given. The entry is this texture from then on, until a
// tag. None, with a log, if the device can't have it.
std::optional<Vulkan::Texture> GetTexture(VkDevice device, uint64_t name_hash, const Vulkan::TextureDesc& desc);
std::optional<Vulkan::Texture> GetTexture(VkDevice device, uint64_t name_hash, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage);
// Luma's own texture for the entry if it has one: made by GetTexture, or a Textures-folder file by its name
std::optional<Vulkan::Texture> FindTexture(VkDevice device, uint64_t name_hash);
// What the entry is now: this frame's tag, or else Luma's own texture. Null without either.
Vulkan::EntryResource FindResource(VkDevice device, uint64_t name_hash);
} // namespace Database

namespace Allocator {
namespace Vulkan {
// A texture from the device's pool for work recorded on `command_buffer`, which keeps it until it's recorded again or freed: it goes back to the
// pool then. Its contents are undefined, and it's in SHADER_READ_ONLY_OPTIMAL: what writes it brings it back there, as Draw::Vulkan's passes do.
// `desc.data` isn't used. Null, with a log, if the device can't have it. A handle: nothing to release.
Database::Vulkan::Image AcquireTransient(VkCommandBuffer command_buffer, const Database::Vulkan::TextureDesc& desc);
} // namespace Vulkan
} // namespace Allocator

namespace Mirrors {
namespace Vulkan {
struct SeededTarget
{
   VkExtent2D size = {}; // Its real one
   bool scaled = false; // False until the game makes it again: draw to it in the game's size
};

// As the Direct3D 11 one: the target bound at `slot` starts the scaled chain, for a pass of the module's own that writes it in the window
// (Scaling::Mode::ResourcesAndViewports). None outside of it or for an image Luma can't scale.
std::optional<SeededTarget> SeedScaledTarget(VkCommandBuffer command_buffer, uint32_t slot, uint32_t shader_hash);
} // namespace Vulkan
} // namespace Mirrors

namespace Scaling {
// The game's viewport for the next draw at `index`, dynamic or fixed in its pipeline, before scaling. None while they aren't followed
// (Mode::None).
std::optional<VkViewport> GetViewport(VkCommandBuffer command_buffer, uint32_t index = 0);
} // namespace Scaling
} // namespace Resources
} // namespace Luma
