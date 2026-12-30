#include "Tracking/Vulkan/VulkanCommands.hpp"

#include <atomic>
#include <format>
#include <ranges>
#include <utility>

#include "Resources/ResourceBindings.hpp"
#include "Resources/Vulkan/VulkanCommandArena.hpp"
#include "Shaders/Vulkan/VulkanShaderObjects.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#include "Tracking/Vulkan/VulkanUploads.hpp"
#include "Utils/Recycle.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma {
namespace Tracking {
namespace Vulkan {
namespace {
using Utils::Recycle;
using Utils::Vulkan::FindInChain;

// Changes when a command buffer is freed: the threads' cached one is found again
std::atomic<uint64_t> command_buffer_generation = 1;

// The dynamic states whose commands are recorded, all of them (LUMA_STATE_DETOUR). VERTEX_INPUT_BINDING_STRIDE isn't one: an extension sets it too
// (State::vertex_buffers).
bool IsRecorded(VkDynamicState state)
{
   switch (state)
   {
   case VK_DYNAMIC_STATE_VIEWPORT:
   case VK_DYNAMIC_STATE_SCISSOR:
   case VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT:
   case VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT:
   case VK_DYNAMIC_STATE_BLEND_CONSTANTS:
   case VK_DYNAMIC_STATE_STENCIL_REFERENCE:
   case VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK:
   case VK_DYNAMIC_STATE_STENCIL_WRITE_MASK:
   case VK_DYNAMIC_STATE_STENCIL_OP:
   case VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE:
   case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE:
   case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE:
   case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP:
   case VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE:
   case VK_DYNAMIC_STATE_DEPTH_BIAS:
   case VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE:
   case VK_DYNAMIC_STATE_DEPTH_BOUNDS:
   case VK_DYNAMIC_STATE_CULL_MODE:
   case VK_DYNAMIC_STATE_FRONT_FACE:
   case VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY:
   case VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE:
   case VK_DYNAMIC_STATE_PATCH_CONTROL_POINTS_EXT:
   case VK_DYNAMIC_STATE_TESSELLATION_DOMAIN_ORIGIN_EXT:
   case VK_DYNAMIC_STATE_LINE_WIDTH:
   case VK_DYNAMIC_STATE_LINE_RASTERIZATION_MODE_EXT:
   case VK_DYNAMIC_STATE_LINE_STIPPLE_ENABLE_EXT:
   case VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE:
   case VK_DYNAMIC_STATE_POLYGON_MODE_EXT:
   case VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT:
   case VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT:
   case VK_DYNAMIC_STATE_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE_EXT:
   case VK_DYNAMIC_STATE_PROVOKING_VERTEX_MODE_EXT:
   case VK_DYNAMIC_STATE_RASTERIZATION_STREAM_EXT:
   case VK_DYNAMIC_STATE_RASTERIZATION_SAMPLES_EXT:
   case VK_DYNAMIC_STATE_SAMPLE_MASK_EXT:
   case VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_ENABLE_EXT:
   case VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT:
   case VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT:
   case VK_DYNAMIC_STATE_ALPHA_TO_ONE_ENABLE_EXT:
   case VK_DYNAMIC_STATE_LOGIC_OP_ENABLE_EXT:
   case VK_DYNAMIC_STATE_LOGIC_OP_EXT:
   case VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT:
   case VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT:
   case VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT:
   case VK_DYNAMIC_STATE_VERTEX_INPUT_EXT: return true;
   default: return false;
   }
}

// The current subpass's targets
void SetSubpassTargets(CommandBuffer::State& state)
{
   state.targets = {.colors = Recycle(state.targets.colors)};
   state.pass_order++;
   if (!state.render_pass || state.attachments.empty() || state.subpass >= state.render_pass->subpasses.size())
      return;
   const RenderPass::Subpass& subpass = state.render_pass->subpasses[state.subpass];
   const auto get = [&](const VkAttachmentReference& reference) {
      return reference.attachment < state.attachments.size() ? Attachment{state.attachments[reference.attachment], reference.layout} : Attachment();
   };
   for (const VkAttachmentReference& color : subpass.colors)
      state.targets.colors.push_back(get(color));
   if (subpass.depth)
   {
      const Attachment attachment = get(*subpass.depth);
      const VkImageAspectFlags aspects = attachment.view ? Utils::Format::Vulkan::GetAspects(attachment.view->format) : 0;
      if (aspects & VK_IMAGE_ASPECT_DEPTH_BIT)
         state.targets.depth = attachment;
      if (aspects & VK_IMAGE_ASPECT_STENCIL_BIT)
         state.targets.stencil = attachment;
   }
   state.targets.known = true;
}

// The attachments of the pass that ends are in its final layouts
void AddFinalLayouts(CommandBuffer::State& state)
{
   const auto add = [&](const std::shared_ptr<const ImageView>& view, VkImageLayout layout) {
      if (view && view->image && layout != VK_IMAGE_LAYOUT_UNDEFINED)
         state.layouts.push_back({view->image->handle, view->range, layout});
   };
   if (state.render_pass)
   {
      for (size_t i = 0; i < std::min(state.attachments.size(), state.render_pass->attachments.size()); i++)
         add(state.attachments[i], state.render_pass->attachments[i].finalLayout);
      return;
   }
   for (const Attachment& color : state.targets.colors)
      add(color.view, color.layout);
   add(state.targets.depth.view, state.targets.depth.layout);
   if (state.targets.stencil.view != state.targets.depth.view)
      add(state.targets.stencil.view, state.targets.stencil.layout);
}

bool Overlaps(const VkImageSubresourceRange& a, const VkImageSubresourceRange& b)
{
   return (a.aspectMask & b.aspectMask) && a.baseMipLevel < b.baseMipLevel + b.levelCount && b.baseMipLevel < a.baseMipLevel + a.levelCount &&
      a.baseArrayLayer < b.baseArrayLayer + b.layerCount && b.baseArrayLayer < a.baseArrayLayer + a.layerCount;
}

// Of a VkImageMemoryBarrier or a VkImageMemoryBarrier2
void AddBarrier(CommandBuffer::State& state, const auto& barrier)
{
   // Equal layouts don't change it, UNDEFINED ones don't even tell it
   if (barrier.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED && barrier.newLayout == VK_IMAGE_LAYOUT_UNDEFINED)
      return;
   VkImageSubresourceRange range = barrier.subresourceRange;
   // The ones to the end of the image go past it: only overlaps are looked for
   constexpr uint32_t REST = 1u << 16;
   range.levelCount = std::min(range.levelCount, REST);
   range.layerCount = std::min(range.layerCount, REST);
   state.layouts.push_back({barrier.image, range, barrier.newLayout});
}

// The strides only a command that names the buffers can set, slots next to each other together
void BindStrides(const Hooks::Vulkan::DeviceFunctions& functions, VkCommandBuffer command_buffer, std::span<const VertexBuffer> slots)
{
   std::vector<VkBuffer> buffers;
   std::vector<VkDeviceSize> offsets, sizes, strides;
   for (size_t i = 0; i < slots.size(); i++)
   {
      const VertexBuffer& slot = slots[i];
      if (!slot.stride)
         continue;
      buffers.push_back(slot.buffer);
      offsets.push_back(slot.offset);
      strides.push_back(*slot.stride);
      if (slot.size)
         sizes.push_back(*slot.size);
      if (i + 1 < slots.size() && slots[i + 1].stride && slots[i + 1].size.has_value() == slot.size.has_value())
         continue;
      functions.CmdBindVertexBuffers2(command_buffer, uint32_t(i + 1 - buffers.size()), uint32_t(buffers.size()), buffers.data(), offsets.data(), sizes.empty() ? nullptr : sizes.data(),
         strides.data());
      for (auto* values : {&offsets, &sizes, &strides})
         values->clear();
      buffers.clear();
   }
}

// The hooks bind Luma's cbuffers alone again after sets of the game's, for both bind points
void ForgetTextureSets(CommandBuffer::State& state)
{
   for (TextureSet& set : state.texture_sets)
      set.bound = false;
}

// Sets, descriptor buffers and push constants make heaps and push data invalid
void ForgetHeaps(CommandBuffer::State& state)
{
   state.heaps = {};
   state.resource_heap.reset();
   state.sampler_heap.reset();
   if (std::exchange(state.has_push_data, false))
   {
      state.push_constants.clear();
      ForgetTextureSets(state);
   }
}

// The other way
void ForgetSets(CommandBuffer::State& state)
{
   state.sets = {};
   state.ray_offsets.clear();
   state.descriptor_buffers.clear();
   state.extended_descriptor_buffers = false;
   if (!state.has_push_data)
      state.push_constants.clear();
   state.pushes.clear();
   state.inline_layouts = false;
}

void WritePushed(CommandBuffer::State& state, uint32_t offset, std::span<const std::byte> values)
{
   std::vector<std::byte>& pushed = state.push_constants;
   if (pushed.size() < offset + values.size())
      pushed.resize(offset + values.size());
   std::ranges::copy(values, pushed.begin() + offset);
}

// The `count` ones from `first` on, for a command that binds them
std::span<BoundSet> GetSets(CommandBuffer::State& state, VkPipelineBindPoint bind_point, uint32_t first, size_t count)
{
   std::vector<BoundSet>& bound = bind_point == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR ? state.ray_offsets : state.sets[bind_point];
   if (bound.size() < first + count)
      bound.resize(first + count);
   return std::span(bound).subspan(first, count);
}

// For descriptors bound or pushed with `layout`. Null for a bind point that isn't followed.
CommandBuffer* FollowDescriptors(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout)
{
   const bool rays = bind_point == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR;
   CommandBuffer* found = rays || bind_point <= VK_PIPELINE_BIND_POINT_COMPUTE ? FindCommandBuffer(dispatch, command_buffer) : nullptr;
   if (!found)
      return nullptr;
   ForgetHeaps(found->state);
   found->state.inline_layouts |= layout == VK_NULL_HANDLE;
   if (!rays)
      ForgetTextureSets(found->state);
   return found;
}

// The writes that push a set's contents again. They point into the others, which never grow past what they reserved.
struct PushedWrites
{
   std::vector<VkWriteDescriptorSet> writes;
   std::vector<VkDescriptorImageInfo> images;
   std::vector<VkDescriptorBufferInfo> buffers;
   std::vector<VkBufferView> texels;
   std::vector<VkAccelerationStructureKHR> structures;
   std::vector<VkWriteDescriptorSetAccelerationStructureKHR> structure_writes;
};

PushedWrites GetPushedWrites(const Objects& objects, DescriptorSet& set)
{
   PushedWrites pushed;
   std::scoped_lock lock(set.mutex);
   const DescriptorSet::Bindings& bindings = set.GetBindings(objects);
   size_t count = 0;
   for (const auto& [slot, descriptors] : bindings)
      count += descriptors.size();
   pushed.writes.reserve(count);
   pushed.images.reserve(count);
   pushed.buffers.reserve(count);
   pushed.texels.reserve(count);
   pushed.structures.reserve(count);
   pushed.structure_writes.reserve(count);
   for (const auto& [slot, descriptors] : bindings)
   {
      const auto binding = set.layout->bindings.find(slot);
      if (binding == set.layout->bindings.end())
         continue;
      for (uint32_t element = 0; element < descriptors.size(); element++)
      {
         const Descriptor& descriptor = descriptors[element];
         if (descriptor.is_gone)
            continue;
         VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = slot,
            .dstArrayElement = element,
            .descriptorCount = 1,
            .descriptorType = binding->second.type};
         switch (write.descriptorType)
         {
         case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
         case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            if (!descriptor.buffer && !descriptor.is_null)
               continue;
            write.pBufferInfo = &pushed.buffers.emplace_back(descriptor.buffer ? VkDescriptorBufferInfo{descriptor.buffer->handle, descriptor.offset, descriptor.range}
                                                                               : VkDescriptorBufferInfo{VK_NULL_HANDLE, 0, VK_WHOLE_SIZE});
            break;
         case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
         case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            if (!descriptor.buffer_view && !descriptor.is_null)
               continue;
            write.pTexelBufferView = &pushed.texels.emplace_back(descriptor.buffer_view ? descriptor.buffer_view->handle : VkBufferView(VK_NULL_HANDLE));
            break;
         case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
            if (descriptor.acceleration_structure == VK_NULL_HANDLE && !descriptor.is_null)
               continue;
            write.pNext = &pushed.structure_writes.emplace_back(VkWriteDescriptorSetAccelerationStructureKHR{
               .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
               .accelerationStructureCount = 1,
               .pAccelerationStructures = &pushed.structures.emplace_back(descriptor.acceleration_structure)});
            break;
         default:
            if (!descriptor.image && !descriptor.is_null && (!descriptor.sampler || !binding->second.immutable_samplers.empty()))
               continue;
            write.pImageInfo = &pushed.images.emplace_back(descriptor.sampler ? descriptor.GetSampler()->handle : VkSampler(VK_NULL_HANDLE),
               descriptor.image ? descriptor.image->handle : VkImageView(VK_NULL_HANDLE), descriptor.layout);
         }
         pushed.writes.push_back(write);
      }
   }
   return pushed;
}

// Calls `visit` for the descriptors of a call with these that `stage` may read
void Visit(const Objects& objects, const Pipeline& pipeline, std::span<const BoundSet> sets, const BoundHeaps& heaps, std::span<const std::byte> push_data,
   ShaderStage stage, std::optional<uint32_t> space, const std::function<void(const Visited& visited)>& visit)
{
   if (pipeline.uses_heaps)
   {
      const Shaders::Database::Shader* shader = pipeline.shaders[size_t(stage)];
      if (!shader)
         return;
      VisitHeaps(objects, *shader, pipeline.mappings[size_t(stage)], heaps, push_data,
         [&](uint32_t visited, uint32_t slot, VkDescriptorType type, const Descriptor& descriptor) {
            if (!space || visited == *space)
               visit(Visited{visited, slot, 0, type, descriptor});
         });
      return;
   }
   for (uint32_t i = 0; i < sets.size(); i++)
   {
      if (space && i != *space)
         continue;
      VisitSet(objects, sets[i],
         [&](uint32_t slot, uint32_t element, VkDescriptorType type, const Descriptor& descriptor) { visit(Visited{i, slot, element, type, descriptor}); });
   }
}
} // namespace

bool IsStorage(VkDescriptorType type)
{
   return type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
      type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}

bool IsUniform(VkDescriptorType type)
{
   return type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
}

bool IsDynamic(VkDescriptorType type)
{
   return type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}

bool HasSampler(VkDescriptorType type)
{
   return type == VK_DESCRIPTOR_TYPE_SAMPLER || type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
}

void VisitSet(const Objects& objects, const BoundSet& bound,
   const std::function<void(uint32_t slot, uint32_t element, VkDescriptorType type, const Descriptor& descriptor)>& visit)
{
   if (bound.layout)
      return VisitDescriptorBuffer(objects, *bound.layout, bound.address, MAX_ARRAY_ELEMENTS, visit);
   if (!bound.set || !bound.set->layout)
      return;
   std::scoped_lock lock(bound.set->mutex);
   const DescriptorSet::Bindings& bindings = bound.set->GetBindings(objects);
   for (const auto& [slot, binding] : bound.set->layout->bindings)
   {
      const auto descriptors = bindings.find(slot);
      if (descriptors == bindings.end())
         continue;
      for (size_t element = 0; element < std::min<size_t>(descriptors->second.size(), MAX_ARRAY_ELEMENTS); element++)
      {
         const Descriptor& descriptor = descriptors->second[element];
         if (!IsDynamic(binding.type) || binding.first_dynamic + element >= bound.dynamic_offsets.size())
         {
            visit(slot, uint32_t(element), binding.type, descriptor);
            continue;
         }
         Descriptor moved = descriptor;
         moved.offset += bound.dynamic_offsets[binding.first_dynamic + element];
         visit(slot, uint32_t(element), binding.type, moved);
      }
   }
}

std::optional<Descriptor> FindDescriptor(const Objects& objects, DescriptorSet& set, std::span<const uint32_t> dynamic_offsets, uint32_t slot, uint32_t element)
{
   if (!set.layout || element >= MAX_ARRAY_ELEMENTS)
      return std::nullopt;
   std::optional<Descriptor> found;
   {
      std::scoped_lock lock(set.mutex);
      found = set.Read(objects, slot, element);
   }
   if (!found || dynamic_offsets.empty())
      return found;
   const auto binding = set.layout->bindings.find(slot);
   if (binding != set.layout->bindings.end() && IsDynamic(binding->second.type) && binding->second.first_dynamic + element < dynamic_offsets.size())
      found->offset += dynamic_offsets[binding->second.first_dynamic + element];
   return found;
}

void VisitDescriptors(const Objects& objects, const BoundDescriptors& bound, ShaderStage stage, std::optional<uint32_t> space,
   const std::function<void(const Visited& visited)>& visit)
{
   Visit(objects, *bound.pipeline, bound.sets, bound.heaps, bound.push_data, stage, space, visit);
}

void VisitDescriptors(const Objects& objects, const CommandBuffer::State& state, ShaderStage stage, std::optional<uint32_t> space,
   const std::function<void(const Visited& visited)>& visit)
{
   const bool compute = stage == ShaderStage::Compute;
   if (state.pipelines[compute])
      Visit(objects, *state.pipelines[compute], state.sets[compute], state.heaps, state.push_constants, stage, space, visit);
}

std::optional<Descriptor> FindDescriptor(const Objects& objects, const CommandBuffer::State& state, ShaderStage stage, uint32_t set, uint32_t slot, uint32_t element)
{
   const bool compute = stage == ShaderStage::Compute;
   const Pipeline* const pipeline = state.pipelines[compute].get();
   // The usual case, without a lookup of the set's other objects
   if (pipeline && !pipeline->uses_heaps && set < state.sets[compute].size() && !state.sets[compute][set].layout)
   {
      const BoundSet& bound = state.sets[compute][set];
      return bound.set ? FindDescriptor(objects, *bound.set, bound.dynamic_offsets, slot, element) : std::nullopt;
   }
   std::optional<Descriptor> found;
   VisitDescriptors(objects, state, stage, set, [&](const Visited& visited) {
      if (visited.slot == slot && visited.element == element)
         found = visited.descriptor;
   });
   return found;
}

BoundDescriptors GetBound(const CommandBuffer::State& state, bool compute)
{
   BoundDescriptors bound = {.pipeline = state.pipelines[compute]};
   if (bound.pipeline && bound.pipeline->uses_heaps)
   {
      bound.heaps = state.heaps;
      bound.push_data = state.push_constants;
   }
   else
      bound.sets = state.sets[compute];
   return bound;
}

bool AreInMemory(const BoundDescriptors& bound)
{
   return (bound.pipeline && bound.pipeline->uses_heaps) || std::ranges::any_of(bound.sets, [](const BoundSet& set) { return set.layout != nullptr; });
}

void AddCommandPool(Objects& objects, VkCommandPool pool, const VkCommandPoolCreateInfo& info)
{
   objects.command_pools.Add(pool, std::make_shared<CommandPool>(info.queueFamilyIndex, info.flags));
}

void AddCommandBuffers(Objects& objects, const VkCommandBufferAllocateInfo& info, const VkCommandBuffer* command_buffers)
{
   const std::shared_ptr<const CommandPool> pool = objects.command_pools.Find(info.commandPool);
   for (uint32_t i = 0; i < info.commandBufferCount; i++)
   {
      auto added = std::make_shared<CommandBuffer>();
      added->handle = command_buffers[i];
      added->queue_family = pool ? pool->queue_family : UINT32_MAX;
      added->pool = ToId(info.commandPool);
      added->pool_flags = pool ? pool->flags : 0;
      added->secondary = info.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
      objects.command_buffers.Add(command_buffers[i], std::move(added));
   }
}

void RemoveCommandBuffers(Objects& objects, std::span<const VkCommandBuffer> command_buffers)
{
   command_buffer_generation.fetch_add(1, std::memory_order_release);
   for (const VkCommandBuffer command_buffer : command_buffers)
   {
      // Its last thread still has it cached: what it keeps goes now
      if (const std::shared_ptr<CommandBuffer> removed = command_buffer ? objects.command_buffers.Remove(command_buffer) : nullptr)
         removed->ReleaseKept();
   }
}

void RemoveCommandBuffers(Objects& objects)
{
   command_buffer_generation.fetch_add(1, std::memory_order_release);
   objects.command_buffers.RemoveIf([](CommandBuffer& command_buffer) {
      command_buffer.ReleaseKept();
      return true;
   });
}

void RemovePoolCommandBuffers(Objects& objects, VkCommandPool pool)
{
   command_buffer_generation.fetch_add(1, std::memory_order_release);
   objects.command_buffers.RemoveIf([&](CommandBuffer& command_buffer) {
      if (command_buffer.pool != ToId(pool))
         return false;
      command_buffer.ReleaseKept();
      return true;
   });
   objects.command_pools.Remove(pool);
}

CommandBuffer* FindCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   struct Cached
   {
      VkCommandBuffer handle = VK_NULL_HANDLE;
      uint64_t generation = 0;
      CommandBuffer* command_buffer = nullptr;
   };

