#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Hooks/Vulkan/VulkanTable.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/Vulkan/VulkanSamplers.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderStages.hpp"

// The game's Vulkan objects: Vulkan has no way to ask an object what it was created with
namespace Luma {
namespace Resources {
namespace HeapTail {
namespace Vulkan {
class Tail;
} // namespace Vulkan
} // namespace HeapTail
} // namespace Resources

namespace Tracking {
namespace Vulkan {
using Hooks::Vulkan::DeviceDispatch;

using Hooks::Vulkan::Table;
using Hooks::Vulkan::ToId;

struct Image
{
   VkImage handle = VK_NULL_HANDLE;
   VkImageType type = VK_IMAGE_TYPE_2D;
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkExtent3D extent = {};
   uint32_t mips = 1;
   uint32_t layers = 1;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   bool readable = false; // Has the transfer source usage, the game's or added by Luma
   VkSwapchainKHR swapchain = VK_NULL_HANDLE; // The one it's an image of
   VkImageUsageFlags usage = 0; // With what Luma added
   VkImageCreateFlags flags = 0;
   VkFormat game_format = VK_FORMAT_UNDEFINED; // What the game asked for, when Luma upgraded it
   Resources::Chains::Origin origin; // And why
   VkExtent3D game_extent = {}; // As `game_format`, when Luma resized it
};

struct ImageView
{
   VkImageView handle = VK_NULL_HANDLE; // Null for one described in place (descriptor heaps)
   std::shared_ptr<const Image> image;
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkImageSubresourceRange range = {}; // Without VK_REMAINING_*
   VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D;
   VkComponentMapping swizzle = {};
};

// The memory the CPU has mapped: a device's, whose handles another one may have too
struct MappedMemory
{
   struct Mapping
   {
      VkDeviceSize offset = 0;
      VkDeviceSize size = 0; // Or VK_WHOLE_SIZE
      std::byte* data = nullptr;
      uint64_t id = 0; // Of this one, never 0: the memory's handle can be another's later
   };

   // Held while copying from it, so it isn't unmapped meanwhile. Never held with another lock.
   std::shared_mutex mutex;
   std::unordered_map<uint64_t, Mapping> mappings;
   uint64_t last_id = 0;
   std::atomic<uint32_t> changes = 1; // Of `mappings`, for Buffer::known_mapped
};

// What the game's commands wrote to a buffer lately. Recorded on several threads.
struct BufferWrites
{
   static constexpr uint64_t RECENT_FRAMES = 8; // A copy each frame, or every few of them. An upload of what stays then is over.

   std::mutex mutex;
   uint64_t frame = 0; // Shaders::GetFrame() + 1 of the last one, 0 for none
   VkDeviceSize begin = 0; // Of all of them, each less than RECENT_FRAMES after the one before it
   VkDeviceSize end = 0;
};

struct Buffer
{
   VkBuffer handle = VK_NULL_HANDLE;
   VkDeviceSize size = 0;
   bool readable = false; // Has the transfer source usage
   std::shared_ptr<MappedMemory> mapped; // Its device's
   // Set once, before the buffer can be used
   VkDeviceMemory memory = VK_NULL_HANDLE;
   VkDeviceSize memory_offset = 0;
   VkDeviceAddress address = 0; // DescriptorMemory's, 0 until the game asks for it
   VkBufferCreateFlags flags = 0;
   VkBufferUsageFlags2KHR usage = 0; // With what Luma added
   std::shared_ptr<Resources::HeapTail::Vulkan::Tail> heap_tail; // Behind `size`, null without
   std::shared_ptr<BufferWrites> writes; // Null for one without vertices
   std::atomic<bool> is_removed = false; // The game destroyed it
   mutable std::atomic<uint32_t> known_mapped = 0; // IsMapped's: MappedMemory::changes * 2 then, and whether it was
};

struct BufferView
{
   VkBufferView handle = VK_NULL_HANDLE;
   std::shared_ptr<const Buffer> buffer;
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkDeviceSize offset = 0;
   VkDeviceSize range = 0;
};

using SamplerSelection = Resources::Samplers::Vulkan::Selection;

struct Sampler
{
   VkSampler handle = VK_NULL_HANDLE; // Null for one described in place
   VkFilter mag = VK_FILTER_NEAREST;
   VkFilter min = VK_FILTER_NEAREST;
   VkSamplerMipmapMode mip = VK_SAMPLER_MIPMAP_MODE_NEAREST;
   std::array<VkSamplerAddressMode, 3> address = {};
   bool anisotropic = false;
   bool compare = false;
   float mip_lod_bias = 0.f;
   std::optional<VkSamplerCreateInfo> info; // Null when it has a chain Luma's copies can't
   std::shared_ptr<const void> owned; // One of Luma's

