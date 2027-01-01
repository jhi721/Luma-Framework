#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "Common/Math.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Utils/Vulkan/VulkanArena.hpp"

// Texture upgrades on Vulkan. An image the rules pick is created in the upgraded format itself: its memory requirements are asked for after
// that, so the game makes room for it. What names a format follows the image: its views, a twin of each render pass and pipeline that draw to
// it (Shaders::Variants::Vulkan makes the pipelines), what secondary command buffers inherit, storage images in the shaders, and the copies,
// which convert through an image of the game's format. One the rules resize (custom_dimensions) or the scaling
// window's draws write (Scaling::Mode::ResourcesAndViewports) is made in the new size, and what the game says in coordinates of it is scaled: framebuffers, render areas, viewports, scissors, clears and copies. Formats and sizes are fixed once the image
// is made: when the rules change or the upgrades are turned on or off, Live makes another one in its place.
namespace Luma {
namespace Resources {
namespace Upgrade {
namespace Vulkan {
using Hooks::Vulkan::DeviceDispatch;

struct DeviceState;
struct Recording;

struct FormatPair
{
   VkFormat game = VK_FORMAT_UNDEFINED;
   VkFormat real = VK_FORMAT_UNDEFINED;

   bool operator==(const FormatPair&) const = default;
};

// The formats a pass with an upgraded image really draws to. One object for all that are the same, kept while the device lives.
struct TargetFormats
{
   // A render pass: the shape of the game's in its own formats, the same pointer for compatible ones, and one Luma's pipelines are made for.
   // Null with dynamic rendering, which has the formats per attachment instead.
   const std::string* game_pass = nullptr;
   VkRenderPass pass = VK_NULL_HANDLE;
   std::vector<FormatPair> colors;
   FormatPair depth;
   FormatPair stencil;
};

struct Stats
{
   uint32_t images = 0; // Upgraded and alive, the swapchains' too
   uint32_t refused_images = 0;
   uint32_t passes = 0; // Formats of passes seen (TargetFormats)
   uint32_t converted_copies = 0;
   uint32_t unhandled_copies = 0; // Skipped
   uint32_t skipped_secondaries = 0; // Recorded for other formats than the pass they ran in
   uint32_t stale_secondaries = 0; // Of them, skipped before and not recorded again since: their draws go on missing
   uint32_t patched_shaders = 0; // By Rules::patch_shader, or whose storage images lost their declared format
   uint32_t waiting_images = 0; // The game has to make them again for them to get their new size
   uint32_t shader_outputs = 0; // Kinds of images Chains' seeds and chains name: upgraded when the game makes one
};

// Before the game gets the device, ahead of the shader variants
void OnCreateDevice(VkDevice device);
// Images may be upgraded on it: its state can also be there for the usages alone
bool HasUpgrades(const DeviceDispatch& dispatch);
// While the device lives, after the shader variants
void OnDestroyDevice(VkDevice device);
Stats GetStats();

// ---- Images ----

// The create info with the upgraded format and the rules' size, when they want one and nothing in it stands against it (logged once per
// reason). Points into the game's and into itself.
class ImageRequest
{
public:
   // `upgrades`: false for one that keeps its format and size whatever the rules want
   ImageRequest(const DeviceDispatch& dispatch, const VkImageCreateInfo& game, bool upgrades = true);
   ImageRequest(const ImageRequest&) = delete;
   ImageRequest& operator=(const ImageRequest&) = delete;

   const VkImageCreateInfo& Get() const { return info; }

   VkImageUsageFlags GetGameUsage() const { return game_usage; }

   VkImageCreateFlags GetGameFlags() const { return game_flags; }

   // It keeps its format, but a pass may have to resolve it to an upgraded image, or one to it
   bool MayResolve() const { return may_resolve; }

   // What the game asked for, UNDEFINED when it isn't upgraded
   VkFormat GetGameFormat() const { return upgrade ? game_format : VK_FORMAT_UNDEFINED; }

   const std::optional<UpgradeInfo>& GetUpgrade() const { return upgrade; }

   VkExtent3D GetGameExtent() const { return game_extent; }