   thread_local Cached cached; // As in FindDeviceCached
   const uint64_t generation = command_buffer_generation.load(std::memory_order_acquire);
   if (cached.handle != command_buffer || cached.generation != generation || !cached.command_buffer)
   {
      thread_local std::shared_ptr<CommandBuffer> kept;
      kept = dispatch.objects->command_buffers.Find(command_buffer);
      cached = {command_buffer, generation, kept.get()};
   }
   return cached.command_buffer;
}

FoundCommandBuffer FindCommandBuffer(VkCommandBuffer command_buffer)
{
   struct Cached
   {
      VkCommandBuffer handle = VK_NULL_HANDLE;
      uint64_t device_generation = 0;
      uint64_t generation = 0;
      FoundCommandBuffer found;
   };

   thread_local Cached cached; // As in FindDeviceCached
   const uint64_t device_generation = Hooks::Vulkan::GetDeviceGeneration(), generation = command_buffer_generation.load(std::memory_order_acquire);
   if (cached.handle == command_buffer && cached.device_generation == device_generation && cached.generation == generation)
      return cached.found;
   FoundCommandBuffer found = {.dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer)};
   if (found.dispatch && found.dispatch->objects)
      found.command_buffer = FindCommandBuffer(*found.dispatch, command_buffer);
   // One that is added later doesn't change the generation
   if (found.command_buffer)
   {
      thread_local std::shared_ptr<const void> kept_device, kept_command_buffer;
      kept_device = Hooks::Vulkan::FindDevice(command_buffer);
      kept_command_buffer = found.dispatch->objects->command_buffers.Find(command_buffer);
      cached = {command_buffer, device_generation, generation, found};
   }
   return found;
}