   // Luma's copies, by the LOD bias offset (Resources::Samplers::Vulkan). Null ones: the game's own is as good.
   mutable std::mutex mutex; // Only the owner's is taken under it
   mutable std::vector<std::pair<float, std::shared_ptr<const Sampler>>> mirrors;
   mutable std::optional<std::shared_ptr<const Sampler>> immutable; // The one in the set layouts
};

struct SetLayout
{
   struct Binding
   {
      VkDescriptorType type = VK_DESCRIPTOR_TYPE_SAMPLER;
      uint32_t count = 0;
      VkShaderStageFlags stages = 0;
      std::vector<std::shared_ptr<const Sampler>> immutable_samplers;
      std::vector<std::shared_ptr<const Sampler>> immutable_mirrors; // Luma's in their place, null for the game's
      VkDeviceSize offset = 0; // In a descriptor buffer
      size_t first_dynamic = 0; // Of the offsets a bind has for the set, if it's dynamic. Those of elements never written count too.

      bool operator==(const Binding&) const = default;
   };

   VkDescriptorSetLayoutCreateFlags flags = 0;
   std::map<uint32_t, Binding> bindings; // Dynamic offsets come in the bindings' order
   size_t count = 0; // Of its descriptors
   size_t dynamic_count = 0; // Of the offsets a bind has for it
   size_t dynamic_storage_count = 0; // Those of storage buffers
   bool has_samplers = false; // That aren't immutable
   // An identical one of Luma's, for the sets that replace the game's (Resources::Samplers::Vulkan). Null when they can't.
   VkDescriptorSetLayout copy = VK_NULL_HANDLE;
   std::vector<VkDescriptorPoolSize> pool_sizes;
   std::shared_ptr<const void> owned;
};

struct Descriptor
{
   std::shared_ptr<const ImageView> image;
   VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
   std::shared_ptr<const Sampler> sampler;
   std::shared_ptr<const Sampler> mirror; // Luma's, there in its place
   std::shared_ptr<const Buffer> buffer;
   VkDeviceSize offset = 0;
   VkDeviceSize range = 0; // VK_WHOLE_SIZE resolved
   std::shared_ptr<const BufferView> buffer_view;
   std::vector<std::byte> contents; // A constant buffer's that is in push data
   VkAccelerationStructureKHR acceleration_structure = VK_NULL_HANDLE;
   bool is_null = false; // The game wrote VK_NULL_HANDLE (nullDescriptor), not something Luma doesn't know
   bool is_gone = false; // The game destroyed its view, buffer or sampler before Luma looked it up: nothing may read it

