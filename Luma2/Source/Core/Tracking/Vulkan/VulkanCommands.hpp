#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Common/ShaderStage.hpp"
#include "Resources/Vulkan/VulkanLumaCBuffers.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"
#include "Tracking/Vulkan/VulkanDescriptorMemory.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"

namespace Luma {
namespace Resources {
namespace Vulkan {
class CommandArena;
} // namespace Vulkan

namespace CBufferReadback {
namespace Vulkan {
class Copy;
} // namespace Vulkan
} // namespace CBufferReadback

namespace Database {
namespace Vulkan {
struct RecordedTag;
} // namespace Vulkan
} // namespace Database
} // namespace Resources

namespace Effects {
namespace MotionVectors {
namespace Vulkan {
struct Recording;
} // namespace Vulkan
} // namespace MotionVectors

namespace SR {
namespace Vulkan {
namespace SRBridge {
struct RecordedDraw;
} // namespace SRBridge
} // namespace Vulkan
} // namespace SR
} // namespace Effects

#if DEVELOPMENT
namespace Trace {
namespace Vulkan {
struct Recording;
} // namespace Vulkan
} // namespace Trace
#endif

// What the game bound on its command buffers: Vulkan has no way to ask one
namespace Tracking {
namespace Vulkan {
namespace Splits {
struct Parts;
} // namespace Splits

struct BoundSet
{
   std::shared_ptr<DescriptorSet> set;
   std::vector<uint32_t> dynamic_offsets;
   bool pushed = false; // By vkCmdPushDescriptorSet: a set of Luma's, never changed while anything else has it
   // In a descriptor buffer instead
   std::shared_ptr<const SetLayout> layout;
   VkDeviceAddress address = 0;
   // To bind it again
   VkDescriptorSet handle = VK_NULL_HANDLE;
   VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
   uint32_t descriptor_buffer = 0;
   VkDeviceSize descriptor_offset = 0;
   bool embedded = false; // A descriptor buffer's embedded samplers
   uint32_t order = 0; // Of its bind: one with an incompatible layout undoes the ones before it
};

// What a call reads its descriptors from
struct BoundDescriptors
{
   std::shared_ptr<const Pipeline> pipeline;
   std::vector<BoundSet> sets;
   // Of a pipeline with descriptor heaps
   BoundHeaps heaps;
   std::vector<std::byte> push_data;
};

struct Attachment
{
   std::shared_ptr<const ImageView> view; // Null for an unused one
   VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

// What the draws write, from a render pass or dynamic rendering
struct Targets
{
   std::vector<Attachment> colors;
   Attachment depth;
   Attachment stencil;
   bool known = false;
};

using Replay = std::function<void(const Hooks::Vulkan::DeviceFunctions& functions, VkCommandBuffer command_buffer)>;

// The game's vkCmdBeginRendering, to begin it again. `info` points to the others.
struct Rendering
{
   VkRenderingInfo info = {};
   std::vector<VkRenderingAttachmentInfo> colors;
   VkRenderingAttachmentInfo depth = {};
   VkRenderingAttachmentInfo stencil = {};
   std::vector<VkRenderingAttachmentFlagsInfoKHR> flags; // What the attachments' pNext point to
   // What was set in it since (dynamic rendering local read): the next vkCmdBeginRendering resets it
   Replay locations;
   Replay input_indices;
};

// A vkCmdPushConstants, to push again
struct ConstantPush
{
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkShaderStageFlags stages = 0;
   uint32_t offset = 0;
   std::vector<std::byte> values;
};

// The last command that set a dynamic state, to run it again
struct DynamicState
{
   VkDynamicState state = VK_DYNAMIC_STATE_VIEWPORT;
   uint64_t part = 0; // The faces or the range it set
   Replay replay;
};

// Bound to a slot. They stay bound through a pass of Luma's, which has none: only their dynamic strides don't.
struct VertexBuffer
{
   VkBuffer buffer = VK_NULL_HANDLE;
   VkDeviceSize offset = 0;
   std::optional<VkDeviceSize> size;
   std::optional<VkDeviceSize> stride; // None until the game sets it: there's nothing to bind again
};

struct IndexBuffer
{
   VkBuffer buffer = VK_NULL_HANDLE;
   VkDeviceSize offset = 0;
   std::optional<VkDeviceSize> size;
   VkIndexType type = VK_INDEX_TYPE_UINT16;
};

// For SplitInputs::unfollowed: nothing that ray tracing pipelines have bound is kept for a split
constexpr std::string_view RAY_TRACING_COMMAND = "a command for a ray tracing pipeline";

// What a pass of Luma's leaves bound, but a split has to bind again (Splits), by slot. Empty on a device without splits.
struct SplitInputs
{
   std::optional<IndexBuffer> index_buffer;
   std::vector<std::optional<VertexBuffer>> vertex_buffers; // Without their strides
   std::vector<std::optional<VertexBuffer>> feedback_buffers; // For transform feedback
   std::string_view unfollowed; // The last command whose state can't be set again
};

// The viewports or scissors Luma set over the game's (Resources::Scaling::Vulkan)
template <typename Rect>
struct ReplacedRects
{
   std::vector<Rect> rects; // The last ones it set
   bool with_count = false; // By the command that sets their count too
   bool bound = false; // Nothing changed them since
   bool over_game = false; // The game's dynamic ones are to be set again for a draw with them
};

struct ImageLayout
{
   VkImage image = VK_NULL_HANDLE;
   VkImageSubresourceRange range = {}; // Without VK_REMAINING_*
   VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

// Luma's textures for a variant, as the pipeline takes them: in a set of the command buffer's, pushed, or in the bound heaps
// (Resources::Database::Vulkan::BindForCall)
struct TextureSet
{
   std::shared_ptr<const Shaders::Variants::Vulkan::Built> variant; // Made for it, these textures and these cbuffers
   uint64_t generation = 0;
   VkBuffer buffer = VK_NULL_HANDLE;
   VkDeviceSize offset = 0;
   bool made = false; // Or it can't be
   VkDescriptorSet handle = VK_NULL_HANDLE;
   std::vector<Resources::LumaCBuffers::Vulkan::TextureBinding> pushed;
   std::array<VkDeviceAddressRangeKHR, 2> heaps = {}; // Resources, samplers
   Resources::LumaCBuffers::Vulkan::HeapIndices indices;
   bool has_game_images = false; // Tagged ones, which the game may move
   bool bound = false; // Still, after what the game bound since
};

// Of the game's buffer for the CPU (Resources::CBufferReadback::Vulkan)
struct BufferCopy
{
   std::shared_ptr<const Buffer> source;
   VkDeviceSize offset = 0;
   std::shared_ptr<Resources::CBufferReadback::Vulkan::Copy> target;
};

struct UploadRecording;

struct BufferWrite
{
   std::shared_ptr<const Buffer> buffer;
   VkDeviceSize offset = 0;
   VkDeviceSize size = 0;
};

// Something a command buffer does once, for others to build on: a library's setup of its images. They may only once it was submitted.
struct FirstUse
{
   enum class State
   {
      Recorded,
      Submitted,
      Dropped // Its command buffer was recorded again or freed without a submit
   };