   // Why it is upgraded
   const Chains::Origin& GetOrigin() const { return origin; }

   // By the scaling window, not by custom dimensions
   bool IsScaled() const { return upgrade && upgrade->resized && size_origin.kind != Chains::OriginKind::CustomDimensions; }

   bool IsRefused() const { return refused; }

private:
   void Upgrade(const DeviceDispatch& dispatch);
   void PrepareResolves(const DeviceDispatch& dispatch);
   // The size the rules or the scaling want instead of the game's, if nothing stands against it. Sets `size_origin`.
   std::optional<Math::uint2> GetNewSize(const DeviceDispatch& dispatch, const VkImageCreateInfo& game);

   VkImageCreateInfo info = {};
   VkFormat game_format = VK_FORMAT_UNDEFINED;
   VkExtent3D game_extent = {};
   VkImageUsageFlags game_usage = 0;
   VkImageCreateFlags game_flags = 0;
   bool may_resolve = false;
   std::optional<UpgradeInfo> upgrade;
   Chains::Origin origin;
   Chains::Origin size_origin;
   bool refused = false;
   VkImageStencilUsageCreateInfo stencil_usage = {};
   VkDedicatedAllocationImageCreateInfoNV dedicated = {};
   VkImageFormatListCreateInfo formats = {};
};

// The game asked for the memory of an image ahead of it (vkGetDeviceImageMemoryRequirements), `game` is its own create info
void OnTellRequirements(const DeviceDispatch& dispatch, const VkDeviceImageMemoryRequirements& game, const VkMemoryRequirements& told);
// Whether the image `made` fits into the memory the game was told of. The rules, or what is known of such images, can have changed since.
bool FitsToldRequirements(const DeviceDispatch& dispatch, const VkImageCreateInfo& game, const VkImageCreateInfo& made);
// After it was created from `request`'s info, with `usage`
void AddImage(const DeviceDispatch& dispatch, VkImage image, const ImageRequest& request, VkImageUsageFlags usage);
// The swapchain images the game gets, in the format they're created in: the game's unless Display::Swapchain::Options::upgrade_buffer asks for
// more and the game's views allow it
VkFormat GetSwapchainFormat(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& game);
// The one the game got, whose images are in `format`: its multisampled targets follow it
void SetSwapchain(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& game, VkFormat format);
void AddSwapchainImage(const DeviceDispatch& dispatch, VkImage image, const VkSwapchainCreateInfoKHR& game, VkFormat format, VkImageUsageFlags usage);
void RemoveImage(DeviceState& state, VkImage image);
// UNDEFINED for an image that isn't upgraded
VkFormat GetRealFormat(const DeviceDispatch& dispatch, VkImage image);
// With the image's format
VkImageViewCreateInfo GetViewInfo(const DeviceDispatch& dispatch, const VkImageViewCreateInfo& game);
void AddImageView(const DeviceDispatch& dispatch, VkImageView view, const VkImageViewCreateInfo& game);
void RemoveImageView(const DeviceDispatch& dispatch, VkImageView view);

// Descriptors written to a heap, which describe their views themselves. Points into the game's or into itself.
class DescriptorRequest
{
public:
   DescriptorRequest(const DeviceDispatch& dispatch, std::span<const VkResourceDescriptorInfoEXT> game);
   DescriptorRequest(const DescriptorRequest&) = delete;
   DescriptorRequest& operator=(const DescriptorRequest&) = delete;

   const VkResourceDescriptorInfoEXT* Get() const { return infos; }

private:
   struct View
   {
      VkImageViewCreateInfo view = {};
      VkImageDescriptorInfoEXT image = {};
   };