   const Sampler* GetSampler() const { return mirror ? mirror.get() : sampler.get(); }
};

struct Objects;

struct UpdateTemplate
{
   std::vector<VkDescriptorUpdateTemplateEntry> entries;
   size_t count = 0; // Of its descriptors
   VkPipelineBindPoint bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS; // Of a push descriptor one
};

// The descriptors the game puts in memory itself (descriptor buffers and heaps): bytes only the driver understands, known again by what
// they were made for
class DescriptorMemory
{
public:
   void AddBuffer(const std::shared_ptr<Buffer>& buffer, VkDeviceAddress address);
   void RemoveBuffer(const Buffer& buffer);
   // The buffer the address is in, from there to its end. Empty if there is none.
   Descriptor FindBuffer(VkDeviceAddress address) const;
   // False if the CPU doesn't have it mapped
   bool Read(VkDeviceAddress address, std::span<std::byte> out) const;

   // `objects`: the ones this is of
   void AddDescriptor(const Objects& objects, VkDescriptorType type, std::span<const std::byte> bytes, Descriptor descriptor);
   // The last one made with the bytes that are there now
   std::optional<Descriptor> ReadDescriptor(VkDescriptorType type, VkDeviceAddress address) const;
   // 0 until one of the type is made
   uint32_t GetSize(VkDescriptorType type) const;

private:
   using Table = std::unordered_map<std::string, Descriptor>;

   // Neither is held with another lock, but for the objects' tables under the second
   mutable std::shared_mutex buffers_mutex;
   std::map<VkDeviceAddress, std::shared_ptr<const Buffer>> buffers;
   mutable std::shared_mutex descriptors_mutex;
   Table views; // And samplers and texel buffers
   size_t pruned_size = 0; // Of `views` when those of destroyed objects last went
   // A game can make one for each draw's constants: only the last ones are kept
   Table recent_buffers;
   Table older_buffers;
   std::array<std::atomic<uint32_t>, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT + 1> sizes = {};
};

struct DescriptorSet : std::enable_shared_from_this<DescriptorSet>
{
   using Bindings = std::map<uint32_t, std::vector<Descriptor>>; // As long as the last one written: bindless arrays are huge

   // A descriptor as the game wrote it: finding its objects costs more than the driver's whole write, and most are never read
   struct RawWrite
   {
      uint32_t binding = 0;
      uint32_t element = 0; // Past the binding's end it goes on in the next one
      VkDescriptorType type = VK_DESCRIPTOR_TYPE_SAMPLER;
      VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
      uint64_t handle = 0; // The view, buffer or acceleration structure
      uint64_t sampler = 0;
      VkDeviceSize offset = 0;
      VkDeviceSize range = 0;
      // Of the objects' tables then
      uint64_t version = 0;
      uint64_t sampler_version = 0;
   };

   size_t place = 0; // In its pool's `sets`
   std::shared_ptr<const SetLayout> layout;
   std::mutex mutex; // Before a sampler's and the objects' tables'

   // The functions below need the set locked, or seen by nothing else

   // An object the game destroyed before the first read since its write isn't found
   const Bindings& GetBindings(const Objects& objects);
   // One of them, as GetBindings has it. Mostly the objects of the others aren't looked up for it.
   std::optional<Descriptor> Read(const Objects& objects, uint32_t binding, uint32_t element);
   void SetBindings(Bindings bindings);
   void Write(const Objects& objects, const VkWriteDescriptorSet& write, const SamplerSelection& selection);
   void Write(const Objects& objects, const UpdateTemplate& update_template, const void* data, const SamplerSelection& selection);
   // One of them for a copy, `element` places from the binding's start. None past the last binding.
   std::optional<Descriptor> GetDescriptor(const Objects& objects, uint32_t binding, uint32_t element);
   void SetDescriptor(const Objects& objects, uint32_t binding, uint32_t element, Descriptor descriptor);
   // The descriptors of `other`, which has the same bindings and is locked too
   void CopyFrom(const DescriptorSet& other);
   // Back to how it was made. It keeps its memory.
   void Clear();
   // Empty when the layout is another one
   void SetLayout(std::shared_ptr<const Vulkan::SetLayout> other);
   // Whether all of its samplers are those of `selection`. False when it isn't known.
   bool HasSamplersOf(const SamplerSelection& selection) const;
   // Call it when they were found to be, before the next write
   void KnowSamplers(const SamplerSelection& selection);
   // What was made for its last descriptors
   void ForgetCopies();