   std::atomic<State> state = State::Recorded;

   void Drop()
   {
      State expected = State::Recorded;
      state.compare_exchange_strong(expected, State::Dropped);
   }
};

// What the game recorded on a command buffer. One thread records at a time, and it's submitted only once ended.
struct CommandBuffer
{
   VkCommandBuffer handle = VK_NULL_HANDLE;
   uint64_t pool = 0;
   VkCommandPoolCreateFlags pool_flags = 0;
   uint32_t queue_family = UINT32_MAX; // Of its pool, UINT32_MAX for one made before Luma's hooks
   bool secondary = false;

   // Reset by vkBeginCommandBuffer from here on
   struct State
   {
      std::array<std::shared_ptr<const Pipeline>, 2> pipelines; // Graphics, compute
      std::array<std::shared_ptr<const Pipeline>, Shaders::STAGE_COUNT> shader_objects; // `pipelines` are made of these while they're bound
      std::shared_ptr<const RayTracingPipeline> ray_pipeline;
      std::array<std::shared_ptr<const Shaders::Variants::Vulkan::Built>, 2> variants; // Bound in their place, null for the game's
      std::array<bool, 2> uses_original = {}; // The game's by Variants::UseOriginal, until it binds another
      std::array<Resources::LumaCBuffers::Vulkan::Set, 2> luma_sets; // Bound for them, empty when they don't read Luma's cbuffers
      std::array<TextureSet, 2> texture_sets;
      std::array<bool, 2> clobbered = {}; // Luma's passes bound their own: it's restored before the game's next command
      std::array<std::vector<BoundSet>, 2> sets;
      std::array<VkPipelineLayout, 2> sets_layout = {}; // Luma's, through which BindSets bound them again. Null for their own.
      std::vector<BoundSet> ray_offsets; // Of descriptor buffers for ray tracing, which binding the buffers again undoes
      bool inline_layouts = false; // The game bound or pushed something with a layout it only described (dynamicPipelineLayout)
      uint32_t set_order = 0;
      std::vector<VkDescriptorBufferBindingInfoEXT> descriptor_buffers; // Without their chains
      bool extended_descriptor_buffers = false; // They had some
      BoundHeaps heaps;
      std::optional<VkBindHeapInfoEXT> resource_heap;
      std::optional<VkBindHeapInfoEXT> sampler_heap;
      bool inherits_heaps = false;
      std::vector<std::byte> push_constants; // Or push data
      bool has_push_data = false; // It's that (VK_EXT_descriptor_heap)
      std::vector<ConstantPush> pushes; // What the constants came from (Objects::restores)
      // Used where the pipeline leaves it dynamic
      FixedState fixed;
      std::vector<VkViewport> viewports;
      std::vector<VkRect2D> scissors;
      ReplacedRects<VkViewport> replaced_viewports;
      ReplacedRects<VkRect2D> replaced_scissors;
      bool inherits_rects = false; // From the primary command buffer: it may not set any
      bool scaling_overlap = false; // Another thread had the scaling window at the last call
      std::array<float, 4> blend_constants = {};
      BlendState blend;
      std::vector<DynamicState> dynamic; // In the order they were set (Objects::restores)
      uint32_t dynamic_version = 0; // Changes with `dynamic`, but for what a draw of the same triangles doesn't need: viewports, blending, the stencil's
      std::vector<VertexBuffer> vertex_buffers; // By slot, up to the last one with a dynamic stride (Objects::restores)
      // The last ones of vkCmdSetVertexInputEXT, for the pipelines with VK_DYNAMIC_STATE_VERTEX_INPUT_EXT
      std::vector<VkVertexInputBindingDescription2EXT> vertex_bindings;
      std::vector<VkVertexInputAttributeDescription2EXT> vertex_attributes;
      std::vector<ImageLayout> layouts; // The last one of a subresource is its layout (Objects::restores)

