#pragma once

#if DEVELOPMENT
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Hooks/HookFunctions.hpp"
#include "Resources/Resources.hpp"
#include "Resources/Vulkan/VulkanLumaCBuffers.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"
#include "Trace/CbufferTracker.hpp"
#include "Trace/FrameCapture.hpp"
#include "Trace/ResourceReadback.hpp"
#include "Trace/Vulkan/VulkanStates.hpp"
#include "Trace/Watches.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"

namespace Luma {
namespace Trace {
namespace Readback {
namespace Vulkan {
struct ArmedCall;
} // namespace Vulkan
} // namespace Readback

namespace DebugDraw {
namespace Vulkan {
struct Recorded;
} // namespace Vulkan
} // namespace DebugDraw

namespace Vulkan {
struct RecordedCall
{
   Capture::Event event;
   // Of a draw or a dispatch: what its descriptors point to is described when it's submitted, the game may write them until then
   BoundDescriptors bound;
   // A draw on a secondary command buffer that wasn't told its targets: they're found when the primary one runs it
   bool needs_targets = false;
   BlendState blend;
   std::shared_ptr<const Resources::Upgrade::Vulkan::Learned> learned; // Null for nothing. Complete at the submit.
};

// Of a constant buffer the CPU hasn't mapped, made at the call
struct ConstantCopy
{
   std::shared_ptr<Resources::CBufferReadback::Vulkan::Copy> copy; // Null for one it has
   VkDeviceSize size = 0;
   std::string source; // The buffer and its range: a descriptor written after the call can have another one
};

// A call of the shader whose constant buffer is tracked
struct TrackedCall
{
   uint64_t generation = 0;
   const Shaders::Database::Shader* shader = nullptr;
   BoundDescriptors bound;
   std::optional<Capture::ConstantBuffer> recorded; // When push constants or one of Luma's are tracked
   ConstantCopy copy;
};

// A constant buffer a watch reads at the call, once it's submitted
struct WatchedCall
{
   Watches::CbufferRead read;
   BoundDescriptors bound;
   std::optional<Capture::ConstantBuffer> recorded; // Same
   ConstantCopy copy;
};

// What the development tools keep of a command buffer until it's submitted. Reset by vkBeginCommandBuffer.
struct Recording
{
   std::vector<RecordedCall> calls;
   std::vector<TrackedCall> tracked;
   std::vector<WatchedCall> watched;
   uint32_t draws = 0; // Every draw and dispatch, captured or not
   uint32_t writes = 0; // Draws, dispatches and attachment clears
   std::shared_ptr<Readback::Vulkan::ArmedCall> deferred; // To read once its pass can be split
   std::shared_ptr<DebugDraw::Vulkan::Recorded> debug_draw; // Copies to show, null while there is nothing to
};

// A view the call binds, as a readback copies it
struct BoundView
{
   std::shared_ptr<const ImageView> image;
   VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
   std::shared_ptr<const Buffer> buffer;
   VkDeviceSize offset = 0;
   VkDeviceSize size = 0;
   VkFormat format = VK_FORMAT_UNDEFINED; // A texel buffer's
   std::vector<std::byte> contents; // Push constants

   // Whether it's the same view: the contents aren't compared
   bool operator==(const BoundView& other) const;
};

// How the trace names a handle
std::string FormatId(uint64_t id);
// Why a call's view can't be copied
std::string DescribeMissing(const Readback::View& view);
// The aspect a view of an image with `aspects` is copied as: depth before stencil when its kind says none
VkImageAspectFlagBits GetAspect(Readback::ViewKind kind, VkImageAspectFlags aspects);

Recording& GetRecording(CommandBuffer& command_buffer);

Hooks::Vulkan::Functions GetCaptureFunctions();

// Runs a draw or a dispatch with its events, or skips it for the trace, and records it for a capture, a tracked constant buffer or a readback
void HandleCall(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Call& call, const std::function<void()>& run);

// A pass of Luma's as Draw recorded it. Its slots in space 0 are HLSL's registers.
struct LumaPass
{
   struct Shader
   {
      std::string_view name;
      const Shaders::CompiledShader* compiled = nullptr;
   };