void OnBegin(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo& info)
{
   CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer);
   if (!found)
      return;
   CommandBuffer::State& state = found->state;
   state = {.sets = {Recycle(state.sets[0]), Recycle(state.sets[1])},
      .descriptor_buffers = Recycle(state.descriptor_buffers),
      .push_constants = Recycle(state.push_constants),
      .pushes = Recycle(state.pushes),
      .viewports = Recycle(state.viewports),
      .scissors = Recycle(state.scissors),
      .blend = {.targets = Recycle(state.blend.targets)},
      .dynamic = Recycle(state.dynamic),
      .vertex_buffers = Recycle(state.vertex_buffers),
      .vertex_bindings = Recycle(state.vertex_bindings),
      .vertex_attributes = Recycle(state.vertex_attributes),
      .layouts = Recycle(state.layouts),
      .targets = {.colors = Recycle(state.targets.colors)},
      .attachments = Recycle(state.attachments),
      .imageless = Recycle(state.imageless),
      .buffer_writes = Recycle(state.buffer_writes),
      .motion_vectors = std::move(state.motion_vectors),
      .split_inputs = {.vertex_buffers = Recycle(state.split_inputs.vertex_buffers)}};
   state.usage = info.flags;
   found->ReleaseKept();
#if DEVELOPMENT
   found->recording.reset();