      bool in_pass = false; // A render pass or dynamic rendering
      Targets targets;
      std::shared_ptr<const RenderPass> render_pass;
      std::vector<std::shared_ptr<const ImageView>> attachments; // The render pass's
      std::vector<VkImageView> imageless; // The attachments' handles, when the framebuffer was made without them
      uint32_t pass_order = 0; // Of its targets: they are others after it changed
      std::optional<VkRect2D> render_area; // None when a secondary command buffer inherits the pass
      uint32_t subpass = 0;
      VkSubpassContents contents = VK_SUBPASS_CONTENTS_INLINE; // The subpass's
      bool inherited_pass = false; // Of a secondary command buffer: only the primary one can end it
      VkRenderPassBeginInfo begin = {}; // Without its pointers
      bool begin_extended = false; // Its chain had something that isn't kept
      std::unique_ptr<Rendering> rendering; // While it can be split
      bool splittable = false; // Begun so that it can be ended after a draw and resumed (VulkanPasses)
      bool suspended = false; // Ended by Luma: it's resumed before the game's next command
      std::string unsplittable; // Why not, when it was looked at
      uint32_t queries = 0; // Begun in the pass, conditional rendering and transform feedback too: it can't be split then
      uint32_t outer_queries = 0; // Begun outside of one: Luma's draws would count in them
      bool conditional = false; // Conditional rendering, which applies to Luma's passes too
      bool suspending = false; // The last dynamic rendering goes on in a later one: nothing can be recorded between the two
      std::vector<BufferCopy> deferred_copies; // For after the pass
      std::vector<VkBuffer> released_buffers; // To another queue family
      std::vector<BufferWrite> buffer_writes; // By the game's commands, its secondary ones' included (OnWriteBuffer)
      std::shared_ptr<UploadRecording> uploads; // Null until it writes to a buffer (Uploads)
      bool wrote_buffers = false; // It was submitted or executed with some
      bool keeps_attachments = false; // The pass is begun as one that can be split: Luma reads its attachments after it
      std::shared_ptr<Effects::MotionVectors::Vulkan::Recording> motion_vectors; // Null when the game's module has none. Kept for the next recording.
      VkCommandBufferUsageFlags usage = 0;
      SplitInputs split_inputs;
   };