   // The same descriptors with other samplers of Luma's
   struct Substitute
   {
      VkDescriptorSet handle = VK_NULL_HANDLE;
      std::shared_ptr<const void> owned;
      std::vector<std::shared_ptr<const Sampler>> mirrors;
   };

   // Until the next write: what it was last bound for (swapped, LOD bias offset), and what is bound in its place, null for itself
   std::optional<std::pair<bool, float>> checked;
   std::shared_ptr<const Substitute> substitute;

   // Until the next write: the copy with the images the game's were replaced with (Resources::Upgrade::Vulkan::Live), for the command buffers of now
   // and for those from before the last switch
   struct Switched
   {
      uint64_t generation = 0; // It was made for, 0 for none
      std::shared_ptr<const void> copy; // Null when the set is right as it is
   };

   std::array<Switched, 2> switched;

private:
   Bindings found; // Without what `raw` has
   std::vector<RawWrite> raw; // The writes since the last read
   bool has_elements = false; // `raw` has one that isn't its binding's first: it may be past the end
   bool has_immutable = false; // `found` has the layout's samplers

   enum class Samplers : uint8_t
   {
      None, // Written
      Selected, // All with `selected`
      Unknown,
   };

   Samplers samplers = Samplers::None;
   SamplerSelection selected; // What the device got in place of the samplers of `raw`
};

// Its sets, which it uses again. The game may not use a pool on two threads at once.
struct DescriptorPool
{
   struct Set
   {
      VkDescriptorSet handle = VK_NULL_HANDLE; // The one it's in the table by, null for none
      std::shared_ptr<DescriptorSet> set;
   };

   std::vector<Set> sets; // In the order they were allocated since the last reset, then the ones before it
   size_t used = 0;
};

struct PipelineLayout
{
   std::vector<std::shared_ptr<const SetLayout>> sets;
};

struct RenderPass
{
   struct Subpass
   {
      VkSubpassDescriptionFlags flags = 0;
      std::vector<VkAttachmentReference> colors;
      std::vector<VkAttachmentReference> inputs;
      std::vector<VkAttachmentReference> resolves;
      std::vector<uint32_t> preserved;
      std::optional<VkAttachmentReference> depth;
   };

   std::vector<VkAttachmentDescription> attachments;
   std::vector<Subpass> subpasses;
   std::vector<VkSubpassDependency> dependencies;
   std::vector<VkInputAttachmentAspectReference> input_aspects; // Of the inputs whose shaders read less than what they have
   bool extended = false; // Has something that isn't kept (multiview, depth resolves...)
   uint64_t compatibility = 0; // Of its attachments' formats and samples: a pipeline can be used in every pass that has the same
   // Compatible ones it's replaced with to split it (VulkanPasses), created when first needed
   mutable std::mutex mutex;
   mutable VkRenderPass splittable = VK_NULL_HANDLE;
   mutable VkRenderPass resumed = VK_NULL_HANDLE;
};

struct Framebuffer
{
   std::vector<std::shared_ptr<const ImageView>> views;
   VkExtent2D size = {};
};

// What the pipeline sets, or the command buffer when it's dynamic
struct FixedState
{
   VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
   uint32_t control_points = 0;
   VkPipelineRasterizationStateCreateInfo rasterization = {};
   VkPipelineDepthStencilStateCreateInfo depth_stencil = {};
};

using BlendTarget = VkPipelineColorBlendAttachmentState;

struct BlendState
{
   std::vector<BlendTarget> targets; // Per color attachment
};

// Where a shader's bindings are for a pipeline with descriptor heaps (VkDescriptorSetAndBindingMappingEXT)
struct HeapMapping
{
   // The members the sources have, 0 where they don't
   struct Part
   {
      uint32_t heap_offset = 0;
      uint32_t push_offset = 0;
      uint32_t address_offset = 0;
      uint32_t index_stride = 0;
      uint32_t array_stride = 0;
   };

