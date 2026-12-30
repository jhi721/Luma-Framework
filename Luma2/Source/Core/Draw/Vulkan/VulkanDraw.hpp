#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "Common/Math.hpp"
#include "Resources/Resources.hpp"

// Included by Draw.hpp. Luma's passes on the command buffer of a draw event. Each leaves the game's render pass if it's in one, waits for what was
// recorded before it and makes what it wrote visible to what comes after. The game's pass and state are back before its own next command, once
// for all of them. All return false with nothing recorded, and log why once, when they can't run.
namespace Luma {
namespace Game {
namespace Vulkan {
struct Call;
} // namespace Vulkan
} // namespace Game

namespace Draw {
namespace Vulkan {
using Resources::Database::Vulkan::Buffer;
using Resources::Database::Vulkan::Image;

// An image for an entry the shaders request by its name, instead of what the entry is now
struct NamedImage
{
   uint64_t entry = 0; // "name"_h
   Image image;
};

// A buffer for a register of the shaders, which has to be there: one that a shader declares is never left out. The caller keeps it alive
// (Resources::Database::Vulkan::Reference). Made with the usage of its kind: VK_BUFFER_USAGE_STORAGE_BUFFER_BIT for a structured or a byte address
// one, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT for a Buffer<> and VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT for a RWBuffer<>.
struct BufferBinding
{
   uint32_t slot = 0; // HLSL's register: tN of one that's read, uN of one that's written
   Buffer buffer;
   VkFormat format = VK_FORMAT_UNDEFINED; // Of a Buffer<> or a RWBuffer<>
};

// Read by the shaders in space 0: the sources from t0 and the buffers at registers they leave free, a constant buffer at `constants_register`, and
// two samplers that clamp: s0 linear and s1 point in a draw, s0 point and s1 linear in a dispatch. A texture of the shader without a source reads zero.
struct Inputs
{
   std::span<const Image> sources;
   std::span<const NamedImage> named;
   std::span<const BufferBinding> buffers;
   std::span<const std::byte> constants;
   uint32_t constants_register = 0;
   std::span<const VkSampler> samplers; // From s0, instead of the two where one isn't null (GetSampler)
   bool linear_first = false; // In a dispatch: the samplers as in a draw
};

// The depth a pass is tested against, with what is left of it written. A shader can read it too when it isn't written.
struct DepthTarget
{
   Image image; // One mip and layer, of the targets' size. Its stencil stays.
   bool write = false;
   VkCompareOp compare = VK_COMPARE_OP_ALWAYS;
};

inline constexpr size_t MAX_OUTPUTS = 8;

inline constexpr VkPipelineColorBlendAttachmentState OPAQUE_BLEND = {.srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
   .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
   .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};

// Luma's shaders over a whole target, with the textures they request and Luma's cbuffers
struct FullscreenPass
{
   std::string_view name; // In trace; unnamed: the pixel shader's name
   uint64_t vertex_shader = 0; // "Copy_VS"_h
   uint64_t pixel_shader = 0;
   Resources::Database::CustomData custom;
   Inputs inputs;
   Image target; // One mip and layer. Its contents stay where nothing is drawn. Null for a pass that only has a depth.
   Image second_target; // Optional, of the same size
   DepthTarget depth; // Optional
   bool clear = false; // First, in the viewport: the targets to zero, a depth that is written to 1
   // What the pixel shader writes itself, as a dispatch does (ComputePass). In D3D11 the registers start after the targets': a shader for both
   // APIs leaves u0 free.
   std::array<Image, MAX_OUTPUTS> outputs;
   std::span<const BufferBinding> written_buffers;
   Math::uint2 viewport_size; // Zero: the whole target
   VkPipelineColorBlendAttachmentState blend = OPAQUE_BLEND; // Of the target
   uint32_t vertex_count = 4; // 4: a strip; 3: one triangle
   // Draws nothing unless both shaders are of this generation (Resources::Database::GetGeneration), for temporal history
   std::optional<uint64_t> expected_generation;
};

struct ComputePass
{
   std::string_view name;
   uint64_t shader = 0;
   Resources::Database::CustomData custom;
   Inputs inputs;
   std::array<Image, MAX_OUTPUTS> outputs; // From u0: the first mip of each. Made with VK_IMAGE_USAGE_STORAGE_BIT.
   std::span<const BufferBinding> written_buffers; // At registers the outputs leave free
   std::array<uint32_t, 3> groups = {1, 1, 1};
   std::optional<uint64_t> expected_generation;
};

bool DrawFullscreen(VkCommandBuffer command_buffer, const FullscreenPass& pass);
bool DispatchCompute(VkCommandBuffer command_buffer, const ComputePass& pass);

// A sampler of Luma's for Inputs::samplers, the same one for the same info. It goes with the device. Null, with a log, if the device can't have it
// or the info has a chain.
VkSampler GetSampler(VkDevice device, const VkSamplerCreateInfo& info);

// An MSAA resolve in place of the game's (from on_copy): HDR-weighted for a colour, a sample of the pixel for a depth. A hardware one averages
// samples above 1 as they are, which leaves bright silhouettes aliased. The game registers `pixel_shader` from "Core/Luma_MSAAResolve_PS.hlsl" with
// its defines, MSAA_RESOLVE_DEPTH for a depth.
struct MSAAResolvePass
{
   uint64_t pixel_shader = 0;
   // Whole, of a single layer and the same size. The source is made to be sampled (VK_IMAGE_USAGE_SAMPLED_BIT), which games often leave out:
   // on_create_image. The target is a colour target, or a depth one: its stencil isn't resolved.
   Image source;
   Image target;
   // The shader's MSAA_RESOLVE_EXPOSURE inputs (t1 and b0), empty for none
   Image exposure;
   std::span<const std::byte> exposure_constants;
};

// False, with nothing drawn, while Luma is off, if the shader isn't compiled or the pair can't be bound: the caller keeps the game's
bool ResolveMSAA(VkCommandBuffer command_buffer, const MSAAResolvePass& pass);

// What the game's shader reads at a binding instead of what the game bound: an image, a sampler or both, or constants
struct BindingOverride
{
   uint32_t binding = 0;
   // Luma's, or the game's in a layout shaders can read. With the game's sampler, unless there's one here. For a storage image, which the shader may
   // write: one in VK_IMAGE_LAYOUT_GENERAL (Transition). It stays in it.
   Image image;
   std::span<const std::byte> constants; // The whole buffer
   uint32_t set = 0;
   uint32_t element = 0; // Of an array
   VkSampler sampler = VK_NULL_HANDLE; // GetSampler's, or the module's own. With the game's image, unless there's one here.
};

// A part of the push constants the game pushed, or of its push data
struct PushOverride
{
   uint32_t offset = 0;
   std::span<const std::byte> values;
};

// The game's own call with other descriptors and push constants, which only this one reads. Of the sets the game pushes, and those Luma can copy: with draw callbacks, all
// that have no flags and extensions. False, without the call, where it can't.
bool DrawOriginal(const Game::Vulkan::Call& call, std::span<const BindingOverride> overrides, std::span<const PushOverride> pushes = {});

// Luma's sampler of the filter without mips, clamped to the edge. Valid while the device lives, null if it can't be made.
VkSampler GetSampler(VkDevice device, VkFilter filter);

// `source` into the whole of `target` with "Copy_VS" and "Copy_PS" (point), or "Scale_VS" and "Scale_PS" (bilinear)
bool Copy(VkCommandBuffer command_buffer, const Image& source, const Image& target);
bool Scale(VkCommandBuffer command_buffer, const Image& source, const Image& target);

// Before a callback records commands of its own (an upscaler's): outside the game's render pass, with everything before it done. What it binds is
// replaced by the game's state before the game's next command. False, with a log of the name, where the pass can't be left.
bool LeaveRenderPass(VkCommandBuffer command_buffer, std::string_view name = "commands of the game's module");
// Moves an image to another layout, after everything before and before everything after. The caller moves it back: Luma's textures to
// SHADER_READ_ONLY_OPTIMAL, the game's to where they were. Outside a render pass (LeaveRenderPass).
void Transition(VkCommandBuffer command_buffer, Image& image, VkImageLayout layout);
} // namespace Vulkan

using Vulkan::Copy;

// Single-sample images made for shaders to write (VK_IMAGE_USAGE_STORAGE_BIT) and, in place or as a source, to read. Mips starts from level zero.
bool SanitizeRGBA(VkCommandBuffer command_buffer, const Vulkan::Image& texture);
bool SanitizeAlpha(VkCommandBuffer command_buffer, const Vulkan::Image& texture);
bool GenerateSanitizedMips(VkCommandBuffer command_buffer, const Vulkan::Image& texture);
bool KarisAverage(VkCommandBuffer command_buffer, const Vulkan::Image& source, const Vulkan::Image& target);
bool NormalizeLUT3D(VkCommandBuffer command_buffer, const Vulkan::Image& source, const Vulkan::Image& target);
} // namespace Draw
} // namespace Luma