#endif
   if (!found->secondary || !info.pInheritanceInfo)
      return;
   const VkCommandBufferInheritanceInfo& inheritance = *info.pInheritanceInfo;
   state.outer_queries = inheritance.occlusionQueryEnable || inheritance.pipelineStatistics != 0;
   if (const auto* conditional =
          FindInChain<VkCommandBufferInheritanceConditionalRenderingInfoEXT>(inheritance.pNext, VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_CONDITIONAL_RENDERING_INFO_EXT))
      state.conditional = conditional->conditionalRenderingEnable;
   if (const auto* rects =
          FindInChain<VkCommandBufferInheritanceViewportScissorInfoNV>(inheritance.pNext, VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_VIEWPORT_SCISSOR_INFO_NV))
      state.inherits_rects = rects->viewportScissor2D;
   if (const auto* heaps =
          FindInChain<VkCommandBufferInheritanceDescriptorHeapInfoEXT>(inheritance.pNext, VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_DESCRIPTOR_HEAP_INFO_EXT))
   {
      state.heaps = {.resources = heaps->pResourceHeapBindInfo ? heaps->pResourceHeapBindInfo->heapRange.address : 0,
         .samplers = heaps->pSamplerHeapBindInfo ? heaps->pSamplerHeapBindInfo->heapRange.address : 0};
      if (heaps->pResourceHeapBindInfo)
         state.resource_heap = *heaps->pResourceHeapBindInfo;
      if (heaps->pSamplerHeapBindInfo)
         state.sampler_heap = *heaps->pSamplerHeapBindInfo;
      state.inherits_heaps = true;
   }
   // Dynamic rendering's inheritance names no images, and a render pass's may not: the targets are then found when it runs
   if (info.flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)
   {
      state.in_pass = true;
      state.inherited_pass = true;
      state.render_pass = dispatch.objects->render_passes.Find(inheritance.renderPass);
      if (const std::shared_ptr<const Framebuffer> framebuffer = dispatch.objects->framebuffers.Find(inheritance.framebuffer))
         state.attachments = framebuffer->views;
      state.subpass = inheritance.subpass;
      SetSubpassTargets(state);
   }
}

void OnWriteBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, VkBuffer source, VkDeviceSize source_offset)
{
   Uploads* uploads = dispatch.objects->uploads.get();
   CommandBuffer* found = dispatch.motion_vectors || uploads ? FindCommandBuffer(dispatch, command_buffer) : nullptr;
   std::shared_ptr<const Buffer> target = found ? dispatch.objects->buffers.Find(buffer) : nullptr;
   if (!target)
      return;
   if (uploads)
      uploads->OnWrite(found->state.uploads, *target, offset, size, source != VK_NULL_HANDLE ? dispatch.objects->buffers.Find(source) : nullptr, source_offset);
   if (!dispatch.motion_vectors || !(target->usage & VK_BUFFER_USAGE_VERTEX_BUFFER_BIT))
      return;
   OnWritten(*target, offset, size);
   found->state.buffer_writes.push_back({std::move(target), offset, size});
}

void OnWriteWholeBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer)
{
   if (dispatch.objects->uploads)
      OnWriteBuffer(dispatch, command_buffer, buffer, 0, VK_WHOLE_SIZE);
}

void OnDispatchWrites(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   Uploads* uploads = dispatch.objects->uploads.get();
   CommandBuffer* found = uploads ? FindCommandBuffer(dispatch, command_buffer) : nullptr;
   if (!found)
      return;
   VisitDescriptors(*dispatch.objects, found->state, ShaderStage::Compute, std::nullopt, [&](const Visited& visited) {
      const Descriptor& descriptor = visited.descriptor;
      if (visited.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || visited.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC)
      {
         if (descriptor.buffer)
            uploads->OnWrite(found->state.uploads, *descriptor.buffer, descriptor.offset, descriptor.range);
      }
      else if (visited.type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER && descriptor.buffer_view && descriptor.buffer_view->buffer)
         uploads->OnWrite(found->state.uploads, *descriptor.buffer_view->buffer, descriptor.buffer_view->offset, descriptor.buffer_view->range);
   });
}

std::shared_ptr<FirstUse> AddFirstUse(VkCommandBuffer command_buffer)
{
   auto added = std::make_shared<FirstUse>();
   const DeviceDispatch* const dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
   if (CommandBuffer* const found = dispatch ? FindCommandBuffer(*dispatch, command_buffer) : nullptr)
      found->first_uses.push_back(added);
   return added;
}

void GetFirstUses(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::vector<std::shared_ptr<FirstUse>>& first_uses)
{
   if (const std::shared_ptr<const CommandBuffer> found = dispatch.objects->command_buffers.Find(command_buffer))
      first_uses.append_range(found->first_uses);
}

void OnSubmitWrites(const DeviceDispatch& dispatch, std::span<const VkCommandBuffer> command_buffers)
{
   for (size_t i = 0; dispatch.objects->uploads && i < command_buffers.size(); i++)
   {
      const std::shared_ptr<CommandBuffer> submitted = dispatch.objects->command_buffers.Find(command_buffers[i]);
      if (!submitted)
         continue;
      if (std::exchange(submitted->state.wrote_buffers, submitted->state.wrote_buffers || submitted->state.uploads))
         dispatch.objects->uploads->OnSubmitAgain();
      if (submitted->state.uploads)
         dispatch.objects->uploads->KeepLast(*submitted->state.uploads);
      submitted->state.uploads.reset();
   }
   for (size_t i = 0; dispatch.motion_vectors && i < command_buffers.size(); i++)
   {
      const std::shared_ptr<const CommandBuffer> submitted = dispatch.objects->command_buffers.Find(command_buffers[i]);
      if (!submitted)
         continue;
      for (const BufferWrite& write : submitted->state.buffer_writes)
         OnWritten(*write.buffer, write.offset, write.size);
   }
}

void SetVariant(CommandBuffer& command_buffer, VkPipelineBindPoint bind_point, std::shared_ptr<const Shaders::Variants::Vulkan::Built> variant,
   const Resources::LumaCBuffers::Vulkan::Set& luma_set)
{
   command_buffer.state.variants[bind_point] = std::move(variant);
   command_buffer.state.uses_original[bind_point] = false;
   command_buffer.state.luma_sets[bind_point] = luma_set;
   // Also what a set with textures reads (Database::Vulkan)
   if (luma_set.in_use && luma_set.in_use->get() != command_buffer.kept_cbuffers)
   {
      command_buffer.kept.push_back(*luma_set.in_use);
      command_buffer.kept_cbuffers = luma_set.in_use->get();
   }
   command_buffer.state.texture_sets[bind_point].bound = false;
}

void OnBindPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline,
   std::shared_ptr<const Shaders::Variants::Vulkan::Built> variant, const Resources::LumaCBuffers::Vulkan::Set& luma_set)
{
   CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer);
   if (found && bind_point == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR)
      found->state.ray_pipeline = dispatch.objects->ray_pipelines.Find(pipeline);
   if (!found || bind_point > VK_PIPELINE_BIND_POINT_COMPUTE)
      return;
   const std::shared_ptr<const Pipeline>& bound = found->state.pipelines[bind_point] = dispatch.objects->pipelines.Share(pipeline);
   // Fixed ones undo the dynamic ones
   if (bound && !bound->has_dynamic_rects && !(bound->viewports.empty() && bound->scissors.empty()))
      found->state.replaced_viewports.bound = found->state.replaced_scissors.bound = false;
   // They would be set over the pipeline's own after a pass of Luma's. What the game sets from here on may be for its next pipeline.
   if (bound && bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS)
   {
      std::erase_if(found->state.dynamic, [&](const DynamicState& set) { return !bound->dynamic.Has(set.state); });
      // With a dynamic vertex input the strides are dynamic too
      if (!found->state.vertex_buffers.empty() && !bound->dynamic.Has(VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE) &&
         !bound->dynamic.Has(VK_DYNAMIC_STATE_VERTEX_INPUT_EXT))
         found->state.vertex_buffers.clear();
   }
   SetVariant(*found, bind_point, std::move(variant), luma_set);
   // It unbinds the shader objects of its stages
   for (size_t stage = 0; stage < Shaders::STAGE_COUNT; stage++)
   {
      if ((ShaderStage(stage) == ShaderStage::Compute) == (bind_point == VK_PIPELINE_BIND_POINT_COMPUTE))
         found->state.shader_objects[stage].reset();
   }
}

void OnBindShaders(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkShaderStageFlagBits> stages, const VkShaderEXT* shaders)
{
   CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer);
   if (!found)
      return;
   CommandBuffer::State& state = found->state;
   for (size_t i = 0; i < stages.size(); i++)
   {
      if (const std::optional<ShaderStage> stage = GetStage(stages[i]))
         state.shader_objects[size_t(*stage)] = shaders && shaders[i] != VK_NULL_HANDLE ? dispatch.objects->shader_objects.Find(shaders[i]) : nullptr;
   }
   constexpr size_t COMPUTE = size_t(ShaderStage::Compute);
   std::array<std::shared_ptr<const Pipeline>, Shaders::STAGE_COUNT> graphics = state.shader_objects;
   graphics[COMPUTE].reset();
   const auto bind = [&](VkPipelineBindPoint bind_point, std::span<const std::shared_ptr<const Pipeline>> objects) {
      state.pipelines[bind_point] = MakePipeline(objects);
      SetVariant(*found, bind_point, nullptr, {});
   };
   if (std::ranges::contains(stages, VK_SHADER_STAGE_COMPUTE_BIT))
      bind(VK_PIPELINE_BIND_POINT_COMPUTE, std::span(state.shader_objects).subspan(COMPUTE, 1));
   if (std::ranges::any_of(stages, [](VkShaderStageFlagBits stage) { return stage != VK_SHADER_STAGE_COMPUTE_BIT; }))
      bind(VK_PIPELINE_BIND_POINT_GRAPHICS, graphics);
}

bool HasRayStages(const DeviceDispatch& dispatch, VkShaderStageFlags stages)
{
   constexpr VkShaderStageFlags RAY_STAGES = VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_ANY_HIT_BIT_KHR | VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR | VK_SHADER_STAGE_MISS_BIT_KHR |
      VK_SHADER_STAGE_INTERSECTION_BIT_KHR | VK_SHADER_STAGE_CALLABLE_BIT_KHR;
   // VK_SHADER_STAGE_ALL has them on a device without ray tracing too
   return (stages & RAY_STAGES) && std::ranges::contains(dispatch.creation.extensions, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
}

void OnBindSets(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first,
   std::span<const VkDescriptorSet> sets, std::span<const VkDescriptorSet> bound_sets, std::span<const uint32_t> dynamic_offsets)
{
   CommandBuffer* found = FollowDescriptors(dispatch, command_buffer, bind_point, layout);
   if (!found)
      return;
   if (bind_point == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR)
   {
      found->state.ray_offsets.clear();
      return;
   }
   const std::span<BoundSet> bound = GetSets(found->state, bind_point, first, sets.size());
   const uint32_t order = ++found->state.set_order;
   for (size_t i = 0; i < sets.size(); i++)
   {
      BoundSet& set = bound[i];
      DescriptorSet* const game = dispatch.objects->sets.Get(sets[i]);
      set = {.set = game ? game->shared_from_this() : nullptr,
         .dynamic_offsets = Recycle(set.dynamic_offsets),
         .handle = bound_sets[i],
         .pipeline_layout = layout,
         .order = order};
      if (!set.set || !set.set->layout)
         continue;
      const size_t count = std::min(set.set->layout->dynamic_count, dynamic_offsets.size());
      set.dynamic_offsets.assign(dynamic_offsets.begin(), dynamic_offsets.begin() + count);
      dynamic_offsets = dynamic_offsets.subspan(count);
   }
}

void OnBindDescriptorBuffers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkDescriptorBufferBindingInfoEXT> buffers)
{
   CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer);
   if (!found)
      return;
   ForgetHeaps(found->state);
   ForgetTextureSets(found->state);
   found->state.ray_offsets.clear();
   // The offsets are to be set again
   for (std::vector<BoundSet>& sets : found->state.sets)
      std::ranges::replace_if(sets, [](const BoundSet& set) { return set.layout != nullptr; }, BoundSet());
   found->state.descriptor_buffers.clear();
   found->state.extended_descriptor_buffers = false;
   for (VkDescriptorBufferBindingInfoEXT buffer : buffers)
   {
      found->state.extended_descriptor_buffers |= buffer.pNext != nullptr;
      buffer.pNext = nullptr;
      found->state.descriptor_buffers.push_back(buffer);
   }
}

void OnSetDescriptorBufferOffsets(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout,
   uint32_t first, std::span<const uint32_t> buffers, const VkDeviceSize* offsets)
{
   CommandBuffer* found = FollowDescriptors(dispatch, command_buffer, bind_point, layout);
   if (!found)
      return;
   // None for a layout that the game only described: the sets of before are still gone
   const PipelineLayout* const pipeline_layout = dispatch.objects->pipeline_layouts.Get(layout);
   const std::span<BoundSet> bound = GetSets(found->state, bind_point, first, buffers.size());
   const uint32_t order = ++found->state.set_order;
   for (size_t i = 0; i < buffers.size(); i++)
   {
      BoundSet& set = bound[i];
      set = {.pipeline_layout = layout, .descriptor_buffer = buffers[i], .descriptor_offset = offsets[i], .order = order};
      if (!pipeline_layout || first + i >= pipeline_layout->sets.size() || buffers[i] >= found->state.descriptor_buffers.size())
         continue;
      set.layout = pipeline_layout->sets[first + i];
      set.address = found->state.descriptor_buffers[buffers[i]].address + offsets[i];
   }
}

void OnBindEmbeddedSamplers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set)
{
   CommandBuffer* found = FollowDescriptors(dispatch, command_buffer, bind_point, layout);
   if (!found)
      return;
   BoundSet& bound = GetSets(found->state, bind_point, set, 1).front();
   bound = {};
   const PipelineLayout* const pipeline_layout = dispatch.objects->pipeline_layouts.Get(layout);
   if (pipeline_layout && set < pipeline_layout->sets.size())
      bound = {.set = MakeSet(pipeline_layout->sets[set]), .pipeline_layout = layout, .embedded = true, .order = ++found->state.set_order};
}

void OnPushConstants(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset,
   std::span<const std::byte> values)
{
   CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer);
   if (!found)
      return;
   ForgetHeaps(found->state);
   found->state.inline_layouts |= layout == VK_NULL_HANDLE;
   WritePushed(found->state, offset, values);
   bool keeps = dispatch.objects->restores;