   uint32_t set = 0;
   uint32_t first = 0;
   uint32_t count = 0;
   VkSpirvResourceTypeFlagsEXT types = 0;
   VkDescriptorMappingSourceEXT source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT;
   Part resource; // And a sampler's of its own
   Part sampler; // A combined image sampler's
   bool combined_index = false; // Its two indices are in one
   std::shared_ptr<const Sampler> embedded;
};

// The ones a pipeline leaves to the command buffer, in the order the game gave them. They are asked for at each draw.
class DynamicStates
{
public:
   DynamicStates() = default;

   explicit DynamicStates(std::span<const VkDynamicState> added) { Add(added); }

   void Add(std::span<const VkDynamicState> added)
   {
      states.append_range(added);
      for (const VkDynamicState state : added)
      {
         if (const size_t index = GetIndex(state); index < known.size())
            known.set(index);
      }
   }

   bool Has(VkDynamicState state) const
   {
      const size_t index = GetIndex(state);
      return index < known.size() ? known.test(index) : std::ranges::contains(states, state);
   }

   auto begin() const { return states.begin(); }

   auto end() const { return states.end(); }

private:
   static constexpr size_t GROUP = 64;

   // Vulkan 1.0's, then those of the three VK_EXT_extended_dynamic_state. Past the end for another one.
   static size_t GetIndex(VkDynamicState state)
   {
      constexpr uint32_t EXTENSION = 1000; // The values an extension has for itself
      const uint32_t index = uint32_t(state) % EXTENSION;
      if (index >= GROUP)
         return GROUP * 4;
      switch (uint32_t(state) / EXTENSION)
      {
      case VK_DYNAMIC_STATE_VIEWPORT / EXTENSION: return index;
      case VK_DYNAMIC_STATE_CULL_MODE / EXTENSION: return GROUP + index;
      case VK_DYNAMIC_STATE_PATCH_CONTROL_POINTS_EXT / EXTENSION: return GROUP * 2 + index;
      case VK_DYNAMIC_STATE_TESSELLATION_DOMAIN_ORIGIN_EXT / EXTENSION: return GROUP * 3 + index;
      default: return GROUP * 4;
      }
   }

   std::vector<VkDynamicState> states;
   std::bitset<GROUP * 4> known;
};

struct Pipeline
{
   VkPipeline handle = VK_NULL_HANDLE;
   std::array<Shaders::Database::Shader*, Shaders::STAGE_COUNT> shaders = {};
   Shaders::StageSet stages;
   uint64_t hash = 0; // Of its shaders and fixed state: the same across runs
   // What the trace shows of its fixed state. The chains aren't kept.
   DynamicStates dynamic;
   FixedState state;
   BlendState blend;
   std::array<float, 4> blend_factor = {1.f, 1.f, 1.f, 1.f};
   bool has_vertex_input = false; // Its topology is its own or a library's, not the default
   bool alpha_to_coverage = false;
   bool multisample = false;
   bool uses_heaps = false; // Descriptor heaps instead of sets
   bool is_linked = false; // From libraries
   bool has_callback = false; // The game's module has one for a shader of it (on_shader_draw)
   std::array<std::vector<HeapMapping>, Shaders::STAGE_COUNT> mappings;
   // Empty when dynamic
   std::vector<VkViewport> viewports;
   std::vector<VkRect2D> scissors;
   bool has_dynamic_rects = false; // Luma made these dynamic (Resources::Scaling::Vulkan)
};

struct CommandPool
{
   uint32_t queue_family = UINT32_MAX;
   VkCommandPoolCreateFlags flags = 0;
};

struct CommandBuffer;
class Uploads;
struct RayTracingPipeline; // Of the trace
struct DeferredPipelines; // Of the trace too

struct Objects
{
   // Luma records passes of its own on the game's command buffers: what the game bound is kept to bind it again. Set with the device.
   bool restores = false;
   // One of the device's whose dynamic states aren't followed. A pipeline says which ones it has dynamic, shader objects have them all.
   std::string unfollowed_extension;