   State state;
   // What Luma recorded on it uses these: released once the game records it again or frees it, which it may only do when the GPU is done
   std::vector<std::shared_ptr<const void>> kept;
   const void* kept_cbuffers = nullptr; // The last of LumaCBuffers' in `kept`
   // Of `kept`, what can be one of Luma's images, and that of its secondary ones. Only compared, and only with DeviceDispatch::follows_fg_inputs.
   std::vector<const void*> used;
   std::vector<std::shared_ptr<Resources::CBufferReadback::Vulkan::Copy>> readbacks; // It makes, its secondary ones included. Released with `kept`.
   std::vector<std::shared_ptr<Resources::Database::Vulkan::RecordedTag>> tags; // The same, of the database's entries
   std::shared_ptr<Resources::Vulkan::CommandArena> arena;
   std::shared_ptr<Splits::Parts> parts; // Of a split one
   std::vector<std::shared_ptr<FirstUse>> first_uses; // Its secondary ones' included
   std::vector<std::shared_ptr<const Effects::SR::Vulkan::SRBridge::RecordedDraw>> upscaled; // By the 64 bit helper, between its parts
#if DEVELOPMENT
   std::shared_ptr<Trace::Vulkan::Recording> recording;
#endif

   void Use(const void* object)
   {
      if (!std::ranges::contains(used, object))
         used.push_back(object);
   }

   void ReleaseKept()
   {
      state.uploads.reset();
      arena.reset();
      parts.reset();
      upscaled.clear();
      for (const std::shared_ptr<FirstUse>& first_use : first_uses)
         first_use->Drop();
      first_uses.clear();
      kept.clear();
      used.clear();
      readbacks.clear();
      tags.clear();
      kept_cbuffers = nullptr;
   }
};

struct Call
{
   const char* name = ""; // Of one that isn't known by what it draws
   bool compute = false;
   bool indexed = false;
   bool indirect = false;
   uint32_t count = 0;
   uint32_t instances = 0;
   uint32_t first = 0;
   int32_t base_vertex = 0;
   uint32_t first_instance = 0;
   std::array<uint32_t, 3> groups = {}; // Of a dispatch or a mesh draw
   std::array<uint32_t, 3> base_groups = {}; // Of a dispatch: the first ones
   // Of an indirect one, without a buffer when it's given in another way
   VkBuffer buffer = VK_NULL_HANDLE;
   VkDeviceSize offset = 0;
   VkBuffer count_buffer = VK_NULL_HANDLE;
   VkDeviceSize count_offset = 0;
   uint32_t draws = 0; // At most, with a count buffer. Of a multi draw too.
   uint32_t stride = 0;
   // Of a multi draw, the app's and only there during the call: VkMultiDrawInfoEXT, or the indexed one with the vertex offset for all of them if there is one
   const void* multi_draws = nullptr;
   const int32_t* vertex_offset = nullptr;
};

// ---- Command buffers, on the thread recording them ----

void AddCommandPool(Objects& objects, VkCommandPool pool, const VkCommandPoolCreateInfo& info);
void AddCommandBuffers(Objects& objects, const VkCommandBufferAllocateInfo& info, const VkCommandBuffer* command_buffers);
void RemoveCommandBuffers(Objects& objects, std::span<const VkCommandBuffer> command_buffers);
// All of them, with the device
void RemoveCommandBuffers(Objects& objects);
void RemovePoolCommandBuffers(Objects& objects, VkCommandPool pool);
// Null for one allocated before Luma's hooks. Valid while the game records it.
CommandBuffer* FindCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);

struct FoundCommandBuffer
{
   const DeviceDispatch* dispatch = nullptr; // Null for a device Luma doesn't know
   CommandBuffer* command_buffer = nullptr; // As FindCommandBuffer has it
};

// Both by the handle alone, for every redirected command. With Table::Get in place of the last one's cache, the render thread was 2% slower on AMD.
FoundCommandBuffer FindCommandBuffer(VkCommandBuffer command_buffer);

void OnBegin(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo& info);
// A copy, an update or a fill of a buffer: its vertices may be others in each frame, and calls may read its constants (Uploads).
// `source`: the buffer it copies from, if any
void OnWriteBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, VkBuffer source = VK_NULL_HANDLE,
   VkDeviceSize source_offset = 0);
// By an image's rows, in a layout that isn't worth following
void OnWriteWholeBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer);
// The storage buffers bound to a dispatch, which it can write to
void OnDispatchWrites(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);

template <typename Region>
void OnCopyToBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer source, VkBuffer buffer, std::span<const Region> regions)
{
   for (const Region& region : regions)
      OnWriteBuffer(dispatch, command_buffer, buffer, region.dstOffset, region.size, source, region.srcOffset);
}

// Of the command buffer from here on. Never submitted for one that isn't followed.
std::shared_ptr<FirstUse> AddFirstUse(VkCommandBuffer command_buffer);
// Those of command buffers the game submits. Before the submit: the game may record them again right after it.
void GetFirstUses(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::vector<std::shared_ptr<FirstUse>>& first_uses);
// Those of command buffers the game submits, maybe recorded many frames ago
void OnSubmitWrites(const DeviceDispatch& dispatch, std::span<const VkCommandBuffer> command_buffers);
void OnBindPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline,
   std::shared_ptr<const Shaders::Variants::Vulkan::Built> variant, const Resources::LumaCBuffers::Vulkan::Set& luma_set);