#if DEVELOPMENT
   keeps = true; // The debug draw freezes them
#endif
   if (!keeps || layout == VK_NULL_HANDLE)
      return;
   std::vector<ConstantPush>& pushes = found->state.pushes;
   const auto same = std::ranges::find_if(pushes, [&](const ConstantPush& push) {
      return push.layout == layout && push.stages == stages && push.offset == offset && push.values.size() == values.size();
   });
   if (same == pushes.end())
   {
      pushes.push_back({layout, stages, offset, {values.begin(), values.end()}});
      return;
   }
   std::ranges::copy(values, same->values.begin());
   std::rotate(same, same + 1, pushes.end());
}

void OnPushData(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t offset, std::span<const std::byte> values)
{
   CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer);
   if (!found)
      return;
   ForgetSets(found->state);
   found->state.has_push_data = true;
   WritePushed(found->state, offset, values);
}

void OnBindHeap(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, bool samplers, const VkBindHeapInfoEXT& info)
{
   CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer);
   if (!found)
      return;
   CommandBuffer::State& state = found->state;
   ForgetSets(state);
   (samplers ? state.heaps.samplers : state.heaps.resources) = info.heapRange.address;
   (samplers ? state.sampler_heap : state.resource_heap) = info;
}

namespace {
// Calls `write` for the pushed set, ready to be written
template <typename Write>
void Push(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set, Write&& write)
{
   CommandBuffer* found = FollowDescriptors(dispatch, command_buffer, bind_point, layout);
   if (!found)
      return;
   if (bind_point > VK_PIPELINE_BIND_POINT_COMPUTE)
   {
      found->state.split_inputs.unfollowed = RAY_TRACING_COMMAND; // The hooks of the splits don't see it of a template
      return;
   }
   BoundSet& bound = GetSets(found->state, bind_point, set, 1).front();
   const PipelineLayout* const pipeline_layout = dispatch.objects->pipeline_layouts.Get(layout);
   if (!pipeline_layout || set >= pipeline_layout->sets.size() || !pipeline_layout->sets[set])
   {
      bound = {};
      return;
   }
   // What this push doesn't write stays, unless the last one was for another layout
   const std::shared_ptr<const SetLayout>& set_layout = pipeline_layout->sets[set];
   const bool goes_on = bound.pushed && (bound.set->layout == set_layout || bound.set->layout->bindings == set_layout->bindings);
   // Something recorded before may keep the last one, only this thread can hand it out
   if (goes_on && IsOnlyOf(bound.set, 1))
      bound.set->layout = set_layout;
   else
   {
      std::shared_ptr<DescriptorSet> pushed = MakeSet(set_layout);
      if (goes_on)
      {
         std::scoped_lock lock(bound.set->mutex);
         pushed->CopyFrom(*bound.set);
      }
      bound = {.set = std::move(pushed), .dynamic_offsets = Recycle(bound.dynamic_offsets), .pushed = true};
   }
   write(*bound.set);
   bound.pipeline_layout = layout;
   bound.order = ++found->state.set_order;
}
} // namespace

void OnPushDescriptors(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set,
   std::span<const VkWriteDescriptorSet> writes, const SamplerSelection& selection)
{
   Push(dispatch, command_buffer, bind_point, layout, set, [&](DescriptorSet& pushed) {
      for (const VkWriteDescriptorSet& write : writes)
         pushed.Write(*dispatch.objects, write, selection);
   });
}

void OnPushDescriptors(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set,
   const UpdateTemplate& update_template, const void* data, const SamplerSelection& selection)
{
   Push(dispatch, command_buffer, bind_point, layout, set, [&](DescriptorSet& pushed) { pushed.Write(*dispatch.objects, update_template, data, selection); });
}

void OnBeginRenderPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderPassBeginInfo& info, VkSubpassContents contents)
{
   CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer);
   if (!found)
      return;
   CommandBuffer::State& state = found->state;
   state.in_pass = true;
   state.render_pass = dispatch.objects->render_passes.Find(info.renderPass);
   const std::shared_ptr<const Framebuffer> framebuffer = dispatch.objects->framebuffers.Find(info.framebuffer);
   state.attachments.clear();
   if (framebuffer)
      state.attachments = framebuffer->views;
   state.imageless.clear();
   state.begin_extended = false;
   for (auto* chain = static_cast<const VkBaseInStructure*>(info.pNext); chain; chain = chain->pNext)
   {
      if (chain->sType != VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO)
      {
         state.begin_extended = true;
         continue;
      }
      const auto& imageless = *reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(chain);
      if (imageless.attachmentCount == 0)
         continue;
      state.imageless.assign(imageless.pAttachments, imageless.pAttachments + imageless.attachmentCount);
      state.attachments.clear();
      for (const VkImageView view : state.imageless)
         state.attachments.push_back(dispatch.objects->image_views.Find(view));
   }
   state.subpass = 0;
   state.contents = contents;
   state.begin = info;
   state.render_area = info.renderArea;
   state.begin.pNext = nullptr;
   state.begin.clearValueCount = 0;
   state.begin.pClearValues = nullptr;
   SetSubpassTargets(state);
}

void OnNextSubpass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkSubpassContents contents)
{
   if (CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer))
   {
      found->state.subpass++;
      found->state.contents = contents;
      SetSubpassTargets(found->state);
   }
}

void OnResumeRendering(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   if (CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer))
      found->state.suspending = true;
}

void OnBeginRendering(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderingInfo& info)
{
   CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer);
   if (!found)
      return;
   CommandBuffer::State& state = found->state;
   const auto get = [&](const VkRenderingAttachmentInfo* attachment) {
      return attachment && attachment->imageView != VK_NULL_HANDLE ? Attachment{dispatch.objects->image_views.Find(attachment->imageView), attachment->imageLayout} : Attachment();
   };
   state.in_pass = true;
   state.suspending = (info.flags & VK_RENDERING_SUSPENDING_BIT) != 0;
   state.render_area = info.renderArea;
   state.pass_order++;
   state.targets = {.colors = Recycle(state.targets.colors), .depth = get(info.pDepthAttachment), .stencil = get(info.pStencilAttachment), .known = true};
   for (const VkRenderingAttachmentInfo& color : std::span(info.pColorAttachments, info.colorAttachmentCount))
      state.targets.colors.push_back(get(&color));
}

void OnEndPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   if (CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer))
   {
      CommandBuffer::State& state = found->state;
      if (dispatch.objects->restores)
         AddFinalLayouts(state);
      state.in_pass = false;
      state.targets = {.colors = Recycle(state.targets.colors)};
      state.render_pass.reset();
      state.attachments.clear();
      state.rendering.reset();
      state.splittable = false;
      state.unsplittable.clear();
      state.queries = 0;
      state.keeps_attachments = false;
   }
}

void RunAfterPass(CommandBuffer& command_buffer, const std::function<void()>& call)
{
   CommandBuffer::State& state = command_buffer.state;
   const size_t layouts = state.layouts.size();
   AddFinalLayouts(state);
   const bool in_pass = std::exchange(state.in_pass, false), splittable = std::exchange(state.splittable, false);
   const Targets targets = state.targets;
   for (size_t i = 0; state.render_pass && i < std::min(state.attachments.size(), state.render_pass->attachments.size()); i++)
   {
      const auto move = [&](Attachment& target) {
         if (target.view && target.view == state.attachments[i])
            target.layout = state.render_pass->attachments[i].finalLayout;
      };
      std::ranges::for_each(state.targets.colors, move);
      move(state.targets.depth);
      move(state.targets.stencil);
   }
   call();
   state.targets = targets;
   state.in_pass = in_pass;
   state.splittable = splittable;
   state.layouts.erase(state.layouts.begin() + layouts, state.layouts.end()); // OnEndPass's to add
}

void OnExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries)
{
   CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer);
   if (!found)
      return;
   // What was bound before is undefined after
   CommandBuffer::State& state = found->state;
   state.pipelines = {};
   state.shader_objects = {};
   Shaders::Variants::Vulkan::ShaderObjects::Forget(dispatch, command_buffer);
   state.ray_pipeline.reset();
   state.variants = {};
   state.uses_original = {};
   state.luma_sets = {};
   state.texture_sets = {};
   ForgetSets(state);
   ForgetHeaps(state);
   state.dynamic.clear();
   state.vertex_buffers.clear();
   state.replaced_viewports = {};
   state.replaced_scissors = {};
   for (size_t i = 0; dispatch.objects->uploads && i < secondaries.size(); i++)
   {
      // They were recorded apart from the commands they run between, so their copies don't tell what a call reads
      if (const std::shared_ptr<CommandBuffer> executed = dispatch.objects->command_buffers.Find(secondaries[i]))
      {
         executed->state.wrote_buffers = executed->state.wrote_buffers || executed->state.uploads; // It may be executed again, by another one
         state.wrote_buffers = state.wrote_buffers || executed->state.wrote_buffers;
         executed->state.uploads.reset();
      }
   }
   // But the images are where they left them
   for (const VkCommandBuffer secondary : secondaries)
   {
      const std::shared_ptr<const CommandBuffer> executed =
         dispatch.objects->restores || dispatch.motion_vectors || dispatch.upscalers ? dispatch.objects->command_buffers.Find(secondary) : nullptr;
      if (!executed)
         continue;
      found->first_uses.append_range(executed->first_uses);
      if (dispatch.objects->restores)
         state.layouts.append_range(executed->state.layouts);
      state.buffer_writes.append_range(executed->state.buffer_writes);
   }
}

void OnBarriers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkImageMemoryBarrier> barriers)
{
   CommandBuffer* found = !barriers.empty() && dispatch.objects->restores ? FindCommandBuffer(dispatch, command_buffer) : nullptr;
   for (size_t i = 0; found && i < barriers.size(); i++)
      AddBarrier(found->state, barriers[i]);
}

void OnBarriers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDependencyInfo& info)
{
   CommandBuffer* found = info.imageMemoryBarrierCount > 0 && dispatch.objects->restores ? FindCommandBuffer(dispatch, command_buffer) : nullptr;
   for (uint32_t i = 0; found && i < info.imageMemoryBarrierCount; i++)
      AddBarrier(found->state, info.pImageMemoryBarriers[i]);
}

void SetDynamicState(CommandBuffer::State& state, VkDynamicState dynamic, uint64_t part, Replay replay)
{
   switch (dynamic)
   {
   case VK_DYNAMIC_STATE_VIEWPORT:
   case VK_DYNAMIC_STATE_SCISSOR:
   case VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT:
   case VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT:
   case VK_DYNAMIC_STATE_BLEND_CONSTANTS:
   case VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK:
   case VK_DYNAMIC_STATE_STENCIL_WRITE_MASK:
   case VK_DYNAMIC_STATE_STENCIL_REFERENCE: break;
   default: state.dynamic_version++;
   }
   const auto same = std::ranges::find_if(state.dynamic, [&](const DynamicState& set) { return set.state == dynamic && set.part == part; });
   if (same == state.dynamic.end())
   {
      state.dynamic.push_back({dynamic, part, std::move(replay)});
      return;
   }
   same->replay = std::move(replay);
   // Last again if what was set since may overlap it: another part of the same state, or its variant with a count
   const auto get_whole = [](VkDynamicState part_of) {
      switch (part_of)
      {
      case VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT: return VK_DYNAMIC_STATE_VIEWPORT;
      case VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT: return VK_DYNAMIC_STATE_SCISSOR;
      default: return part_of;
      }
   };
   const auto overlaps = [&](const DynamicState& later) { return get_whole(later.state) == get_whole(dynamic); };
   if (std::any_of(same + 1, state.dynamic.end(), overlaps))
      std::rotate(same, same + 1, state.dynamic.end());
}

void SetVertexBuffers(CommandBuffer::State& state, uint32_t first, std::span<const VkBuffer> buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes,
   const VkDeviceSize* strides)
{
   std::vector<VertexBuffer>& slots = state.vertex_buffers;
   if (strides && slots.size() < first + buffers.size())
      slots.resize(first + buffers.size());
   for (size_t i = 0; i < buffers.size() && first + i < slots.size(); i++)
   {
      VertexBuffer& slot = slots[first + i];
      slot = {.buffer = buffers[i], .offset = offsets[i], .size = sizes ? std::optional(sizes[i]) : std::nullopt, .stride = strides ? std::optional(strides[i]) : slot.stride};
   }
}

std::optional<VkImageLayout> FindLayout(const Objects& objects, const CommandBuffer::State& state, VkImage image, const VkImageSubresourceRange& range)
{
   if (const std::optional<VkImageLayout> suspended = FindSuspendedLayout(state, image, range))
      return suspended;
   const auto is_target = [&](const Attachment& attachment) {
      return attachment.view && attachment.view->image && attachment.view->image->handle == image && Overlaps(attachment.view->range, range);
   };
   for (const Attachment& color : state.targets.colors)
   {
      if (is_target(color))
         return color.layout;
   }
   for (const Attachment* attachment : {&state.targets.depth, &state.targets.stencil})
   {
      if (is_target(*attachment))
         return attachment->layout;
   }
   for (const ImageLayout& layout : std::views::reverse(state.layouts))
   {
      if (layout.image == image && Overlaps(layout.range, range))
         return layout.layout;
   }
   // Moved there by an earlier command buffer: what the next call reads it as
   std::optional<VkImageLayout> found;
   for (const bool compute : {false, true})
   {
      const Pipeline* pipeline = state.pipelines[compute].get();
      for (size_t stage = 0; pipeline && !found && stage < Shaders::STAGE_COUNT; stage++)
      {
         if (!pipeline->shaders[stage])
            continue;
         VisitDescriptors(objects, state, ShaderStage(stage), std::nullopt, [&](const Visited& visited) {
            const Descriptor& descriptor = visited.descriptor;
            if (descriptor.image && descriptor.image->image && descriptor.image->image->handle == image && Overlaps(descriptor.image->range, range))
               found = descriptor.layout;
         });
      }
   }
   return found;
}

std::string GetRestoreError(const Objects& objects, const CommandBuffer& command_buffer, VkPipelineBindPoint bind_point)
{
   const CommandBuffer::State& state = command_buffer.state;
   if (!objects.restores)
      return "nothing recorded what the game bound";
   if (state.inherits_heaps)
      return "the command buffer inherits its descriptor heaps";
   if (state.inline_layouts)
      return "the game binds descriptors or constants with a pipeline layout it never created";
   if (state.extended_descriptor_buffers)
      return "the game's descriptor buffers are bound with an extension";
   if (state.pipelines[bind_point] && state.pipelines[bind_point]->handle == VK_NULL_HANDLE && bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS && !objects.unfollowed_extension.empty())
      return std::format("the game binds shader objects, on a device with dynamic states Luma doesn't follow ({})", objects.unfollowed_extension);
   if (bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS || !state.pipelines[bind_point])
      return {};
   for (const VkDynamicState dynamic : state.pipelines[bind_point]->dynamic)
   {
      // vkCmdSetVertexInputEXT sets them too
      if (dynamic == VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE &&
         (std::ranges::any_of(state.vertex_buffers, [](const VertexBuffer& slot) { return slot.stride.has_value(); }) ||
            std::ranges::contains(state.dynamic, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT, &DynamicState::state)))
         continue;
      // One the game didn't set is of something its pipeline has off: there's nothing to set again
      if (!IsRecorded(dynamic))
         return std::format("the game's pipeline has a dynamic state Luma doesn't follow (VkDynamicState {})", uint32_t(dynamic));
   }
   return {};
}