   struct View
   {
      Readback::ViewKind kind = Readback::ViewKind::RenderTarget;
      uint32_t space = 0;
      uint32_t slot = 0;
      Resources::Database::Vulkan::Image image; // None, without a buffer: the shader reads zero
      std::string_view role; // Its name in the shader
      // Instead of an image
      Resources::Database::Vulkan::Buffer buffer;
      VkFormat format = VK_FORMAT_UNDEFINED; // Of a typed one
   };

   struct BoundSampler
   {
      uint32_t slot = 0;
      std::shared_ptr<const Sampler> sampler; // Null for one that isn't known
   };

   std::string_view name;
   std::array<Shader, 2> shaders; // The vertex and the pixel shader, or the compute shader
   bool compute = false;
   std::vector<View> views;
   std::vector<BoundSampler> samplers;
   std::span<const std::byte> constants;
   uint32_t constants_register = 0;
   std::span<const std::byte> settings; // Of Luma's cbuffers
   std::span<const std::byte> data;

   struct CBuffer
   {
      uint32_t entry = 0; // Of Resources::Database
      uint32_t slot = 0;
      std::span<const std::byte> contents;
   };

   std::vector<CBuffer> cbuffers; // All in Luma's set, for a pass that binds others than those two
   // Of a draw
   VkViewport viewport = {};
   VkRect2D scissor = {};
   VkPipelineColorBlendAttachmentState blend = {};
   VkPipelineDepthStencilStateCreateInfo depth_stencil = {};
   uint32_t vertex_count = 0;
   std::array<uint32_t, 3> groups = {}; // Of a dispatch
};

// While capturing, after the pass
void RecordLumaPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const LumaPass& pass);

// The name of super resolution's pass in a capture and for a readback
std::string GetSrPassName(std::string_view provider);
// `inputs`: color, depth, motion vectors, exposure, reactive and transparency, null without one
void AddSrPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Capture::SrInfo& info, std::span<const Resources::Database::Vulkan::Image* const> inputs,
   const Resources::Database::Vulkan::Image& output);

// Before the tracker's: takes over what the secondary ones recorded
void OnExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries);

// While capturing: a copy or a clear. `describe` fills the event.
void RecordResourceEvent(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const std::function<void(Capture::Event&)>& describe);

// The handles alone are the same type on x86
struct ImageHandle
{
   VkImage handle = VK_NULL_HANDLE;
};

struct BufferHandle
{
   VkBuffer handle = VK_NULL_HANDLE;
};

// Whether the shader has such a binding, or isn't known not to
bool Reads(const Shaders::Database::Shader& shader, Shaders::Container::BindingType type, uint32_t space, uint32_t slot);

Capture::Resource Describe(const Objects& objects, ImageHandle image);
Capture::Resource Describe(const Objects& objects, BufferHandle buffer);

// Before a submit: publishes what its command buffers recorded, in order
void OnSubmit(const DeviceDispatch& dispatch, VkQueue queue, std::span<const VkCommandBuffer> command_buffers);
// The same for a command buffer of Luma's own, which the statistics of the game's calls leave out
void OnSubmitLumaPasses(const DeviceDispatch& dispatch, VkQueue queue, std::span<const VkCommandBuffer> command_buffers);
// Presenting thread, once a frame
void ReadBackTracked();

// The view a call of `stage` binds at the set (`space`) and binding (`slot`), or its attachments
std::optional<BoundView> FindAttachment(const Targets& targets, const Readback::View& view);
std::optional<BoundView> FindBoundView(const Objects& objects, const CommandBuffer& command_buffer, const Readback::View& view, ShaderStage stage);
// One of Luma's textures for the replaced shaders, which FindBoundView doesn't have
bool IsLumaView(const Readback::View& view);
std::optional<BoundView> FindLumaView(const DeviceDispatch& dispatch, const CommandBuffer& command_buffer, const Readback::View& view, ShaderStage stage);
// The same for one that isn't an attachment or push constants
std::optional<BoundView> FindBoundDescriptor(const Objects& objects, const BoundDescriptors& bound, const Readback::View& view, ShaderStage stage);
// The image with the handle `id` where a shader of the call reads or writes it, if one does
std::optional<BoundView> FindBoundImage(const Objects& objects, const BoundDescriptors& bound, uint64_t id, bool& written);
} // namespace Vulkan
} // namespace Trace
} // namespace Luma
#endif