   const VkResourceDescriptorInfoEXT* infos = nullptr;
   std::vector<VkResourceDescriptorInfoEXT> copies;
   std::deque<View> views;
};

// ---- Shaders ----

// The code with Rules::patch_shader's change, and the storage images of upgraded formats declared without one. Empty to use it as it is.
std::vector<uint32_t> PatchShader(DeviceState& state, std::span<const uint32_t> code);
std::vector<uint32_t> PatchShader(DeviceState& state, Shaders::Spirv::Code& code);
// The same for the code that stages have in place of a module. False when they stay.
bool PatchInlineCode(DeviceState& state, std::span<VkPipelineShaderStageCreateInfo> stages, Utils::Vulkan::Arena& arena);

// Upgrades by shader output: a graphics pipeline with the pixel shader `shader_hash`, for the subpass of a pass (null with dynamic rendering).
// Kept when it's one of Chains' seeds.
void AddSeedPipeline(DeviceState& state, VkPipeline pipeline, uint32_t shader_hash, uint32_t subpass, const std::string* game_pass);
void RemoveSeedPipeline(DeviceState& state, VkPipeline pipeline);

// ---- Render passes ----

void AddRenderPass(const DeviceDispatch& dispatch, VkRenderPass render_pass, const VkRenderPassCreateInfo& info);
void AddRenderPass(const DeviceDispatch& dispatch, VkRenderPass render_pass, const VkRenderPassCreateInfo2& info);
void RemoveRenderPass(const DeviceDispatch& dispatch, VkRenderPass render_pass);
// TargetFormats::game_pass, null for a pass that isn't known
const std::string* FindGamePass(const DeviceState& state, VkRenderPass render_pass);
// `info`, the game's, gets the size of its views and the twin of its pass for their formats. False when the driver refuses that one: the game's
// doesn't fit the images.
bool PrepareFramebuffer(const DeviceDispatch& dispatch, VkFramebufferCreateInfo& info);
void AddFramebuffer(const DeviceDispatch& dispatch, VkFramebuffer framebuffer, const VkFramebufferCreateInfo& game);
void RemoveFramebuffer(const DeviceDispatch& dispatch, VkFramebuffer framebuffer);
// Those seen so far, to make pipelines ahead of their first pass
std::vector<const TargetFormats*> GetKnownFormats(const DeviceState& state);

// ---- Command buffers. One is recorded by one thread at a time. ----

void AddCommandPool(const DeviceDispatch& dispatch, VkCommandPool pool, const VkCommandPoolCreateInfo& info);
void RemoveCommandPool(const DeviceDispatch& dispatch, VkCommandPool pool);
void AddCommandBuffers(const DeviceDispatch& dispatch, const VkCommandBufferAllocateInfo& info, const VkCommandBuffer* command_buffers);
void RemoveCommandBuffers(const DeviceDispatch& dispatch, VkCommandPool pool, std::span<const VkCommandBuffer> command_buffers);

// A copy of a structure of an inheritance's chain, to change it
union InheritedStructure
{
   VkBaseOutStructure base;
   VkCommandBufferInheritanceRenderingInfo rendering;
   VkCommandBufferInheritanceConditionalRenderingInfoEXT conditional;
   VkRenderingAttachmentLocationInfoKHR locations;
   VkRenderingInputAttachmentIndexInfoKHR inputs;
   VkAttachmentSampleCountInfoAMD samples;
   VkMultiviewPerViewAttributesInfoNVX per_view;
   VkCommandBufferInheritanceDescriptorHeapInfoEXT heaps;
   VkCommandBufferInheritanceViewportScissorInfoNV rects;
};

// The chain up to its structure of type `last`, whose copy goes on with the game's, or all of it. False with one Luma doesn't know.
bool CopyInherited(const void* first, std::vector<InheritedStructure>& chain, VkStructureType last = VK_STRUCTURE_TYPE_MAX_ENUM);

// What a secondary command buffer inherits, with the real formats. Points into the game's and into itself.
class BeginRequest
{
public:
   BeginRequest(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo& game);
   BeginRequest(const BeginRequest&) = delete;
   BeginRequest& operator=(const BeginRequest&) = delete;

   const VkCommandBufferBeginInfo& Get() const { return info; }

   // The driver refused the pass it needs: it must not begin
   bool IsRefused() const { return refused; }

private:
   VkCommandBufferBeginInfo info = {};
   VkCommandBufferInheritanceInfo inheritance = {};
   std::vector<InheritedStructure> chain;
   std::vector<VkFormat> colors;
   bool refused = false;
};

// A pass begins: `info` gets the twin pass, the twin framebuffer of an imageless one, and its area in the size of the images
void BeginRenderPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkRenderPassBeginInfo& info);

// The game's dynamic rendering, in the size of its images and without the resolves whose formats don't match any more: they're done after it
class RenderingRequest
{
public:
   RenderingRequest(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderingInfo& game);
   RenderingRequest(const RenderingRequest&) = delete;
   RenderingRequest& operator=(const RenderingRequest&) = delete;