void PushAgain(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t index,
   DescriptorSet& set)
{
   const PushedWrites pushed = GetPushedWrites(*dispatch.objects, set);
   if (!pushed.writes.empty())
      dispatch.functions.CmdPushDescriptorSet(command_buffer, bind_point, layout, index, uint32_t(pushed.writes.size()), pushed.writes.data());
}

namespace {
// Whether a set of the layout can be bound where a pipeline layout has the other
bool IsSame(const SetLayout* a, const SetLayout* b)
{
   return a && b && (a == b || (a->flags == b->flags && a->bindings == b->bindings));
}

// Null for one that isn't known: how many dynamic offsets it has isn't either
const SetLayout* GetLayout(const BoundSet& set)
{
   return set.layout ? set.layout.get() : (set.set ? set.set->layout.get() : nullptr);
}

void BindSet(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t index, const BoundSet& set)
{
   const Hooks::Vulkan::DeviceFunctions& functions = dispatch.functions;
   if (set.pushed)
      PushAgain(dispatch, command_buffer, bind_point, layout, index, *set.set);
   else if (set.embedded)
      functions.CmdBindDescriptorBufferEmbeddedSamplersEXT(command_buffer, bind_point, layout, index);
   else if (set.layout)
      functions.CmdSetDescriptorBufferOffsetsEXT(command_buffer, bind_point, layout, index, 1, &set.descriptor_buffer, &set.descriptor_offset);
   else if (set.handle != VK_NULL_HANDLE)
      functions.CmdBindDescriptorSets(command_buffer, bind_point, layout, index, 1, &set.handle, uint32_t(set.dynamic_offsets.size()), set.dynamic_offsets.data());
}

// Each through its own layout, in the game's order
void BindAgain(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, std::span<const BoundSet> sets, bool only_known = false)
{
   std::vector<uint32_t> order;
   for (uint32_t i = 0; i < sets.size(); i++)
   {
      if (sets[i].order > 0 && sets[i].pipeline_layout != VK_NULL_HANDLE && (!only_known || GetLayout(sets[i])))
         order.push_back(i);
   }
   std::ranges::stable_sort(order, {}, [&](uint32_t i) { return sets[i].order; });
   for (const uint32_t i : order)
      BindSet(dispatch, command_buffer, bind_point, sets[i].pipeline_layout, i, sets[i]);
}
} // namespace

void BindSets(const DeviceDispatch& dispatch, CommandBuffer& command_buffer, VkPipelineBindPoint bind_point, const Shaders::Variants::Vulkan::Built* variant)
{
   if (!dispatch.is_amd_driver)
      return;
   CommandBuffer::State& state = command_buffer.state;
   const std::span<const BoundSet> sets = state.sets[bind_point];
   if (variant && (variant->luma_layout == VK_NULL_HANDLE || !variant->game_sets))
      variant = nullptr;
   const VkPipelineLayout last = std::exchange(state.sets_layout[bind_point], variant ? variant->luma_layout : VK_NULL_HANDLE);
   if (!variant)
   {
      if (last != VK_NULL_HANDLE)
         BindAgain(dispatch, command_buffer.handle, bind_point, sets, true);
      return;
   }
   for (uint32_t i = 0; i < std::min(sets.size(), variant->game_sets->size()); i++)
   {
      if (IsSame(GetLayout(sets[i]), (*variant->game_sets)[i].get()))
         BindSet(dispatch, command_buffer.handle, bind_point, variant->luma_layout, i, sets[i]);
   }
}

VkPipelineLayout GetSetLayout(const CommandBuffer::State& state, VkPipelineBindPoint bind_point, const BoundSet& set)
{
   return state.sets_layout[bind_point] != VK_NULL_HANDLE ? state.sets_layout[bind_point] : set.pipeline_layout;
}

void Restore(const DeviceDispatch& dispatch, CommandBuffer& command_buffer, VkPipelineBindPoint bind_point)
{
   CommandBuffer::State& state = command_buffer.state;
   const Hooks::Vulkan::DeviceFunctions& functions = dispatch.functions;
   const VkCommandBuffer handle = command_buffer.handle;
   const Shaders::Variants::Vulkan::Built* variant = state.variants[bind_point].get();
   const Pipeline* pipeline = state.pipelines[bind_point].get();
   if (pipeline && pipeline->handle != VK_NULL_HANDLE)
      functions.CmdBindPipeline(handle, bind_point, variant ? variant->handle : pipeline->handle);
   else
      Shaders::Variants::Vulkan::ShaderObjects::RestoreOverPipeline(dispatch, handle, bind_point); // Ahead of the state: it makes undefined what the pipeline had static

   if (!state.descriptor_buffers.empty() && functions.CmdBindDescriptorBuffersEXT)
      functions.CmdBindDescriptorBuffersEXT(handle, uint32_t(state.descriptor_buffers.size()), state.descriptor_buffers.data());
   if (state.resource_heap && functions.CmdBindResourceHeapEXT)
      functions.CmdBindResourceHeapEXT(handle, &*state.resource_heap);
   if (state.sampler_heap && functions.CmdBindSamplerHeapEXT)
      functions.CmdBindSamplerHeapEXT(handle, &*state.sampler_heap);

   // Binding the descriptor buffers undid the offsets of every bind point
   if (!state.descriptor_buffers.empty())
   {
      const VkPipelineBindPoint other = bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
      BindAgain(dispatch, handle, other, state.sets[other]);
      BindAgain(dispatch, handle, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, state.ray_offsets);
      state.sets_layout[other] = VK_NULL_HANDLE;
   }
   BindAgain(dispatch, handle, bind_point, state.sets[bind_point]);
   state.sets_layout[bind_point] = VK_NULL_HANDLE;
   ForgetTextureSets(state);
   Shaders::Variants::Vulkan::OnBindSets(dispatch, handle);
   using Resources::LumaCBuffers::Vulkan::Model;
   const Resources::LumaCBuffers::Vulkan::DeviceSets* luma_sets = Shaders::Variants::Vulkan::GetLumaSets(dispatch);

   for (const ConstantPush& push : state.pushes)
      functions.CmdPushConstants(handle, push.layout, push.stages, push.offset, uint32_t(push.values.size()), push.values.data());
   if (state.has_push_data)
   {
      const VkPushDataInfoEXT push = {.sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT, .offset = 0, .data = {state.push_constants.data(), state.push_constants.size()}};
      functions.CmdPushDataEXT(handle, &push);
   }
   // Over the game's push data, which both bind points share
   for (const VkPipelineBindPoint other : {VK_PIPELINE_BIND_POINT_GRAPHICS, VK_PIPELINE_BIND_POINT_COMPUTE})
   {
      const Shaders::Variants::Vulkan::Built* reader = state.variants[other].get();
      if (reader && reader->reads_luma && reader->model == Model::Heaps && luma_sets)
         luma_sets->Bind(handle, other, VK_NULL_HANDLE, Model::Heaps, state.luma_sets[other]);
   }
   if (bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS)
      return;
   for (const DynamicState& dynamic : state.dynamic)
      dynamic.replay(functions, handle);
   BindStrides(functions, handle, state.vertex_buffers);
}

bool RestoreClobbered(const DeviceDispatch& dispatch, CommandBuffer& command_buffer)
{
   bool restored = false;
   for (const VkPipelineBindPoint bind_point : {VK_PIPELINE_BIND_POINT_GRAPHICS, VK_PIPELINE_BIND_POINT_COMPUTE})
   {
      if (!std::exchange(command_buffer.state.clobbered[bind_point], false))
         continue;
      restored = true;
      Restore(dispatch, command_buffer, bind_point);
      if (bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS)
         command_buffer.state.replaced_viewports.bound = command_buffer.state.replaced_scissors.bound = false;
   }
   return restored;
}
} // namespace Vulkan
} // namespace Tracking
} // namespace Luma
