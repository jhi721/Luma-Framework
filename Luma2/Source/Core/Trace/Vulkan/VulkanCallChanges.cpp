#if DEVELOPMENT
#include "Trace/Vulkan/VulkanCallChanges.hpp"

#include <algorithm>
#include <expected>
#include <format>
#include <map>
#include <mutex>
#include <span>
#include <utility>

#include "Hooks/HookScope.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/Vulkan/VulkanResourceAllocator.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanSetCopies.hpp"
#include "Trace/DebugDrawInternal.hpp"
#include "Trace/Vulkan/VulkanImageCopies.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"

namespace Luma {
namespace Trace {
namespace DebugDraw {
namespace Vulkan {
using Readback::ViewKind;
using Resources::Allocator::Vulkan::AllocatedImage;
using Resources::Vulkan::Owned;
using Resources::Vulkan::SetWrite;
using Shaders::Container::BindingType;
using Trace::Vulkan::BoundView;
using Trace::Vulkan::Descriptor;
using Trace::Vulkan::Image;
using Trace::Vulkan::ImageView;
using Trace::Vulkan::Recording;
using Trace::Vulkan::Visited;

namespace {
// More than any pass reads, but for a mistake
constexpr VkDeviceSize MAX_BUFFER_BYTES = 256ull << 20;
constexpr VkDeviceSize ALIGNMENT = 256; // As large as any device's for a descriptor's offset

struct FrozenImage
{
   AllocatedImage own;
   Owned owned_view;
   std::shared_ptr<const ImageView> view;
};

// A descriptor the call reads
struct Input
{
   uint32_t space = 0;
   uint32_t slot = 0;
   uint32_t element = 0;
   VkDescriptorType type = VK_DESCRIPTOR_TYPE_SAMPLER;
   Descriptor descriptor; // The game's, then the frozen one
};
} // namespace

// Written by the call it's made at, then only read
struct Frozen
{
   VkDevice device = VK_NULL_HANDLE;
   std::vector<Input> inputs;
   std::vector<std::byte> push_constants;
   std::vector<FrozenImage> images;
   Resources::Allocator::Vulkan::MappedBuffer buffer;
   // Under Internal::mutex: what the copies were recorded on, until it was submitted
   std::weak_ptr<Recording> recorder;
   bool submitted = false;
};

namespace {
std::shared_ptr<Frozen> current; // Of the target, under Internal::mutex

bool IsSampled(VkDescriptorType type)
{
   return type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
}

const Input* Find(const Frozen& frozen, uint32_t space, uint32_t slot, uint32_t element)
{
   const auto found = std::ranges::find_if(frozen.inputs, [&](const Input& input) { return input.space == space && input.slot == slot && input.element == element; });
   return found != frozen.inputs.end() ? &*found : nullptr;
}

// What the shaders only read
std::vector<Input> FindInputs(const DeviceDispatch& dispatch, const CommandBuffer::State& state, bool compute)
{
   std::vector<Input> inputs;
   for (size_t i = 0; i < Shaders::STAGE_COUNT; i++)
   {
      const Shaders::Database::Shader* shader = state.pipelines[compute]->shaders[i];
      if (!shader)
         continue;
      Trace::Vulkan::VisitDescriptors(*dispatch.objects, state, ShaderStage(i), std::nullopt, [&](const Visited& visited) {
         const auto& [space, slot, element, type, descriptor] = visited;
         const auto reads = [&](BindingType binding) { return Trace::Vulkan::Reads(*shader, binding, space, slot); };
         const bool image = IsSampled(type) && descriptor.image && descriptor.image->image && reads(BindingType::ShaderResource);
         const bool buffer = descriptor.buffer &&
            (Tracking::Vulkan::IsUniform(type) ? reads(BindingType::ConstantBuffer) : reads(BindingType::ShaderResource) && !reads(BindingType::UnorderedAccess));
         const auto same = std::ranges::find_if(inputs, [&](const Input& input) { return input.space == space && input.slot == slot && input.element == element; });
         if ((image || buffer) && same == inputs.end())
            inputs.push_back({space, slot, element, type, descriptor});
      });
      // One stage's input can be another's output
      std::erase_if(inputs, [&](const Input& input) {
         return !IsSampled(input.type) && !Tracking::Vulkan::IsUniform(input.type) && Trace::Vulkan::Reads(*shader, BindingType::UnorderedAccess, input.space, input.slot);
      });
   }
   return inputs;
}

std::expected<FrozenImage, std::string> CreateFrozenImage(const DeviceDispatch& dispatch, const CommandBuffer& recorded, const ImageView& view, VkImageCreateInfo& info)
{
   const Image& image = *view.image;
   const VkImageSubresourceRange& range = view.range;
   if (dispatch.objects->images.Find(image.handle) != view.image)
      return std::unexpected("its image was destroyed");
   const auto aspect = Trace::Vulkan::GetAspect(ViewKind::ShaderResource, range.aspectMask);
   if (const std::string_view error = GetCopyError(dispatch, recorded, image, aspect); !error.empty())
      return std::unexpected(std::string(error));
   if (image.type == VK_IMAGE_TYPE_3D && view.type != VK_IMAGE_VIEW_TYPE_3D)
      return std::unexpected("it's a view of a volume's slices");
   info = GetCopyInfo(image, view.format, range);
   info.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT; // The debug draw copies it too
   if (view.type == VK_IMAGE_VIEW_TYPE_CUBE || view.type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
      info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
   std::optional<AllocatedImage> own = CreateImage(dispatch, info);
   if (!own)
      return std::unexpected("the device has no texture of its format, or no memory left for one");
   FrozenImage frozen = {.own = std::move(*own)};
   const std::shared_ptr<Resources::Vulkan::Owner>& owner = Resources::Database::Vulkan::GetOwner(dispatch);
   const VkImageViewCreateInfo view_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = frozen.own.handle,
      .viewType = view.type,
      .format = view.format,
      .components = view.swizzle,
      .subresourceRange = {range.aspectMask, 0, info.mipLevels, 0, info.arrayLayers}};
   VkImageView handle = VK_NULL_HANDLE;
   if (dispatch.functions.CreateImageView(dispatch.device, &view_info, nullptr, &handle) != VK_SUCCESS)
      return std::unexpected("a view of its copy couldn't be created");
   frozen.owned_view = Owned(owner, &Hooks::Vulkan::DeviceFunctions::DestroyImageView, handle);
   auto described = std::make_shared<Image>(image);
   described->handle = frozen.own.handle;
   described->extent = info.extent;
   described->mips = info.mipLevels;
   described->layers = info.arrayLayers;
   described->readable = true;
   described->swapchain = VK_NULL_HANDLE;
   frozen.view = std::make_shared<ImageView>(ImageView{handle, std::move(described), view.format, view_info.subresourceRange, view.type, view.swizzle});
   return frozen;
}

// Copies what the call reads, leaving the pass it's in
std::expected<std::shared_ptr<Frozen>, std::string> MakeFrozen(const DeviceDispatch& dispatch, CommandBuffer& recorded, bool compute, std::vector<Input> inputs)
{
   if (std::optional<std::string> error = GetSplitError(recorded, !compute))
      return std::unexpected(error->empty() ? std::string("its pass was begun before the option was set") : std::move(*error));
   auto frozen = std::make_shared<Frozen>();
   frozen->device = dispatch.device;
   frozen->push_constants = recorded.state.push_constants;

   struct ImageCopy
   {
      std::shared_ptr<const ImageView> source;
      VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
      VkImageCreateInfo info = {};
   };

   std::vector<ImageCopy> images; // As `frozen->images`

   struct BufferCopy
   {
      VkBuffer source = VK_NULL_HANDLE;
      VkBufferCopy region = {};
   };

   std::vector<BufferCopy> buffers;
   VkDeviceSize size = 0;
   for (Input& input : inputs)
   {
      Descriptor& descriptor = input.descriptor;
      if (IsSampled(input.type))
      {
         auto same = std::ranges::find(images, descriptor.image, &ImageCopy::source);
         if (same == images.end())
         {
            ImageCopy copy = {descriptor.image, descriptor.layout};
            std::expected<FrozenImage, std::string> created = CreateFrozenImage(dispatch, recorded, *descriptor.image, copy.info);
            if (!created)
               return std::unexpected(std::format("the texture at binding {} of set {}: {}", input.slot, input.space, created.error()));
            frozen->images.push_back(std::move(*created));
            images.push_back(std::move(copy));
            same = images.end() - 1;
         }
         descriptor.image = frozen->images[same - images.begin()].view;
         descriptor.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
         continue;
      }
      if (!descriptor.buffer->readable)
         return std::unexpected(std::format("the buffer at binding {} of set {} can't be copied from", input.slot, input.space));
      const VkDeviceSize available = descriptor.buffer->size - std::min(descriptor.offset, descriptor.buffer->size);
      const VkDeviceSize range = std::min(descriptor.range, available);
      if (range == 0 || size + range > MAX_BUFFER_BYTES)
         return std::unexpected(std::format("the buffer at binding {} of set {} is {}", input.slot, input.space, range == 0 ? "empty" : "too large"));
      buffers.push_back({descriptor.buffer->handle, {descriptor.offset, size, range}});
      descriptor.offset = size;
      descriptor.range = range;
      size = (size + range + ALIGNMENT - 1) / ALIGNMENT * ALIGNMENT;
   }
   if (size > 0)
   {
      auto buffer = Resources::Allocator::Vulkan::CreateMappedBuffer(Resources::Database::Vulkan::GetOwner(dispatch), size,
         VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      if (!buffer)
         return std::unexpected("there is no memory left for its buffers");
      frozen->buffer = std::move(*buffer);
   }
   frozen->inputs = std::move(inputs);

   Tracking::Vulkan::Suspend(dispatch, recorded);
   for (size_t i = 0; i < images.size(); i++)
   {
      const ImageView& source = *images[i].source;
      const VkImageLayout layout = compute ? images[i].layout : Tracking::Vulkan::FindSuspendedLayout(recorded.state, source.image->handle, source.range).value_or(images[i].layout);
      RecordCopy(dispatch, recorded.handle, *source.image, source.range, layout, frozen->images[i].own.handle, images[i].info,
         Trace::Vulkan::GetAspect(ViewKind::ShaderResource, source.range.aspectMask));
   }
   for (const BufferCopy& copy : buffers)
      dispatch.functions.CmdCopyBuffer(recorded.handle, copy.source, frozen->buffer.handle, 1, &copy.region);
   Tracking::Vulkan::Synchronize(dispatch, recorded.handle);
   Tracking::Vulkan::Resume(dispatch, recorded);
   frozen->recorder = recorded.recording;
   return frozen;
}

VkPipelineBindPoint GetBindPoint(bool compute)
{
   return compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
}
} // namespace

std::string CallChanges::Freeze(const DeviceDispatch& dispatch, CommandBuffer& recorded, uint64_t generation)
{
   const CommandBuffer::State& state = recorded.state;
   if (Trace::Vulkan::AreInMemory(Trace::Vulkan::GetBound(state, compute)))
      return "the inputs can't be frozen: the game puts their descriptors in memory (descriptor buffers or heaps), not in sets";
   std::vector<Input> inputs = FindInputs(dispatch, state, compute);
   const std::vector<Tracking::Vulkan::BoundSet>& sets = state.sets[compute];
   for (const Input& input : inputs)
   {
      const Tracking::Vulkan::BoundSet& set = sets[input.space];
      if (set.pushed)
         return std::format("the inputs can't be frozen: the game pushes the descriptors of set {}", input.space);
      if (set.set->layout->copy == VK_NULL_HANDLE)
         return std::format("the inputs can't be frozen: set {} can't be copied (its layout has flags or types of an extension, such as update after bind)", input.space);
   }
   std::shared_ptr<Frozen> used;
   {
      std::scoped_lock lock(Internal::mutex);
      if (generation != Internal::target_generation.load(std::memory_order_relaxed) || !Internal::current_options.freeze_inputs)
         return {};
      // Of a command buffer the game dropped
      if (current && !current->submitted && current->recorder.expired())
         current.reset();
      if (current && current->device != dispatch.device)
         return "the inputs are frozen on another device";
      if (current && !current->submitted && current->recorder.lock() != recorded.recording)
         return {}; // Not copied yet: the next frame's are frozen
      used = current;
   }
   if (!used)
   {
      std::expected<std::shared_ptr<Frozen>, std::string> made = MakeFrozen(dispatch, recorded, compute, std::move(inputs));
      if (!made)
         return std::format("the inputs can't be frozen: {}", made.error());
      recorded.kept.push_back(*made);
      std::scoped_lock lock(Internal::mutex);
      if (generation != Internal::target_generation.load(std::memory_order_relaxed) || !Internal::current_options.freeze_inputs || current)
         return {}; // Changed meanwhile
      used = current = std::move(*made);
   }
   else
      recorded.kept.push_back(used);

   for (uint32_t space = 0; space < sets.size(); space++)
   {
      const Tracking::Vulkan::BoundSet& set = sets[space];
      if (!set.set || !set.set->layout || set.set->layout->copy == VK_NULL_HANDLE || set.pushed || std::ranges::none_of(used->inputs, [&](const Input& input) { return input.space == space; }))
         continue;
      const auto edit = [&](uint32_t slot, uint32_t element, VkDescriptorType type, const Descriptor& descriptor) -> SetWrite {
         const Input* input = Find(*used, space, slot, element);
         if (!input || input->type != type)
            return {};
         if (IsSampled(type))
         {
            const Tracking::Vulkan::Sampler* sampler = descriptor.GetSampler();
            return {.image = VkDescriptorImageInfo{sampler ? sampler->handle : VkSampler(VK_NULL_HANDLE), input->descriptor.image->handle, input->descriptor.layout}};
         }
         return {.buffer = VkDescriptorBufferInfo{used->buffer.handle, input->descriptor.offset, input->descriptor.range}};
      };
      std::shared_ptr<const Tracking::Vulkan::DescriptorSet::Substitute> copy;
      std::vector<uint32_t> offsets = set.dynamic_offsets;
      {
         std::scoped_lock lock(set.set->mutex);
         copy = Resources::Vulkan::CopySet(Resources::Database::Vulkan::GetOwner(dispatch), dispatch, set.handle, *set.set, edit);
         size_t dynamic = 0;
         for (const auto& [slot, binding] : set.set->layout->bindings)
         {
            for (uint32_t element = 0; Tracking::Vulkan::IsDynamic(binding.type) && element < binding.count; element++, dynamic++)
            {
               const Input* input = Find(*used, space, slot, element);
               if (input && input->type == binding.type && dynamic < offsets.size())
                  offsets[dynamic] = 0;
            }
         }
      }
      if (!copy)
         return std::format("the inputs can't be frozen: no copy of set {} could be made", space);
      dispatch.functions.CmdBindDescriptorSets(recorded.handle, GetBindPoint(compute), Tracking::Vulkan::GetSetLayout(state, GetBindPoint(compute), set), space, 1, &copy->handle, uint32_t(offsets.size()), offsets.data());
      recorded.kept.push_back(copy);
      spaces.push_back(space);
      frozen = used;
   }
   for (const Tracking::Vulkan::ConstantPush& push : state.pushes)
   {
      if (push.offset + push.values.size() > used->push_constants.size())
         continue;
      dispatch.functions.CmdPushConstants(recorded.handle, push.layout, push.stages, push.offset, uint32_t(push.values.size()), used->push_constants.data() + push.offset);
      pushed = true;
   }
   return {};
}

std::string CallChanges::DisableBlends(const DeviceDispatch& dispatch, CommandBuffer& recorded)
{
   const CommandBuffer::State& state = recorded.state;
   const Tracking::Vulkan::Pipeline& game = *state.pipelines[0];
   // Shader objects have it dynamic
   if (game.handle == VK_NULL_HANDLE || std::ranges::contains(game.dynamic, VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT))
   {
      const std::vector<VkBool32> off(state.blend.targets.size(), VK_FALSE);
      if (off.empty() || !dispatch.functions.CmdSetColorBlendEnableEXT)
         return "blending can't be disabled: Luma didn't see the game set it";
      dispatch.functions.CmdSetColorBlendEnableEXT(recorded.handle, 0, uint32_t(off.size()), off.data());
      enables = true;
      return {};
   }
   const std::shared_ptr<const Shaders::Variants::Vulkan::Built>& bound = state.variants[0];
   const auto unblended = Shaders::Variants::Vulkan::GetUnblended(dispatch, game.handle, bound);
   if (!unblended)
      return std::format("blending can't be disabled: {}", unblended.error());
   if (*unblended == bound)
      return {};
   dispatch.functions.CmdBindPipeline(recorded.handle, VK_PIPELINE_BIND_POINT_GRAPHICS, (*unblended)->handle);
   pipeline = bound ? bound->handle : game.handle;
   return {};
}

std::string CallChanges::Apply(const DeviceDispatch& dispatch, CommandBuffer& recorded, bool is_compute, const Options& options, uint64_t generation)
{
   Hooks::Scope::Guard scope;
   *this = {}; // A callback can run the call more than once
   compute = is_compute;
   std::string problem = options.freeze_inputs ? Freeze(dispatch, recorded, generation) : std::string();
   if (options.disable_blends && !compute)
   {
      const std::string error = DisableBlends(dispatch, recorded);
      problem += (problem.empty() || error.empty() ? "" : "; ") + error;
   }
   return problem;
}

void CallChanges::Undo(const DeviceDispatch& dispatch, CommandBuffer& recorded)
{
   Hooks::Scope::Guard scope;
   const CommandBuffer::State& state = recorded.state;
   for (const uint32_t space : spaces)
   {
      const Tracking::Vulkan::BoundSet& set = state.sets[compute][space];
      dispatch.functions.CmdBindDescriptorSets(recorded.handle, GetBindPoint(compute), Tracking::Vulkan::GetSetLayout(state, GetBindPoint(compute), set), space, 1, &set.handle,
         uint32_t(set.dynamic_offsets.size()), set.dynamic_offsets.data());
   }
   for (const Tracking::Vulkan::ConstantPush& push : pushed ? std::span(state.pushes) : std::span<const Tracking::Vulkan::ConstantPush>())
      dispatch.functions.CmdPushConstants(recorded.handle, push.layout, push.stages, push.offset, uint32_t(push.values.size()), push.values.data());
   if (pipeline != VK_NULL_HANDLE)
      dispatch.functions.CmdBindPipeline(recorded.handle, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
   if (enables)
   {
      std::vector<VkBool32> values;
      for (const VkPipelineColorBlendAttachmentState& target : state.blend.targets)
         values.push_back(target.blendEnable);
      dispatch.functions.CmdSetColorBlendEnableEXT(recorded.handle, 0, uint32_t(values.size()), values.data());
   }
}

std::optional<BoundView> CallChanges::FindFrozen(const Readback::View& view) const
{
   const Input* input = frozen && view.kind == ViewKind::ShaderResource ? Find(*frozen, view.space, view.slot, 0) : nullptr;
   if (!input || !IsSampled(input->type) || !std::ranges::contains(spaces, view.space))
      return std::nullopt;
   return BoundView{.image = input->descriptor.image, .layout = input->descriptor.layout};
}

void OnExecuteFrozen(const std::shared_ptr<Recording>& primary, const std::shared_ptr<Recording>& secondary)
{
   std::scoped_lock lock(Internal::mutex);
   if (current && !current->submitted && current->recorder.lock() == secondary)
      current->recorder = primary;
}

void OnSubmitFrozen(const std::shared_ptr<Recording>& recording)
{
   std::scoped_lock lock(Internal::mutex);
   if (current && !current->submitted && current->recorder.lock() == recording)
      current->submitted = true;
}
} // namespace Vulkan

namespace Internal {
void ResetVulkanFrozenInputsLocked()
{
   Vulkan::current.reset();
}
} // namespace Internal
} // namespace DebugDraw
} // namespace Trace
} // namespace Luma
#endif