   Table<Image> images;
   Table<ImageView> image_views;
   Table<Buffer> buffers;
   Table<BufferView> buffer_views;
   Table<Sampler> samplers;
   Table<SetLayout> set_layouts;
   Table<DescriptorSet> sets; // Those of a reset pool stay, empty, until it gives their handles again
   Table<DescriptorPool> descriptor_pools; // The ones with sets
   Table<RenderPass> render_passes;
   Table<Framebuffer> framebuffers;
   Table<Shaders::Database::Shader*> modules;
   mutable std::shared_mutex identified_mutex;
   std::unordered_map<std::string, Shaders::Database::Shader*> identified; // By the identifiers that pipelines have in place of the code
   Table<Pipeline, 1024> pipelines;
   Table<Pipeline> shader_objects; // As pipelines of one stage
   Table<uint32_t> ray_modules; // The hashes of the ones with a ray tracing shader
   Table<RayTracingPipeline> ray_pipelines;
   Table<DeferredPipelines> deferred_pipelines; // The ray tracing ones of the operations that aren't done
   Table<PipelineLayout> pipeline_layouts;
   Table<UpdateTemplate> update_templates;
   Table<CommandPool> command_pools;
   Table<CommandBuffer> command_buffers;
   DescriptorMemory descriptors;
   const std::shared_ptr<MappedMemory> mapped = std::make_shared<MappedMemory>();
   std::shared_ptr<Uploads> uploads; // Set with the device, null without Resources::Bindings::Options::track_uploads
   std::atomic<bool> has_heap_tails = false; // A buffer had one