void OnBindShaders(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkShaderStageFlagBits> stages, const VkShaderEXT* shaders);
// What is bound in the place of the game's pipeline or shader objects, null for them
void SetVariant(CommandBuffer& command_buffer, VkPipelineBindPoint bind_point, std::shared_ptr<const Shaders::Variants::Vulkan::Built> variant,
   const Resources::LumaCBuffers::Vulkan::Set& luma_set);
// Whether what is bound for the stages is for ray tracing pipelines too
bool HasRayStages(const DeviceDispatch& dispatch, VkShaderStageFlags stages);
// `bound_sets`: what is bound in the place of `sets`
void OnBindSets(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first,
   std::span<const VkDescriptorSet> sets, std::span<const VkDescriptorSet> bound_sets, std::span<const uint32_t> dynamic_offsets);
void OnBindDescriptorBuffers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkDescriptorBufferBindingInfoEXT> buffers);
void OnSetDescriptorBufferOffsets(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout,
   uint32_t first, std::span<const uint32_t> buffers, const VkDeviceSize* offsets);
void OnBindEmbeddedSamplers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set);
void OnPushDescriptors(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set,
   std::span<const VkWriteDescriptorSet> writes, const SamplerSelection& selection);
void OnPushDescriptors(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set,
   const UpdateTemplate& update_template, const void* data, const SamplerSelection& selection);
void OnPushConstants(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset,
   std::span<const std::byte> values);
void OnPushData(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t offset, std::span<const std::byte> values);
void OnBindHeap(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, bool samplers, const VkBindHeapInfoEXT& info);
void OnBeginRenderPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderPassBeginInfo& info, VkSubpassContents contents);
void OnNextSubpass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkSubpassContents contents);
// Before one that resumes a rendering, which another command buffer may have suspended
void OnResumeRendering(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
void OnBeginRendering(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderingInfo& info);
// A render pass's or dynamic rendering's
void OnEndPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
void OnExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries);
void OnBarriers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkImageMemoryBarrier> barriers);
void OnBarriers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDependencyInfo& info);

// Replaces what the same command set before
void SetDynamicState(CommandBuffer::State& state, VkDynamicState dynamic, uint64_t part, Replay replay);
// `sizes` and `strides` can be null
void SetVertexBuffers(CommandBuffer::State& state, uint32_t first, std::span<const VkBuffer> buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes,
   const VkDeviceSize* strides);

// ---- What was recorded ----