   const VkRenderingInfo& Get() const { return info; }

private:
   void ScaleTargets(const DeviceDispatch& dispatch, DeviceState& state, Recording& recording);

   VkRenderingInfo info = {};
   std::vector<VkRenderingAttachmentInfo> colors;
   VkRenderingAttachmentInfo depth = {};
   VkRenderingAttachmentInfo stencil = {};
};

void EndPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
// Of the game's coordinates in the pass being recorded: not 1 when its images are resized
Math::float2 GetPassScale(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
// The rects of the game's vkCmdClearAttachments in the size of the pass's images. None to use them as they are.
std::optional<std::vector<VkClearRect>> RescaleClears(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkClearRect> rects);
// The driver refused what one of its passes needs, which only the end of the command buffer can tell the game: the pass or the pipeline doesn't
// fit the images, so its draws are left out and it isn't submitted, whatever the game makes of the error
bool IsRefused(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
// The driver refused a pipeline for the formats of the pass being recorded
void Refuse(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
// One was, ever
bool HasRefused(const DeviceDispatch& dispatch);
// After the driver's end of the pass: the resolves it couldn't do
void ResolveAfterPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
// Those of the pass being recorded, null when none of its images is upgraded
const TargetFormats* GetTargetFormats(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
// The game's graphics pipeline was bound, as one made for `formats` (null: as it is)
void OnBindPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipeline pipeline, const TargetFormats* formats);
// The pipeline bound before the pass that was begun, if it's to be bound again for its formats
VkPipeline GetPipelineToRebind(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
// The secondary command buffers without the refused ones and the ones recorded for other formats than the pass's, which can't run in it. Fills `kept` only when
// some are left out.
std::span<const VkCommandBuffer> ExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries,
   std::vector<VkCommandBuffer>& kept);

// ---- Upgrades by shader output and by chain: what the game's calls tell about the images to upgrade ----

// A draw or a dispatch may tell something: nothing is looked at otherwise
bool FollowsCalls(const DeviceDispatch& dispatch);
// Before a draw or a dispatch of the game's, both only when FollowsCalls
void OnCall(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, bool compute);

// What a call taught Luma of the images it writes: a seed's are upgraded or scaled from now on, or those a call makes of such ones
struct Learned
{
   bool seed = false;
   bool propagated = false;
};

// For the trace, after OnCall: of the call, and of the bind or the pass before it. Null when they had nothing to teach. One with descriptors in memory teaches
// at its submit, so it's to be read after that.
std::shared_ptr<const Learned> TakeLearned(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
// Before a submit: the calls whose descriptors the game can write until then
void OnSubmit(const DeviceDispatch& dispatch, std::span<const VkCommandBuffer> command_buffers);

// ---- Copies. False: none of the images is upgraded, or the copy works as it is. True: done, or skipped when it can't be (logged). ----

bool CopyBufferToImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer source, VkImage target, VkImageLayout layout,
   std::span<const VkBufferImageCopy> regions);
bool CopyImageToBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout layout, VkBuffer target,
   std::span<const VkBufferImageCopy> regions);
bool CopyImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target,
   VkImageLayout target_layout, std::span<const VkImageCopy> regions);
bool ResolveImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target,
   VkImageLayout target_layout, std::span<const VkImageResolve> regions);
bool BlitImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target,
   VkImageLayout target_layout, std::span<const VkImageBlit> regions, VkFilter filter);
bool CopyBufferToImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyBufferToImageInfo2& info);
bool CopyImageToBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyImageToBufferInfo2& info);
bool CopyImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyImageInfo2& info);
bool BlitImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkBlitImageInfo2& info);
bool ResolveImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkResolveImageInfo2& info);
} // namespace Vulkan
} // namespace Upgrade
} // namespace Resources
} // namespace Luma