   // RenderPass::compatibility of the passes with draws the game's module has callbacks for
   mutable std::shared_mutex event_passes_mutex;
   std::unordered_set<uint64_t> event_passes;
};

// Empty for a stage the shader database doesn't have
std::optional<ShaderStage> GetStage(VkShaderStageFlagBits stage);
bool IsLibrary(const VkGraphicsPipelineCreateInfo& info);
// Its own, without those of the libraries it's linked from: the driver ignores the pointer of one that has none
std::span<const VkPipelineShaderStageCreateInfo> GetStages(const VkGraphicsPipelineCreateInfo& info);

// Whether a graphics pipeline's subpass or rendering has any. Vulkan let the game's pointer to the state of the others be garbage until 2023.
struct UsedOutputs
{
   bool depth_stencil = true;
   bool colors = true;
};

// By its formats for dynamic rendering, both when it doesn't say
UsedOutputs GetRenderingOutputs(const VkGraphicsPipelineCreateInfo& info);
// The code a stage has in place of a module, null without
const VkShaderModuleCreateInfo* GetInlineCode(const VkPipelineShaderStageCreateInfo& stage);
// What a stage without code names its shader by (VK_EXT_shader_module_identifier), empty for one with code
std::string_view GetIdentifier(const VkPipelineShaderStageCreateInfo& stage);

// Whether anything may read what is followed. Development builds always do (the trace). For the replaced shaders alone only AMD's devices are
// followed (BindSets).
bool IsNeeded();
void OnCreateDevice(VkDevice device);
// While the device lives
void OnDestroyDevice(VkDevice device);

// ---- What the hooks saw created. The create info is the game's, before Luma's changes. ----

// The create info with the usage a readback needs added, if the device supports it
VkImageCreateInfo GetReadableInfo(const DeviceDispatch& dispatch, const VkImageCreateInfo& info);
VkSwapchainCreateInfoKHR GetReadableInfo(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& info);

// `game_format` and `game_extent`: what the game asked for, when it isn't the image's, and `origin` why it isn't
void AddImage(Objects& objects, VkImage image, const VkImageCreateInfo& info, VkFormat game_format = VK_FORMAT_UNDEFINED,
   const Resources::Chains::Origin& origin = {}, VkExtent3D game_extent = {});
void AddSwapchainImages(Objects& objects, VkSwapchainKHR swapchain, const VkSwapchainCreateInfoKHR& info, std::span<const VkImage> images,
   VkFormat game_format = VK_FORMAT_UNDEFINED);
void RemoveSwapchainImages(Objects& objects, VkSwapchainKHR swapchain);
std::shared_ptr<ImageView> MakeImageView(Objects& objects, const VkImageViewCreateInfo& info);
void AddImageView(Objects& objects, VkImageView view, const VkImageViewCreateInfo& info);
void AddBuffer(Objects& objects, VkBuffer buffer, const VkBufferCreateInfo& info, std::shared_ptr<Resources::HeapTail::Vulkan::Tail> heap_tail = nullptr);
void BindBuffer(Objects& objects, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset);
void RemoveBuffer(Objects& objects, VkBuffer buffer);
// A command writes to it (VK_WHOLE_SIZE: to its end)
void OnWritten(const Buffer& buffer, VkDeviceSize offset, VkDeviceSize size);
// Whether commands wrote to the range in the last frames
bool IsWrittenLately(const Buffer& buffer, VkDeviceSize offset, VkDeviceSize size);
void AddBufferAddress(Objects& objects, VkBuffer buffer, VkDeviceAddress address);
void AddBufferView(Objects& objects, VkBufferView view, const VkBufferViewCreateInfo& info);
std::shared_ptr<Sampler> MakeSampler(const VkSamplerCreateInfo& info);
void AddSampler(Objects& objects, VkSampler sampler, const VkSamplerCreateInfo& info);

// Mapped from `offset` on, `size` bytes or VK_WHOLE_SIZE. Never read while UnmapMemory runs.
void MapMemory(Objects& objects, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, void* data);
void UnmapMemory(Objects& objects, VkDeviceMemory memory);
// Copies from the buffer's mapped memory. Empty if the CPU doesn't have it mapped.
std::vector<std::byte> ReadMapped(const Buffer& buffer, VkDeviceSize offset, VkDeviceSize size);
// The same into the caller's memory. False, with nothing written, if the CPU doesn't have it mapped, or not by `mapping` (0: by any).
bool CopyMapped(const Buffer& buffer, VkDeviceSize offset, std::span<std::byte> out, uint64_t mapping = 0);
// Whether the CPU has its memory mapped. Without a lock while no memory is mapped or unmapped.
bool IsMapped(const Buffer& buffer);
// How its memory is mapped now, 0 when it isn't
uint64_t GetMappingId(const Buffer& buffer);
// The other way, for bytes of Luma's with 256 more around them. False if the CPU doesn't have them mapped.
bool WriteMapped(const DeviceDispatch& dispatch, const Buffer& buffer, VkDeviceSize offset, std::span<const std::byte> bytes);

// `created` is the info with Luma's samplers
void AddSetLayout(const DeviceDispatch& dispatch, VkDescriptorSetLayout layout, const VkDescriptorSetLayoutCreateInfo& info, const VkDescriptorSetLayoutCreateInfo& created);
std::shared_ptr<DescriptorSet> MakeSet(std::shared_ptr<const SetLayout> layout);
// One of Luma's own pools, to be removed by its handle. A pool the game reset may still have the handle in the table.
void AddOwnSet(Objects& objects, VkDescriptorSet handle, std::shared_ptr<DescriptorSet> set);

// Whether only the `owners` the caller knows of have the object
template <typename Object>
bool IsOnlyOf(const std::shared_ptr<Object>& object, long owners)
{
   if (object.use_count() != owners)
      return false;
   std::atomic_thread_fence(std::memory_order_acquire); // After the last use of the one that let it go
   return true;
}

void AddSets(Objects& objects, const VkDescriptorSetAllocateInfo& info, const VkDescriptorSet* sets);
void RemoveSets(Objects& objects, VkDescriptorPool pool, std::span<const VkDescriptorSet> sets);
void ResetDescriptorPool(Objects& objects, VkDescriptorPool pool);
void RemoveDescriptorPool(Objects& objects, VkDescriptorPool pool);
// `selection`: what the samplers were replaced with in the device's call
void UpdateSets(Objects& objects, std::span<const VkWriteDescriptorSet> writes, std::span<const VkCopyDescriptorSet> copies, const SamplerSelection& selection);
void UpdateSet(Objects& objects, VkDescriptorSet set, const UpdateTemplate& update_template, const void* data, const SamplerSelection& selection);
void AddPipelineLayout(Objects& objects, VkPipelineLayout layout, const VkPipelineLayoutCreateInfo& info);
void AddUpdateTemplate(Objects& objects, VkDescriptorUpdateTemplate update_template, const VkDescriptorUpdateTemplateCreateInfo& info);
// Of one descriptor in a template's data
size_t GetTemplateElementSize(VkDescriptorType type);
// Of a template's whole data
size_t GetTemplateSize(const UpdateTemplate& update_template);
// A template's update as writes to no set, which point into `data`
std::vector<VkWriteDescriptorSet> GetWrites(const UpdateTemplate& update_template, const void* data);

// `game_formats`: its attachments' in the game's pass, when it stands in for that one with upgraded images. The pipelines' passes have them.
void AddRenderPass(Objects& objects, VkRenderPass render_pass, const VkRenderPassCreateInfo& info, std::span<const VkFormat> game_formats = {});
void AddRenderPass(Objects& objects, VkRenderPass render_pass, const VkRenderPassCreateInfo2& info, std::span<const VkFormat> game_formats = {});
// With the passes made of it to split it
void RemoveRenderPass(const DeviceDispatch& dispatch, VkRenderPass render_pass);
void AddFramebuffer(Objects& objects, VkFramebuffer framebuffer, const VkFramebufferCreateInfo& info);

// Of the game's shader, 0 for one that isn't known
uint32_t GetShaderHash(const Objects& objects, const VkPipelineShaderStageCreateInfo& stage);
// By ShaderStage, with those of the libraries it's linked from
std::array<uint32_t, Shaders::STAGE_COUNT> GetShaderHashes(const Objects& objects, const VkGraphicsPipelineCreateInfo& info);
// The code of a module that's being made
Shaders::Spirv::Code GetCode(const VkShaderModuleCreateInfo& info);
void AddModule(Objects& objects, VkShaderModule module, Shaders::Spirv::Code& code);
void RemoveModule(Objects& objects, VkShaderModule module);
void AddIdentifier(Objects& objects, std::string_view identifier, Shaders::Spirv::Code& code);
void AddPipeline(Objects& objects, VkPipeline pipeline, const VkGraphicsPipelineCreateInfo& info, bool has_dynamic_rects);
void AddPipeline(Objects& objects, VkPipeline pipeline, const VkComputePipelineCreateInfo& info);
void RemovePipeline(Objects& objects, VkPipeline pipeline);
void AddShaderObject(Objects& objects, VkShaderEXT shader, const VkShaderCreateInfoEXT& info);
void RemoveShaderObject(Objects& objects, VkShaderEXT shader);
// What a draw with the shader objects runs, all its state dynamic: a pipeline of each one's stage. Null without any.
std::shared_ptr<const Pipeline> MakePipeline(std::span<const std::shared_ptr<const Pipeline>> shader_objects);

} // namespace Vulkan
} // namespace Tracking
} // namespace Luma