BoundDescriptors GetBound(const CommandBuffer::State& state, bool compute);
// The game may write them after it recorded the call, until it's submitted (DXVK does)
bool AreInMemory(const BoundDescriptors& bound);
// Runs `call` between the end of a pass and OnEndPass, as if the pass were no longer known: it may record Luma's own ones
void RunAfterPass(CommandBuffer& command_buffer, const std::function<void()>& call);
// Where the image is now, as far as this command buffer tells: from its render pass, its descriptors, or its barriers. An attachment's is the
// one it has once Luma leaves the pass.
std::optional<VkImageLayout> FindLayout(const Objects& objects, const CommandBuffer::State& state, VkImage image, const VkImageSubresourceRange& range);

bool IsStorage(VkDescriptorType type);
bool IsUniform(VkDescriptorType type);
bool IsDynamic(VkDescriptorType type);
bool HasSampler(VkDescriptorType type);

// Of what `stage` may read
struct Visited
{
   uint32_t space = 0;
   uint32_t slot = 0;
   uint32_t element = 0; // Of an array
   VkDescriptorType type = VK_DESCRIPTOR_TYPE_SAMPLER;
   const Descriptor& descriptor;
};

// Visited of an array of descriptors
inline constexpr uint32_t MAX_ARRAY_ELEMENTS = 16;

// Calls `visit(slot, element, type, descriptor)` for the set's descriptors, dynamic offsets applied, a few of an array
void VisitSet(const Objects& objects, const BoundSet& bound,
   const std::function<void(uint32_t slot, uint32_t element, VkDescriptorType type, const Descriptor& descriptor)>& visit);
// What VisitSet has for one descriptor of a set bound with the offsets, mostly without a lookup of the others' objects
std::optional<Descriptor> FindDescriptor(const Objects& objects, DescriptorSet& set, std::span<const uint32_t> dynamic_offsets, uint32_t slot, uint32_t element);
// For the descriptors in `space` alone if there is one
void VisitDescriptors(const Objects& objects, const BoundDescriptors& bound, ShaderStage stage, std::optional<uint32_t> space,
   const std::function<void(const Visited& visited)>& visit);
// Of what is bound now, without the copy GetBound makes. None without a pipeline.
void VisitDescriptors(const Objects& objects, const CommandBuffer::State& state, ShaderStage stage, std::optional<uint32_t> space,
   const std::function<void(const Visited& visited)>& visit);
// One of them, of the set or space `set`
std::optional<Descriptor> FindDescriptor(const Objects& objects, const CommandBuffer::State& state, ShaderStage stage, uint32_t set, uint32_t slot, uint32_t element);

// Pushes a set's descriptors again, with any layout that has it
void PushAgain(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout,
   uint32_t index, DescriptorSet& set);

// Ahead of a call: the game's sets as the pipeline needs them, through the layout of `variant` that has Luma's set too, or for one without through their
// own again. A compatible layout keeps what is bound, but AMD's driver loses a set that was bound through a shorter one than the pipeline's, and the
// GPU reads at address 0. Nothing on other drivers.
void BindSets(const DeviceDispatch& dispatch, CommandBuffer& command_buffer, VkPipelineBindPoint bind_point, const Shaders::Variants::Vulkan::Built* variant);
// The layout to bind another set through in place of `set`
VkPipelineLayout GetSetLayout(const CommandBuffer::State& state, VkPipelineBindPoint bind_point, const BoundSet& set);

// ---- After commands of Luma's own ----

// Binds and sets again what the game had for the bind point, its replaced pipeline included. Luma's own set waits for the next call
// (Variants::BindLuma): it would unbind sets that the game bound for its next pipeline.
void Restore(const DeviceDispatch& dispatch, CommandBuffer& command_buffer, VkPipelineBindPoint bind_point);
// Where Luma's passes bound their own (State::clobbered). Returns whether there was any.
bool RestoreClobbered(const DeviceDispatch& dispatch, CommandBuffer& command_buffer);
// Why the state couldn't be restored after a pass of Luma's on the bind point, empty if it can
std::string GetRestoreError(const Objects& objects, const CommandBuffer& command_buffer, VkPipelineBindPoint bind_point);
} // namespace Vulkan
} // namespace Tracking
} // namespace Luma
