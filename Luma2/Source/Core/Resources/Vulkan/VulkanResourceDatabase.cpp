#include "Resources/Vulkan/VulkanResourceDatabase.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <iterator>
#include <mutex>
#include <optional>
#include <ranges>
#include <utility>

#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Resources/DdsFile.hpp"
#include "Resources/ResourceAllocator.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/ResourceTagPolicy.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/TextureLoader.hpp"
#include "Resources/Vulkan/VulkanCBufferReadback.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanResourceAllocator.hpp"
#include "Shaders/ShaderDxvkBindings.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Shaders/Vulkan/VulkanShaderObjects.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma {
namespace Resources {
namespace Database {
namespace Vulkan {
namespace {
namespace Vk = Tracking::Vulkan;
using Allocator::Vulkan::REST_LAYOUT;
using Resources::Vulkan::CommandArena;
using Shaders::Spirv::Descriptor;
using OwnImage = std::shared_ptr<Allocator::Vulkan::Image>;
} // namespace

// A tag, on the command buffer that has it
struct RecordedTag
{
   uint32_t entry = 0;
   Image image; // Null when the copy couldn't be made
   std::shared_ptr<const Vk::Image> game; // The game's image it names without its object, to know that it still exists
   std::optional<FrameInfo> frame; // GetTaggedFrame's
   bool submitted = false; // With DeviceState::mutex
};

namespace {
struct Slot
{
   // GetTexture's or a file's, and what Copy tags fill
   OwnImage own;
   OwnImage copy;
   uint64_t own_used = 0; // DeviceState::frame
   uint64_t copy_used = 0;
   TagPolicy policy;
   // A Reference tag. Cleared at present, unless it's of a command buffer that wasn't submitted before it: the next frame's.
   Image tagged;
   std::weak_ptr<const RecordedTag> recorded; // The last tag, until its command buffer is recorded again
   std::shared_ptr<const Vk::Image> game; // RecordedTag's, of tagged
   Image submitted; // FindSubmitted's. Cleared at present.
   std::shared_ptr<const Vk::Image> submitted_game;
   bool reported = false; // Why it reads zero, logged once
   std::optional<Allocator::Vulkan::ImageDesc> refused; // GetTexture's last one if the device can't have it: not tried again

   const OwnImage& GetSelected() const { return policy.IsCopySelected() ? copy : own; }

   const OwnImage& UseSelected(uint64_t frame)
   {
      (policy.IsCopySelected() ? copy_used : own_used) = frame;
      return GetSelected();
   }
};

// A new image, whose contents wait for a queue
struct Upload
{
   OwnImage image;
   std::vector<std::byte> data; // Empty: zero
   bool cleared = false; // Zero on the GPU until its data gets there
   VkQueue reader = VK_NULL_HANDLE; // The queue that cleared it
   bool shared = false; // Another queue uses it too, and nothing orders that before the data, which goes to another image (ReplaceShared)
   uint32_t failures = 0;
   uint64_t retry_frame = 0; // Shaders::GetFrame()
};

struct Zero
{
   VkImageType type = VK_IMAGE_TYPE_2D;
   VkFormat format = VK_FORMAT_UNDEFINED;
   OwnImage image;
};

// Of the pool: idle when nothing else holds it
struct Transient
{
   OwnImage image;
   bool stale = false; // Goes once it's idle
};

// Contents on their way to the GPU. What it uses goes with it, once the GPU is done.
struct Batch
{
   std::shared_ptr<Resources::Vulkan::Owner> owner;
   VkQueue queue = VK_NULL_HANDLE;
   std::vector<Upload> uploads;
   std::vector<Allocator::Vulkan::MappedBuffer> staging; // Of each upload, none for zero or without memory for it
   std::vector<std::shared_ptr<const Batch>> after; // Of other queues: what `queue` runs from here on waits for them on the GPU
   VkCommandPool pool = VK_NULL_HANDLE;
   VkSemaphore done = VK_NULL_HANDLE; // A timeline one, at DONE then. Null on a device without them.
   VkFence fence = VK_NULL_HANDLE;
   bool submitted = false;

   static constexpr uint64_t DONE = 1;

   ~Batch()
   {
      const Hooks::Vulkan::DeviceFunctions& functions = owner->functions;
      Wait();
      functions.DestroyFence(owner->device, fence, nullptr);
      functions.DestroySemaphore(owner->device, done, nullptr);
      functions.DestroyCommandPool(owner->device, pool, nullptr);
   }

   bool IsMissing(size_t upload) const { return !uploads[upload].data.empty() && staging[upload].handle == VK_NULL_HANDLE; }

   bool IsDone() const { return owner->functions.GetFenceStatus(owner->device, fence) != VK_NOT_READY; } // Or the device is lost

   void Wait() const
   {
      if (submitted)
         owner->functions.WaitForFences(owner->device, 1, &fence, VK_TRUE, UINT64_MAX);
   }
};
} // namespace

struct DeviceState
{
   std::shared_ptr<Resources::Vulkan::Owner> owner;
   VkPhysicalDevice physical_device = VK_NULL_HANDLE;
   PFN_vkGetPhysicalDeviceImageFormatProperties get_format_properties = nullptr;

   std::mutex mutex; // Before `uploads_mutex` and the owner's
   std::vector<Slot> slots; // By entry
   uint64_t frame = 0; // Of ClearFrameTags
   std::vector<Zero> zeros;
   std::vector<Transient> transients;
   std::vector<Allocator::Vulkan::ImageDesc> refused_transients; // Those the device can't have: not tried again until an invalidation
   bool destroyed = false;
   std::atomic<uint64_t> generation = 1; // Changes with what the entries are
   std::atomic<bool> has_tags = false; // There was one: the submissions look for them

   std::mutex submit_mutex; // Of `batches`. Before `uploads_mutex` and the queue's. Never held while the GPU works.
   std::vector<std::shared_ptr<const Batch>> batches; // The GPU may not be done with them
   std::mutex uploads_mutex;
   std::vector<Upload> uploads;
   std::atomic<bool> has_uploads = false; // Or batches

   std::mutex arenas_mutex; // Before the owner's
   std::vector<std::unique_ptr<CommandArena>> arenas; // For the next command buffers
   bool arenas_closed = false;
};

namespace {
VkImageViewType GetViewType(const Allocator::Vulkan::ImageDesc& desc)
{
   const bool arrayed = desc.layers > (desc.cube ? 6u : 1u);
   switch (desc.type)
   {
   case VK_IMAGE_TYPE_1D: return arrayed ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
   case VK_IMAGE_TYPE_3D: return VK_IMAGE_VIEW_TYPE_3D;
   default:
      if (desc.cube)
         return arrayed ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
      return arrayed ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
   }
}

// What shaders read of a format with depth: its depth
VkImageAspectFlags GetReadAspect(VkImageAspectFlags aspects)
{
   return (aspects & VK_IMAGE_ASPECT_DEPTH_BIT) ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : aspects;
}

Image ToImage(const OwnImage& own)
{
   if (!own)
      return {};
   const Allocator::Vulkan::ImageDesc& desc = own->GetDesc();
   VkImageSubresourceRange read = own->GetRange();
   read.aspectMask = GetReadAspect(read.aspectMask);
   return {.image = own->GetHandle(),
      .view = own->GetView({GetViewType(desc), desc.format, read}),
      .format = desc.format,
      .type = desc.type,
      .extent = desc.extent,
      .range = own->GetRange(),
      .usage = desc.GetUsage(),
      .cube = desc.cube,
      .layout = REST_LAYOUT,
      .object = own};
}

template <typename Result>
Result WithImage(const Image& image)
{
   Result result;
   static_cast<Image&>(result) = image;
   return result;
}

Image ToImage(const Vk::ImageView* view, VkImageLayout layout)
{
   if (!view || !view->image)
      return {};
   const Vk::Image& image = *view->image;
   return {.image = image.handle,
      .view = view->handle,
      .format = view->format,
      .type = image.type,
      .extent = image.extent,
      .range = view->range,
      .samples = image.samples,
      .usage = image.usage,
      .cube = (image.flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) != 0,
      .layout = layout};
}

struct Recorded
{
   const DeviceDispatch* dispatch = nullptr;
   Vk::CommandBuffer* command_buffer = nullptr;

   explicit operator bool() const { return command_buffer != nullptr; }
};

Recorded Find(VkCommandBuffer command_buffer)
{
   const DeviceDispatch* dispatch = command_buffer ? Hooks::Vulkan::FindDeviceCached(command_buffer) : nullptr;
   return {dispatch, dispatch && dispatch->objects ? Vk::FindCommandBuffer(*dispatch, command_buffer) : nullptr};
}

// In the layout it has now: a pass of Luma's that left the game's found it in its last subpass' or attachment layout
Image ToBoundImage(const Recorded& recorded, const Vk::ImageView* view, VkImageLayout layout)
{
   if (!recorded || !view || !view->image)
      return {};
   return ToImage(view, Vk::FindSuspendedLayout(recorded.command_buffer->state, view->image->handle, view->range).value_or(layout));
}

std::optional<Vk::Descriptor> FindDescriptor(const Recorded& recorded, ShaderStage stage, uint32_t set, uint32_t binding, uint32_t element)
{
   return recorded ? FindBoundDescriptor(*recorded.dispatch, *recorded.command_buffer, stage, set, binding, element) : std::nullopt;
}

// With the state locked. Null, with a log, if the device can't have it.
OwnImage CreateImage(DeviceState& state, const Allocator::Vulkan::ImageDesc& desc, std::vector<std::byte> data)
{
   VkImageFormatProperties properties = {};
   const VkImageUsageFlags usage = desc.GetUsage();
   if (state.get_format_properties &&
      (state.get_format_properties(state.physical_device, desc.format, desc.type, VK_IMAGE_TILING_OPTIMAL, usage, desc.cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
          &properties) != VK_SUCCESS ||
         desc.extent.width > properties.maxExtent.width || desc.extent.height > properties.maxExtent.height || desc.extent.depth > properties.maxExtent.depth ||
         desc.mips > properties.maxMipLevels || desc.layers > properties.maxArrayLayers))
   {
      Log::Error("Vulkan: the device can't have Luma's texture \"{}\" ({}x{}x{}, VkFormat {}, usage 0x{:X})", desc.name, desc.extent.width, desc.extent.height,
         desc.extent.depth, uint32_t(desc.format), usage);
      return nullptr;
   }
   OwnImage image = Allocator::Vulkan::Create(state.owner, desc);
   if (!image)
      return nullptr;
   std::scoped_lock lock(state.uploads_mutex);
   state.uploads.push_back({image, std::move(data)});
   state.has_uploads.store(true, std::memory_order_release);
   return image;
}

// With the state locked
void DropIdleStale(DeviceState& state)
{
   std::erase_if(state.transients, [](const Transient& transient) { return transient.stale && transient.image.use_count() == 1; });
}

void LoadFile(DeviceState& state, uint32_t index)
{
   const Entry& entry = Get(index);
   std::expected<Textures::DdsFile, std::string> file = Textures::ReadDds(Textures::Find(index));
   if (!file)
   {
      Log::Error("Resources: texture \"{}\" ({}) couldn't be loaded on Vulkan: {}", entry.name, entry.file, file.error());
      return;
   }
   using enum Textures::DdsFile::Dimension;
   state.slots[index].own = CreateImage(state,
      {.name = entry.name,
         .type = file->dimension == _1D ? VK_IMAGE_TYPE_1D : (file->dimension == _3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D),
         .format = Utils::Format::Vulkan::FromDXGI(file->format),
         .extent = {file->width, file->height, file->depth},
         .mips = file->mips,
         .layers = file->layers,
         .cube = file->cube},
      std::move(file->data));
}

// Of an entry's own texture or tag
struct Entries
{
   DeviceState& state;
   std::unique_lock<std::mutex> lock;
   Slot& slot;
   uint32_t index;
};

std::optional<Entries> FindEntry(const DeviceDispatch* dispatch, uint64_t name_hash)
{
   const std::optional<uint32_t> index = dispatch && dispatch->textures ? Database::Find(name_hash) : std::nullopt;
   if (!index || !IsTexture(Get(*index).kind))
      return std::nullopt;
   DeviceState& state = *dispatch->textures;
   std::unique_lock lock(state.mutex);
   if (state.destroyed)
      return std::nullopt;
   return Entries{state, std::move(lock), state.slots[*index], *index};
}

void LogRefusal(Slot& slot, uint32_t index, std::string_view reason)
{
   if (!std::exchange(slot.reported, true))
      Log::Warning("Vulkan: \"{}\" can't be given to Luma's shaders, {}", Get(index).name, reason);
}

bool IsAlive(const DeviceDispatch& dispatch, const std::shared_ptr<const Vk::Image>& game)
{
   return !game || dispatch.objects->images.Find(game->handle) == game;
}

VkImageMemoryBarrier MakeBarrier(VkImage image, const VkImageSubresourceRange& range, VkImageLayout from, VkImageLayout to)
{
   return {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
      .oldLayout = from,
      .newLayout = to,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = image,
      .subresourceRange = range};
}

void AddBarriers(const Hooks::Vulkan::DeviceFunctions& functions, VkCommandBuffer command_buffer, std::span<const VkImageMemoryBarrier> barriers)
{
   functions.CmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, uint32_t(barriers.size()),
      barriers.data());
}

// The image as it is now in the entry's own texture. The error says why it can't be.
std::expected<void, std::string> CopyTag(const Recorded& recorded, uint64_t name_hash, const Image& image)
{
   if (image.type != VK_IMAGE_TYPE_2D || image.samples != VK_SAMPLE_COUNT_1_BIT)
      return std::unexpected("it isn't 2D, or it has samples");
   if (!(image.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
      return std::unexpected("the game's image can't be copied from");
   if (image.layout == VK_IMAGE_LAYOUT_UNDEFINED)
      return std::unexpected("the layout of the game's image isn't known");
   // Those the layout is of. The others stay as they are, and zero in the copy: shaders read the depth of one.
   const VkImageAspectFlags aspects = Vk::GetMovedAspects(image.format, image.layout, VK_IMAGE_ASPECT_DEPTH_BIT);
   if (image.layout == VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL || image.layout == VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL)
      return std::unexpected("the layout of its depth isn't known, only the stencil's");
   if (std::string error = Vk::GetSuspendError(*recorded.command_buffer); !error.empty())
      return std::unexpected(std::format("the game's render pass can't be left: {}", error));
   const VkExtent3D size = image.GetSize();
   OwnImage copy;
   {
      const std::optional<Entries> entry = FindEntry(recorded.dispatch, name_hash);
      if (!entry)
         return std::unexpected("it isn't registered");
      const Allocator::Vulkan::ImageDesc desc = {.name = Get(entry->index).name, .format = image.format, .extent = {size.width, size.height, 1}};
      if (!entry->slot.copy || !Allocator::Vulkan::Fits(entry->slot.copy->GetDesc(), desc))
         entry->slot.copy = CreateImage(entry->state, desc, {});
      entry->slot.copy_used = entry->state.frame;
      copy = entry->slot.copy;
   }
   if (!copy)
      return std::unexpected("its texture couldn't be made");
   Reference(recorded.command_buffer->handle, copy);
   Hooks::Scope::Guard scope;
   Vk::Suspend(*recorded.dispatch, *recorded.command_buffer);
   const Hooks::Vulkan::DeviceFunctions& functions = recorded.dispatch->functions;
   const VkCommandBuffer handle = recorded.command_buffer->handle;
   const VkImageSubresourceRange to_range = copy->GetRange();
   const VkImageSubresourceRange from_range = {aspects, image.range.baseMipLevel, 1, image.range.baseArrayLayer, 1};
   const std::array to_copy = {MakeBarrier(image.image, from_range, image.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
      MakeBarrier(copy->GetHandle(), to_range, REST_LAYOUT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)};
   AddBarriers(functions, handle, to_copy);
   const VkImageCopy region = {.srcSubresource = {from_range.aspectMask, from_range.baseMipLevel, from_range.baseArrayLayer, 1},
      .dstSubresource = {aspects, 0, 0, 1},
      .extent = {size.width, size.height, 1}};
   functions.CmdCopyImage(handle, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy->GetHandle(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
   const std::array back = {MakeBarrier(image.image, from_range, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image.layout),
      MakeBarrier(copy->GetHandle(), to_range, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, REST_LAYOUT)};
   AddBarriers(functions, handle, back);
   return {};
}

// ---- Contents ----

void RecordContents(const Hooks::Vulkan::DeviceFunctions& functions, VkCommandBuffer command_buffer, const Upload& upload, VkBuffer staging)
{
   const Allocator::Vulkan::ImageDesc& desc = upload.image->GetDesc();
   const VkImage image = upload.image->GetHandle();
   const VkImageSubresourceRange range = upload.image->GetRange();
   const VkImageMemoryBarrier begin = MakeBarrier(image, range, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   AddBarriers(functions, command_buffer, {&begin, 1});
   if (staging != VK_NULL_HANDLE)
   {
      std::vector<VkBufferImageCopy> regions;
      VkDeviceSize offset = 0;
      for (uint32_t layer = 0; layer < desc.layers; layer++)
      {
         for (uint32_t mip = 0; mip < desc.mips; mip++)
         {
            regions.push_back({.bufferOffset = offset,
               .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1},
               .imageExtent = {std::max(desc.extent.width >> mip, 1u), std::max(desc.extent.height >> mip, 1u), std::max(desc.extent.depth >> mip, 1u)}});
            offset += Textures::GetMipSize(Utils::Format::Vulkan::ToDXGI(desc.format), desc.extent.width, desc.extent.height, desc.extent.depth, mip);
         }
      }
      functions.CmdCopyBufferToImage(command_buffer, staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()), regions.data());
   }
   else if (range.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT)
   {
      const VkClearColorValue zero = {};
      functions.CmdClearColorImage(command_buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
   }
   else
   {
      const VkClearDepthStencilValue zero = {};
      functions.CmdClearDepthStencilImage(command_buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
   }
   const VkImageMemoryBarrier end = MakeBarrier(image, range, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, REST_LAYOUT);
   AddBarriers(functions, command_buffer, {&end, 1});
}

// An upload there is no memory for is zero, unless it was before
VkResult Submit(const DeviceDispatch& dispatch, Batch& batch, uint32_t family)
{
   const Resources::Vulkan::Owner& owner = *batch.owner;
   const Hooks::Vulkan::DeviceFunctions& functions = owner.functions;
   batch.staging.resize(batch.uploads.size());
   const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkResult result = functions.CreateFence(owner.device, &fence_info, nullptr, &batch.fence);
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   if (result == VK_SUCCESS && !batch.uploads.empty())
   {
      const VkCommandPoolCreateInfo pool_info = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, .queueFamilyIndex = family};
      result = functions.CreateCommandPool(owner.device, &pool_info, nullptr, &batch.pool);
      if (result == VK_SUCCESS)
      {
         const VkCommandBufferAllocateInfo info = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = batch.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
         result = functions.AllocateCommandBuffers(owner.device, &info, &command_buffer);
      }
      if (result == VK_SUCCESS && owner.creation.Has(Hooks::Vulkan::UpscalerFeature::TimelineSemaphore))
      {
         const VkSemaphoreTypeCreateInfo type = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
         const VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
         result = functions.CreateSemaphore(owner.device, &info, nullptr, &batch.done);
      }
   }
   if (result != VK_SUCCESS)
      return result;
   if (command_buffer != VK_NULL_HANDLE)
   {
      const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
      functions.BeginCommandBuffer(command_buffer, &begin);
      for (size_t i = 0; i < batch.uploads.size(); i++)
      {
         const Upload& upload = batch.uploads[i];
         if (!upload.data.empty())
         {
            if (std::expected<Allocator::Vulkan::MappedBuffer, VkResult> staging =
                   Allocator::Vulkan::CreateMappedBuffer(batch.owner, upload.data.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT))
            {
               std::memcpy(staging->data, upload.data.data(), upload.data.size());
               batch.staging[i] = std::move(*staging);
            }
         }
         if (!batch.IsMissing(i) || !upload.cleared)
            RecordContents(functions, command_buffer, upload, batch.staging[i].handle);
      }
      result = functions.EndCommandBuffer(command_buffer);
      if (result != VK_SUCCESS)
         return result;
   }
   std::vector<VkSemaphore> waits;
   for (const std::shared_ptr<const Batch>& other : batch.after)
      waits.push_back(other->done);
   const std::vector<uint64_t> values(waits.size(), Batch::DONE);
   const std::vector<VkPipelineStageFlags> stages(waits.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
   const uint32_t signals = batch.done != VK_NULL_HANDLE ? 1 : 0;
   const VkTimelineSemaphoreSubmitInfo timeline = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
      .waitSemaphoreValueCount = uint32_t(values.size()),
      .pWaitSemaphoreValues = values.data(),
      .signalSemaphoreValueCount = signals,
      .pSignalSemaphoreValues = &Batch::DONE};
   const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .pNext = signals != 0 || !waits.empty() ? &timeline : nullptr,
      .waitSemaphoreCount = uint32_t(waits.size()),
      .pWaitSemaphores = waits.data(),
      .pWaitDstStageMask = stages.data(),
      .commandBufferCount = command_buffer != VK_NULL_HANDLE ? 1u : 0u,
      .pCommandBuffers = &command_buffer,
      .signalSemaphoreCount = signals,
      .pSignalSemaphores = &batch.done};
   const Hooks::Vulkan::QueueCall call(dispatch, batch.queue);
   result = dispatch.functions.QueueSubmit(batch.queue, 1, &submit, batch.fence);
   batch.submitted = result == VK_SUCCESS;
   return result;
}

// Right away the next frame, then more and more seldom
uint64_t GetRetryFrame(uint64_t frame, uint32_t failures)
{
   constexpr uint32_t MAX_DOUBLINGS = 8;
   return frame + (uint64_t(1) << std::min(failures, MAX_DOUBLINGS));
}

// What `batch` couldn't upload, for a later one
std::vector<Upload> TakeFailed(Batch& batch, VkResult result, uint64_t frame)
{
   constexpr VkImageUsageFlags WRITTEN = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
   std::vector<Upload> failed;
   uint32_t first_failures = 0;
   for (size_t i = 0; i < batch.uploads.size(); i++)
   {
      Upload& upload = batch.uploads[i];
      const Allocator::Vulkan::ImageDesc& desc = upload.image->GetDesc();
      const size_t size = upload.data.size();
      if (result == VK_SUCCESS && !batch.IsMissing(i))
      {
         if (upload.failures > 0)
            Log::Info("Vulkan: the contents of Luma's texture \"{}\" are uploaded now", desc.name);
         continue;
      }
      if (result == VK_SUCCESS)
      {
         upload.cleared = true;
         upload.reader = batch.queue;
         if (desc.usage & WRITTEN)
         {
            Log::Error("Vulkan: there's no memory to upload the {} bytes of Luma's texture \"{}\": it starts at zero", size, desc.name);
            continue; // Later, they'd come over what was drawn there
         }
         if (upload.failures == 0)
            Log::Warning("Vulkan: there's no memory to upload the {} bytes of Luma's texture \"{}\": it's zero until there is", size, desc.name);
      }
      else if (upload.failures == 0)
         first_failures++;
      // The batch keeps the image, which it may have cleared
      failed.push_back({.image = upload.image,
         .data = std::move(upload.data),
         .cleared = upload.cleared,
         .reader = upload.reader,
         .failures = upload.failures + 1,
         .retry_frame = GetRetryFrame(frame, upload.failures)});
   }
   if (first_failures > 0)
      Log::Warning("Vulkan: the contents of {} textures of Luma's couldn't be uploaded ({}), trying again later", first_failures, int32_t(result));
   return failed;
}

VkQueueFlags GetQueueFlags(const DeviceDispatch& dispatch, uint32_t family)
{
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   const std::vector<VkQueueFamilyProperties> families = instance ? instance->GetQueueFamilies(dispatch.physical_device) : std::vector<VkQueueFamilyProperties>();
   return family < families.size() ? families[family].queueFlags : 0;
}

bool HasUploads(const DeviceDispatch& dispatch)
{
   return dispatch.textures && dispatch.textures->has_uploads.load(std::memory_order_acquire);
}

// Gives another image to the entries whose zeroed one several queues use. What already has that one keeps it, at zero.
void ReplaceShared(DeviceState& state, uint64_t frame)
{
   const auto is_due = [&](const Upload& upload) { return upload.shared && upload.retry_frame <= frame; };
   {
      std::scoped_lock lock(state.uploads_mutex);
      if (std::ranges::none_of(state.uploads, is_due))
         return;
   }
   std::scoped_lock lock(state.mutex, state.uploads_mutex);
   std::erase_if(state.uploads, [&](Upload& upload) {
      if (!is_due(upload))
         return false;
      const auto slot = std::ranges::find(state.slots, upload.image, &Slot::own);
      if (slot == state.slots.end())
      {
         if (upload.image.use_count() > 1)
            Log::Error("Vulkan: Luma's texture \"{}\" stays at zero: several queues use it, and it's no entry's", upload.image->GetDesc().name);
         return true;
      }
      OwnImage image = Allocator::Vulkan::Create(state.owner, upload.image->GetDesc());
      if (!image)
      {
         upload.retry_frame = GetRetryFrame(frame, upload.failures++);
         return false;
      }
      slot->own = image;
      upload.image = std::move(image);
      upload.cleared = upload.shared = false;
      state.generation.fetch_add(1, std::memory_order_release);
      return false;
   });
}

// What the next submission to `queue` uses of Luma's exists before it
void PutContents(const DeviceDispatch& dispatch, VkQueue queue, std::span<const void* const> used)
{
   DeviceState& state = *dispatch.textures;
   const uint32_t family = Hooks::Vulkan::FindQueueFamily(queue);
   const VkQueueFlags flags = GetQueueFlags(dispatch, family);
   const uint64_t frame = Shaders::GetFrame();
   const auto is_used = [&](const Upload& upload) { return std::ranges::contains(used, static_cast<const void*>(upload.image.get())); };
   const auto stays = [&](const Upload& upload) {
      if (upload.retry_frame > frame || upload.shared)
         return true;
      if (flags & VK_QUEUE_GRAPHICS_BIT)
         return false;
      // Another queue gets no more than it needs, which could be stuck there behind work that waits for the graphics queue's. It can't clear depth.
      return !(flags & VK_QUEUE_COMPUTE_BIT) || !(upload.image->GetRange().aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) || !is_used(upload);
   };
   Hooks::Scope::Guard scope;
   ReplaceShared(state, frame);
   std::vector<std::shared_ptr<const Batch>> done, waits;
   {
      std::scoped_lock submit_lock(state.submit_mutex);
      const auto finished = std::ranges::stable_partition(state.batches, [](const std::shared_ptr<const Batch>& batch) { return !batch->IsDone(); });
      done.assign(finished.begin(), finished.end());
      state.batches.erase(finished.begin(), finished.end());

      auto batch = std::make_shared<Batch>();
      batch->owner = state.owner;
      batch->queue = queue;
      // This queue runs what it was given in order. Nothing orders it after the others' uploads, though. Never a wait of the CPU's where the
      // game can submit work before what it waits for: this submission may be just that.
      for (const std::shared_ptr<const Batch>& other : state.batches)
      {
         const auto is_after = [&](const std::shared_ptr<const Batch>& earlier) { return earlier->queue == queue && std::ranges::contains(earlier->after, other); };
         if (other->queue == queue || std::ranges::none_of(other->uploads, is_used) || std::ranges::any_of(state.batches, is_after))
            continue;
         if (other->done != VK_NULL_HANDLE)
            batch->after.push_back(other);
         else
            waits.push_back(other);
      }
      {
         std::scoped_lock lock(state.uploads_mutex);
         std::erase_if(state.uploads, [](const Upload& upload) { return upload.image.use_count() == 1; }); // Nothing can use it any more
         for (Upload& upload : state.uploads)
            upload.shared |= upload.cleared && upload.reader != queue && (is_used(upload) || upload.retry_frame <= frame);
         const auto ready = std::ranges::stable_partition(state.uploads, stays);
         batch->uploads.assign(std::make_move_iterator(ready.begin()), std::make_move_iterator(ready.end()));
         state.uploads.erase(ready.begin(), ready.end());
      }
      std::vector<Upload> failed;
      if (!batch->uploads.empty() || !batch->after.empty())
      {
         const VkResult result = Submit(dispatch, *batch, family);
         failed = TakeFailed(*batch, result, frame);
         if (result == VK_SUCCESS)
            state.batches.push_back(std::move(batch));
      }
      std::scoped_lock lock(state.uploads_mutex);
      state.uploads.append_range(failed | std::views::as_rvalue);
      state.has_uploads.store(!state.uploads.empty() || !state.batches.empty(), std::memory_order_release);
   }
   for (const std::shared_ptr<const Batch>& batch : waits)
      batch->Wait();
}

// Of a view DescribeView described
std::expected<VkImageView, std::string> MakeView(CommandArena& arena, const Image& image, const Descriptor& descriptor, const LumaCBuffers::Vulkan::TextureBinding& described)
{
   VkImageViewCreateInfo info = described.info;
   const VkImageViewUsageCreateInfo usage = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = described.usage};
   info.pNext = described.usage ? &usage : nullptr;
   const VkImageView created = image.object ? image.object->GetView({.type = info.viewType, .format = info.format, .range = info.subresourceRange, .opaque = info.components.a == VK_COMPONENT_SWIZZLE_ONE}) : arena.CreateView(info);
   if (created == VK_NULL_HANDLE)
      return std::unexpected(std::format("it can't be \"{}\" of the shader: the driver refused the view", descriptor.name));
   return created;
}
} // namespace

VkExtent3D Image::GetSize() const
{
   return {std::max(extent.width >> range.baseMipLevel, 1u), std::max(extent.height >> range.baseMipLevel, 1u), std::max(extent.depth >> range.baseMipLevel, 1u)};
}

// ---- Device ----

bool IsNeeded()
{
   for (uint32_t index = 0; index < GetCount(); index++)
   {
      const Entry& entry = Get(index);
      if (entry.kind == Kind::Texture || (entry.kind == Kind::RuntimeTexture && entry.owner == Owner::Game))
         return true;
   }
   return false;
}

void OnCreateDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->objects)
      return;
   auto state = std::make_shared<DeviceState>();
   state->owner = std::make_shared<Resources::Vulkan::Owner>(*dispatch);
   state->physical_device = dispatch->physical_device;
   if (const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch->physical_device))
      state->get_format_properties = instance->get_physical_device_image_format_properties;
   state->slots.resize(GetCount());
   for (uint32_t index = 0; index < GetCount(); index++)
   {
      if (Get(index).kind == Kind::Texture)
         LoadFile(*state, index);
   }
   dispatch->textures = std::move(state);
}

void OnDestroyDevice(const DeviceDispatch& dispatch)
{
   if (!dispatch.textures)
      return;
   DeviceState& state = *dispatch.textures;
   std::vector<Slot> slots;
   std::vector<Zero> zeros;
   std::vector<Transient> transients;
   std::vector<std::unique_ptr<CommandArena>> arenas;
   std::vector<std::shared_ptr<const Batch>> batches;
   std::vector<Upload> uploads;
   {
      std::scoped_lock lock(state.mutex);
      state.destroyed = true;
      slots.swap(state.slots);
      zeros.swap(state.zeros);
      transients.swap(state.transients);
   }
   {
      std::scoped_lock submit_lock(state.submit_mutex);
      std::scoped_lock lock(state.uploads_mutex);
      batches.swap(state.batches);
      uploads.swap(state.uploads);
      state.has_uploads = false;
   }
   {
      std::scoped_lock lock(state.arenas_mutex);
      state.arenas_closed = true;
      arenas.swap(state.arenas);
   }
   batches.clear();
   uploads.clear();
   arenas.clear();
   slots.clear();
   zeros.clear();
   transients.clear();
   // What the game's module still holds
   state.owner->ReleaseAll();
}

CommandArena* GetArena(const DeviceDispatch& dispatch, Tracking::Vulkan::CommandBuffer& command_buffer)
{
   if (command_buffer.arena || !dispatch.textures)
      return command_buffer.arena.get();
   const std::shared_ptr<DeviceState>& state = dispatch.textures;
   std::unique_ptr<CommandArena> arena;
   {
      std::scoped_lock lock(state->arenas_mutex);
      if (state->arenas_closed)
         return nullptr;
      if (!state->arenas.empty())
      {
         arena = std::move(state->arenas.back());
         state->arenas.pop_back();
      }
   }
   if (!arena)
      arena = std::make_unique<CommandArena>(state->owner);
   command_buffer.arena = std::shared_ptr<CommandArena>(arena.release(), [state = std::weak_ptr(state)](CommandArena* used) {
      std::unique_ptr<CommandArena> released(used);
      const std::shared_ptr<DeviceState> device = state.lock();
      if (!device)
         return;
      std::scoped_lock lock(device->arenas_mutex);
      if (device->arenas_closed)
         return;
      released->Reset();
      device->arenas.push_back(std::move(released));
   });
   return command_buffer.arena.get();
}

const std::shared_ptr<Resources::Vulkan::Owner>& GetOwner(const DeviceDispatch& dispatch)
{
   return dispatch.textures->owner;
}

Image CreateTexture(const DeviceDispatch& dispatch, const Allocator::Vulkan::ImageDesc& desc, std::vector<std::byte> data)
{
   DeviceState& state = *dispatch.textures;
   std::scoped_lock lock(state.mutex);
   return state.destroyed ? Image() : ToImage(CreateImage(state, desc, std::move(data)));
}

// ---- Views and bindings ----

Image FindResource(const DeviceDispatch& dispatch, const Tracking::Vulkan::CommandBuffer& command_buffer, uint64_t name_hash)
{
   Image image = Database::FindResource(dispatch.device, name_hash);
   if (image && !image.object)
      image.layout = Vk::FindLayout(*dispatch.objects, command_buffer.state, image.image, image.range).value_or(image.layout);
   return image;
}

bool IsReadable(VkImageLayout layout)
{
   switch (layout)
   {
   case VK_IMAGE_LAYOUT_GENERAL:
   case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
   case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
   case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
   case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL:
   case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL: return true;
   default: return false;
   }
}

std::expected<LumaCBuffers::Vulkan::TextureBinding, std::string> DescribeView(const Image& image, const Descriptor& descriptor)
{
   using enum Descriptor::Dimension;
   const bool storage = descriptor.kind == Descriptor::Kind::StorageImage;
   const auto fail = [&](std::string_view reason) { return std::unexpected(std::format("it can't be \"{}\" of the shader: {}", descriptor.name, reason)); };
   if (!(image.usage & (storage ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT)))
      return fail(storage ? "it wasn't created to be written by shaders" : "it wasn't created to be read by shaders");
   if (descriptor.multisampled != (image.samples != VK_SAMPLE_COUNT_1_BIT))
      return fail("one of the two has samples");
   using Numeric = Descriptor::Numeric;
   const Numeric numeric =
      Utils::Format::Vulkan::IsUint(image.format) ? Numeric::Uint : (Utils::Format::Vulkan::IsSint(image.format) ? Numeric::Int : Numeric::Float);
   if (numeric != descriptor.numeric)
      return fail("one of the two is of integers");
   Allocator::Vulkan::ViewDesc view = {.format = image.format, .range = image.range};
   view.range.aspectMask = GetReadAspect(view.range.aspectMask);
   VkImageType type = VK_IMAGE_TYPE_2D;
   uint32_t layers = descriptor.arrayed ? image.range.layerCount : 1;
   switch (descriptor.dimension)
   {
   case _1D:
      type = VK_IMAGE_TYPE_1D;
      view.type = descriptor.arrayed ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
      break;
   case _2D: view.type = descriptor.arrayed ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D; break;
   case _3D:
      type = VK_IMAGE_TYPE_3D;
      view.type = VK_IMAGE_VIEW_TYPE_3D;
      break;
   case Cube:
      view.type = descriptor.arrayed ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
      layers = descriptor.arrayed ? image.range.layerCount / 6 * 6 : 6;
      if (!image.cube || image.range.layerCount < 6)
         return fail("it isn't a cube");
      break;
   case Other: return fail("the shader's kind of image isn't supported");
   }
   if (image.type != type)
      return fail("they have other dimensions");
   view.range.layerCount = layers;
   if (storage)
      view.range.levelCount = 1;
   // The game has the image's sRGB view only as that of a sampled image too: shaders can't write sRGB
   const bool is_limited = !image.object && !storage && (image.usage & VK_IMAGE_USAGE_STORAGE_BIT) && Utils::Format::Vulkan::IsSrgb(image.format);
   return LumaCBuffers::Vulkan::TextureBinding{.binding = descriptor.slot,
      .layout = image.layout,
      .info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image.image, .viewType = view.type, .format = view.format, .components = {.a = image.opaque && !storage ? VK_COMPONENT_SWIZZLE_ONE : VK_COMPONENT_SWIZZLE_IDENTITY}, .subresourceRange = view.range},
      .usage = is_limited ? VkImageUsageFlags(VK_IMAGE_USAGE_SAMPLED_BIT) : 0};
}

std::expected<VkImageView, std::string> GetView(CommandArena& arena, const Image& image, const Descriptor& descriptor)
{
   return DescribeView(image, descriptor).and_then([&](const LumaCBuffers::Vulkan::TextureBinding& described) { return MakeView(arena, image, descriptor, described); });
}

Image GetZero(const DeviceDispatch& dispatch, const Descriptor& descriptor)
{
   if (!dispatch.textures || descriptor.multisampled)
      return {};
   using enum Descriptor::Dimension;
   const VkImageType type = descriptor.dimension == _1D ? VK_IMAGE_TYPE_1D : (descriptor.dimension == _3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D);
   const VkFormat format = descriptor.numeric == Descriptor::Numeric::Float ? VK_FORMAT_R8G8B8A8_UNORM
                                                                            : (descriptor.numeric == Descriptor::Numeric::Uint ? VK_FORMAT_R8G8B8A8_UINT : VK_FORMAT_R8G8B8A8_SINT);
   DeviceState& state = *dispatch.textures;
   std::scoped_lock lock(state.mutex);
   if (state.destroyed)
      return {};
   auto found = std::ranges::find_if(state.zeros, [&](const Zero& zero) { return zero.type == type && zero.format == format; });
   if (found == state.zeros.end())
   {
      const bool is_2d = type == VK_IMAGE_TYPE_2D;
      state.zeros.push_back({type, format, CreateImage(state, {.name = "zero", .type = type, .format = format, .layers = is_2d ? 6u : 1u, .cube = is_2d}, {})});
      found = std::prev(state.zeros.end());
   }
   return ToImage(found->image);
}

std::expected<LumaCBuffers::Vulkan::TextureBinding, std::string> GetTextureBinding(const DeviceDispatch& dispatch, Tracking::Vulkan::CommandBuffer& command_buffer,
   uint32_t entry, const Descriptor& descriptor, bool in_heap)
{
   CommandArena* arena = GetArena(dispatch, command_buffer);
   if (!arena)
      return std::unexpected("Luma's textures aren't available on this device");
   const auto bind = [&](const Image& image) {
      std::expected<LumaCBuffers::Vulkan::TextureBinding, std::string> binding = DescribeView(image, descriptor);
      if (in_heap || !binding)
         return binding;
      const std::expected<VkImageView, std::string> view = MakeView(*arena, image, descriptor, *binding);
      if (!view)
         return binding = std::unexpected(view.error());
      binding->view = *view;
      return binding;
   };
   Image image;
   {
      DeviceState& state = *dispatch.textures;
      std::scoped_lock lock(state.mutex);
      if (state.destroyed)
         return std::unexpected("the device is gone");
      Slot& slot = state.slots[entry];
      if (slot.tagged && IsAlive(dispatch, slot.game))
      {
         image = slot.tagged;
         if (!image.object)
            image.layout = Vk::FindLayout(*dispatch.objects, command_buffer.state, image.image, image.range).value_or(image.layout);
         if (!IsReadable(image.layout))
         {
            LogRefusal(slot, entry, std::format("the game has it in a layout they can't read there (VkImageLayout {}): it reads zero. Tag a copy instead.", uint32_t(image.layout)));
            image = {};
         }
      }
      else if (!slot.tagged && slot.policy.HasOwn())
         image = ToImage(slot.UseSelected(state.frame));
      if (!image && Get(entry).kind == Kind::Texture)
         return std::unexpected(std::format("texture \"{}\" isn't loaded", Get(entry).name));
      if (image)
      {
         if (std::expected<LumaCBuffers::Vulkan::TextureBinding, std::string> binding = bind(image))
         {
            if (image.object)
               Reference(command_buffer.handle, image.object);
            return binding;
         }
         else
            LogRefusal(slot, entry, binding.error() + ": it reads zero");
      }
   }
   image = GetZero(dispatch, descriptor);
   if (!image)
      return std::unexpected("a texture of zero couldn't be made");
   std::expected<LumaCBuffers::Vulkan::TextureBinding, std::string> binding = bind(image);
   if (binding)
      Reference(command_buffer.handle, image.object);
   return binding;
}

// ---- The game's calls ----

namespace {
// Of a replaced shader's calls, each reason once
void LogRefusedCall(const std::string& reason)
{
   constexpr size_t MAX_REASONS = 16;
   static std::mutex mutex;
   static std::vector<std::string> logged;
   std::scoped_lock lock(mutex);
   if (logged.size() >= MAX_REASONS || std::ranges::contains(logged, reason))
      return;
   logged.push_back(reason);
   Log::Error("Vulkan: a replaced shader's draws run the game's, {}", reason);
}

// Makes `bound` for the variant: its set, what to push or its descriptors in the heaps
std::expected<void, std::string> MakeTextures(const DeviceDispatch& dispatch, Vk::CommandBuffer& command_buffer, const Shaders::Variants::Vulkan::Built& variant,
   const LumaCBuffers::Vulkan::Set& cbuffers, Vk::TextureSet& bound)
{
   using LumaCBuffers::Vulkan::Model;
   std::vector<LumaCBuffers::Vulkan::TextureBinding> textures;
   for (const auto& [entry, descriptor] : variant.textures)
   {
      const std::expected<LumaCBuffers::Vulkan::TextureBinding, std::string> texture =
         GetTextureBinding(dispatch, command_buffer, entry, descriptor, variant.model == Model::Heaps);
      if (!texture)
         return std::unexpected(texture.error());
      textures.push_back(*texture);
      std::scoped_lock lock(dispatch.textures->mutex);
      bound.has_game_images |= !dispatch.textures->destroyed && dispatch.textures->slots[entry].tagged.image != VK_NULL_HANDLE && !dispatch.textures->slots[entry].tagged.object;
   }
   switch (variant.model)
   {
   case Model::Sets:
   {
      const auto* luma_sets = Shaders::Variants::Vulkan::GetLumaSets(dispatch);
      CommandArena* arena = GetArena(dispatch, command_buffer);
      bound.handle = luma_sets && arena ? arena->AllocateSet(luma_sets->GetLayout()) : VK_NULL_HANDLE;
      if (bound.handle == VK_NULL_HANDLE)
         return std::unexpected("a descriptor set of Luma's couldn't be allocated");
      luma_sets->Write(bound.handle, cbuffers, textures);
      break;
   }
   case Model::Buffers: bound.pushed = std::move(textures); break;
   case Model::Heaps:
   {
      const std::expected<LumaCBuffers::Vulkan::HeapIndices, std::string> indices = HeapTail::Vulkan::Write(dispatch, command_buffer, textures, variant.reads_samplers);
      if (!indices)
         return std::unexpected(indices.error());
      bound.indices = *indices;
      break;
   }
   }
   return {};
}

std::array<VkDeviceAddressRangeKHR, 2> GetHeaps(const Vk::CommandBuffer::State& state)
{
   return {state.resource_heap.value_or(VkBindHeapInfoEXT()).heapRange, state.sampler_heap.value_or(VkBindHeapInfoEXT()).heapRange};
}

bool IsSame(const std::array<VkDeviceAddressRangeKHR, 2>& a, const std::array<VkDeviceAddressRangeKHR, 2>& b)
{
   return std::ranges::equal(a, b, [](const auto& first, const auto& second) { return first.address == second.address && first.size == second.size; });
}
} // namespace

bool BindForCall(const DeviceDispatch& dispatch, Tracking::Vulkan::CommandBuffer& command_buffer, bool compute)
{
   using LumaCBuffers::Vulkan::Model;
   Vk::CommandBuffer::State& state = command_buffer.state;
   const Shaders::Variants::Vulkan::Built* variant = state.variants[compute].get();
   const bool in_heaps = variant && variant->model == Model::Heaps;
   if (!variant || ((variant->textures.empty() || !dispatch.textures) && !(in_heaps && variant->reads_samplers)))
      return true;
   Hooks::Scope::Guard scope;
   Vk::TextureSet& bound = state.texture_sets[compute];
   LumaCBuffers::Vulkan::Set& cbuffers = state.luma_sets[compute];
   const VkPipelineBindPoint bind_point = compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
   const uint64_t generation = dispatch.textures ? dispatch.textures->generation.load(std::memory_order_acquire) : 0;
   const std::array<VkDeviceAddressRangeKHR, 2> heaps = in_heaps ? GetHeaps(state) : std::array<VkDeviceAddressRangeKHR, 2>();
   const bool same = bound.variant.get() == variant && bound.generation == generation && bound.buffer == cbuffers.buffer && bound.offset == cbuffers.settings_offset &&
      IsSame(bound.heaps, heaps);
   // A tagged image of the game's may have moved to another layout since. The push data is shared by both bind points, and the game's.
   if (same && bound.bound && !bound.has_game_images && !in_heaps)
      return true;
   if (!same || bound.has_game_images)
   {
      bound = {.variant = state.variants[compute], .generation = generation, .buffer = cbuffers.buffer, .offset = cbuffers.settings_offset, .heaps = heaps};
      const std::expected<void, std::string> made = MakeTextures(dispatch, command_buffer, *variant, cbuffers, bound);
      bound.made = made.has_value();
      if (!made)
         LogRefusedCall(made.error());
   }
   if (!bound.made)
   {
      if (state.pipelines[compute]->handle != VK_NULL_HANDLE)
         dispatch.functions.CmdBindPipeline(command_buffer.handle, bind_point, state.pipelines[compute]->handle);
      else
         Shaders::Variants::Vulkan::ShaderObjects::BindGame(dispatch, command_buffer.handle, bind_point);
      Vk::BindSets(dispatch, command_buffer, bind_point, nullptr);
      Shaders::Variants::Vulkan::OnBindSets(dispatch, command_buffer.handle);
      return false;
   }
   bound.bound = true;
   switch (variant->model)
   {
   case Model::Sets:
      cbuffers.handle = bound.handle;
      dispatch.functions.CmdBindDescriptorSets(command_buffer.handle, bind_point, variant->luma_layout, Bindings::VULKAN_SET, 1, &bound.handle, 0, nullptr);
      break;
   case Model::Buffers:
      Shaders::Variants::Vulkan::GetLumaSets(dispatch)->Bind(command_buffer.handle, bind_point, variant->luma_layout, variant->model, cbuffers, bound.pushed);
      break;
   case Model::Heaps: Shaders::Variants::Vulkan::GetLumaSets(dispatch)->BindIndices(command_buffer.handle, bound.indices); break;
   }
   return true;
}

void BindVariant(const DeviceDispatch& dispatch, const Tracking::Vulkan::CommandBuffer& command_buffer, bool compute)
{
   const VkPipelineBindPoint bind_point = compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
   if (const VkPipeline variant = command_buffer.state.variants[compute]->handle; variant != VK_NULL_HANDLE)
      dispatch.functions.CmdBindPipeline(command_buffer.handle, bind_point, variant);
   else
      Shaders::Variants::Vulkan::ShaderObjects::Restore(dispatch, command_buffer.handle, bind_point);
}

namespace {
bool HasTags(const DeviceDispatch& dispatch)
{
   return dispatch.textures && dispatch.textures->has_tags.load(std::memory_order_relaxed);
}

void SubmitTags(const DeviceDispatch& dispatch, std::span<const VkCommandBuffer> command_buffers)
{
   DeviceState& state = *dispatch.textures;
   for (const VkCommandBuffer command_buffer : command_buffers)
   {
      const std::shared_ptr<const Vk::CommandBuffer> found = dispatch.objects->command_buffers.Find(command_buffer);
      if (!found || found->tags.empty())
         continue;
      std::scoped_lock lock(state.mutex);
      if (state.destroyed)
         return;
      for (const std::shared_ptr<RecordedTag>& tag : found->tags)
      {
         tag->submitted = true;
         SubmitFrame(dispatch.device, tag->frame);
         state.slots[tag->entry].submitted = tag->image;
         state.slots[tag->entry].submitted_game = tag->game;
      }
   }
}
} // namespace

void OnExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries)
{
   const bool has_uploads = HasUploads(dispatch);
   if (!has_uploads && !HasTags(dispatch))
      return;
   const Recorded recorded = Find(command_buffer);
   for (const VkCommandBuffer secondary : secondaries)
   {
      const std::shared_ptr<const Vk::CommandBuffer> found = recorded ? dispatch.objects->command_buffers.Find(secondary) : nullptr;
      if (!found)
         continue;
      recorded.command_buffer->tags.append_range(found->tags);
      if (!has_uploads)
         continue;
      for (const std::shared_ptr<const void>& object : found->kept)
         Reference(command_buffer, object);
   }
}

void OnSubmit(const DeviceDispatch& dispatch, VkQueue queue, std::span<const VkCommandBuffer> command_buffers)
{
   if (HasTags(dispatch))
      SubmitTags(dispatch, command_buffers);
   if (!HasUploads(dispatch))
      return;
   std::vector<const void*> used;
   for (const VkCommandBuffer command_buffer : command_buffers)
   {
      if (const std::shared_ptr<const Vk::CommandBuffer> found = dispatch.objects->command_buffers.Find(command_buffer))
         used.append_range(found->kept | std::views::transform([](const std::shared_ptr<const void>& object) { return object.get(); }));
   }
   PutContents(dispatch, queue, used);
}

void OnSubmit(const DeviceDispatch& dispatch, VkQueue queue, const Image& used)
{
   const void* const object = used.object.get();
   if (HasUploads(dispatch))
      PutContents(dispatch, queue, {&object, 1});
}

// ---- What the game bound ----

Image FindBoundImage(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t set, uint32_t binding, uint32_t element)
{
   const Recorded recorded = Find(command_buffer);
   const std::optional<Vk::Descriptor> descriptor = FindDescriptor(recorded, stage, set, binding, element);
   return descriptor ? ToBoundImage(recorded, descriptor->image.get(), descriptor->layout) : Image();
}

Image FindBoundTarget(VkCommandBuffer command_buffer, uint32_t slot)
{
   const Recorded recorded = Find(command_buffer);
   if (!recorded || slot >= recorded.command_buffer->state.targets.colors.size())
      return {};
   const Vk::Attachment& color = recorded.command_buffer->state.targets.colors[slot];
   return ToBoundImage(recorded, color.view.get(), color.layout);
}

Image FindBoundDepth(VkCommandBuffer command_buffer)
{
   const Recorded recorded = Find(command_buffer);
   if (!recorded)
      return {};
   const Vk::Targets& targets = recorded.command_buffer->state.targets;
   const Vk::Attachment& depth = targets.depth.view ? targets.depth : targets.stencil;
   Image image = ToBoundImage(recorded, depth.view.get(), depth.layout);
   // An attachment is all the aspects of its image, whichever its view has, but in the layouts of the depth alone
   if (image)
      image.range.aspectMask = image.layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL || image.layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL
         ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT)
         : Utils::Format::Vulkan::GetAspects(image.format);
   return image;
}

std::optional<Vk::Descriptor> FindBoundDescriptor(const DeviceDispatch& dispatch, const Vk::CommandBuffer& command_buffer, ShaderStage stage, uint32_t set, uint32_t binding,
   uint32_t element)
{
   return Vk::FindDescriptor(*dispatch.objects, command_buffer.state, stage, set, binding, element);
}

Buffer FindBoundBuffer(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t set, uint32_t binding, uint32_t element)
{
   const std::optional<Vk::Descriptor> descriptor = FindDescriptor(Find(command_buffer), stage, set, binding, element);
   return descriptor && descriptor->buffer ? Buffer{descriptor->buffer->handle, descriptor->offset, descriptor->range} : Buffer();
}

bool ReadBoundCBuffer(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t set, uint32_t binding, std::span<std::byte> destination)
{
   const std::optional<Vk::Descriptor> descriptor = FindDescriptor(Find(command_buffer), stage, set, binding, 0);
   if (!descriptor || destination.empty())
      return false;
   std::vector<std::byte> bytes = descriptor->contents;
   if (descriptor->buffer && destination.size() <= descriptor->range)
      bytes = Vk::ReadMapped(*descriptor->buffer, descriptor->offset, destination.size());
   if (bytes.size() < destination.size())
      return false;
   std::ranges::copy_n(bytes.begin(), std::ptrdiff_t(destination.size()), destination.begin());
   return true;
}

Image FindDxvkImage(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t shader, uint32_t slot)
{
   const Shaders::DxvkBindings::Shader* const found = Shaders::DxvkBindings::Find(shader);
   if (!found)
      return {};
   const auto it = std::ranges::find_if(found->layout.resources, [&](const auto& resource) { return resource.type == 't' && resource.slot == slot; });
   return it != found->layout.resources.end() ? FindBoundImage(command_buffer, stage, it->set, it->binding) : Image();
}

// `read` gets the bytes of all the registers at once, so that they are of one frame
template <typename ReadPlace>
static bool ReadDxvkRegisters(uint32_t shader, std::span<const uint32_t> registers, std::span<std::array<float, 4>> values, ReadPlace&& read)
{
   using Constants = Shaders::DxvkBindings::Layout::Constants;
   const Shaders::DxvkBindings::Shader* const found = Shaders::DxvkBindings::Find(shader);
   if (registers.empty() || registers.size() != values.size())
      return false;
   const auto fail = [&](std::string_view reason) {
      Shaders::DxvkBindings::OnConstantsNotFound(shader, reason);
      return false;
   };
   if (!found)
      return fail("it isn't one that DXVK translated");
   const Shaders::DxvkBindings::Layout& layout = found->layout;
   if (!layout.constants_error.empty())
      return fail(layout.constants_error);
   constexpr size_t MAX_REGISTERS = 256; // D3D9's
   // They have no register numbers, but it's all of D3D9's: the shader indexes them
   const bool all = layout.unnamed_constants && layout.unnamed_constants->count == MAX_REGISTERS;
   const bool unnamed = all || (layout.unnamed_constants && layout.unnamed_constants->count == registers.size());
   std::optional<Shaders::DxvkBindings::Layout::Place> place;
   std::array<size_t, MAX_REGISTERS> all_offsets;
   if (registers.size() > all_offsets.size())
      return fail("more were asked for than D3D9 has");
   const std::span offsets = std::span(all_offsets).first(registers.size());
   for (size_t i = 0; i < registers.size(); i++)
   {
      const auto it = std::ranges::find_if(layout.constants, [&](const Constants& range) { return registers[i] >= range.first && registers[i] - range.first < range.count; });
      const bool named = it != layout.constants.end();
      if (!named && !unnamed)
      {
         return fail(layout.unnamed_constants ? std::format("DXVK only says that it reads {} of them, and {} were asked for", layout.unnamed_constants->count, registers.size())
                                              : std::format("it doesn't read c{}", registers[i]));
      }
      if (!named && registers[i] >= MAX_REGISTERS)
         return fail(std::format("D3D9 has no c{}", registers[i]));
      const Constants& range = named ? *it : *layout.unnamed_constants;
      if (place && *place != range.place)
         return fail("they are in more than one buffer: read those of each by themselves");
      place = range.place;
      const size_t place_in_range = named ? registers[i] - range.first : (all ? registers[i] : i);
      offsets[i] = range.offset + place_in_range * sizeof(values[i]);
   }
   const auto [first, last] = std::ranges::minmax(offsets);
   // All of the registers fit without an allocation for each draw
   std::array<std::byte, MAX_REGISTERS * sizeof(values[0])> stack_bytes;
   std::vector<std::byte> heap_bytes;
   const size_t size = last - first + sizeof(values[0]);
   if (size > stack_bytes.size())
      heap_bytes.resize(size);
   const std::span<std::byte> bytes = heap_bytes.empty() ? std::span(stack_bytes).first(size) : std::span(heap_bytes);
   if (!read(*place, first, bytes))
      return false;
   for (size_t i = 0; i < values.size(); i++)
      std::memcpy(values[i].data(), bytes.data() + offsets[i] - first, sizeof(values[i]));
   return true;
}

bool ReadDxvkConstants(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t shader, std::span<const uint32_t> registers, std::span<std::array<float, 4>> values)
{
   return ReadDxvkRegisters(shader, registers, values, [&](const Shaders::DxvkBindings::Layout::Place& place, size_t offset, std::span<std::byte> bytes) {
      return place.in_memory ? CBufferReadback::Vulkan::ReadPushedBytes(command_buffer, stage, place.address_offset, offset, bytes)
                             : CBufferReadback::Vulkan::ReadBytes(command_buffer, stage, place.set, place.binding, offset, bytes);
   });
}

bool ReadDxvkConstantsNow(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t shader, std::span<const uint32_t> registers, std::span<std::array<float, 4>> values)
{
   return ReadDxvkRegisters(shader, registers, values, [&](const Shaders::DxvkBindings::Layout::Place& place, size_t offset, std::span<std::byte> bytes) {
      return place.in_memory ? CBufferReadback::Vulkan::ReadPushedNow(command_buffer, place.address_offset, offset, bytes)
                             : CBufferReadback::Vulkan::ReadNow(command_buffer, stage, place.set, place.binding, offset, bytes);
   });
}

std::span<const std::byte> GetPushConstants(VkCommandBuffer command_buffer)
{
   const Recorded recorded = Find(command_buffer);
   return recorded ? std::span<const std::byte>(recorded.command_buffer->state.push_constants) : std::span<const std::byte>();
}

void Reference(VkCommandBuffer command_buffer, std::shared_ptr<const void> object)
{
   const Recorded recorded = Find(command_buffer);
   if (recorded && object && !std::ranges::contains(recorded.command_buffer->kept, object))
      recorded.command_buffer->kept.push_back(std::move(object));
}

std::vector<ManagedTexture> GetTextures(const DeviceDispatch& dispatch)
{
   std::vector<ManagedTexture> textures;
   if (!dispatch.textures)
      return textures;
   std::scoped_lock lock(dispatch.textures->mutex);
   for (uint32_t index = 0; index < dispatch.textures->slots.size(); index++)
   {
      const Slot& slot = dispatch.textures->slots[index];
      const bool tagged = slot.tagged && IsAlive(dispatch, slot.game);
      const OwnImage& own = slot.GetSelected();
      if (!tagged && !own)
         continue;
      textures.push_back({.name = Get(index).name,
         .image = tagged ? slot.tagged : ToImage(own),
         .bytes = tagged && !slot.tagged.object ? 0 : (own ? own->GetSize() : 0),
         .tagged = tagged || (slot.policy.IsCopySelected() && slot.policy.HasOwn()),
         .reference = tagged && !slot.tagged.object,
         .loaded = Get(index).kind == Kind::Texture});
   }
   return textures;
}
} // namespace Vulkan

// ---- Entries ----

bool HasShader(VkDevice device, uint64_t name_hash)
{
   const std::shared_ptr<Shaders::Store> store = Shaders::GetStore(device);
   const std::optional<uint32_t> index = Find(name_hash);
   return store && index && GetShader(*store, *index).compiled != nullptr;
}

void TagResource(VkCommandBuffer command_buffer, uint64_t name_hash, const Vulkan::Image& image, Tag tag)
{
   const Vulkan::Recorded recorded = Vulkan::Find(command_buffer);
   const std::optional<uint32_t> index = Find(name_hash);
   if (!recorded || !image || !index || Get(*index).kind != Kind::RuntimeTexture)
      return;
   std::expected<void, std::string> copied = std::unexpected(std::string());
   if (tag == Tag::Copy && IsRead(Get(*index)))
      copied = Vulkan::CopyTag(recorded, name_hash, image);
   std::optional<Vulkan::Entries> entry = Vulkan::FindEntry(recorded.dispatch, name_hash);
   if (!entry)
      return;
   entry->slot.game.reset();
   if (tag == Tag::Copy)
   {
      if (!copied && !copied.error().empty())
         Vulkan::LogRefusal(entry->slot, *index, copied.error());
      entry->slot.tagged = {};
      entry->slot.policy.OnCopy(copied.has_value());
   }
   else
   {
      if (!image.object)
         entry->slot.game = recorded.dispatch->objects->images.Find(image.image);
      entry->slot.tagged = image;
      entry->slot.policy.OnReference();
   }
   const auto recorded_tag = std::make_shared<Vulkan::RecordedTag>(
      Vulkan::RecordedTag{.entry = *index, .image = tag == Tag::Reference ? image : (copied ? Vulkan::ToImage(entry->slot.copy) : Vulkan::Image()), .game = entry->slot.game, .frame = GetTaggedFrame(recorded.dispatch->device, name_hash)});
   entry->slot.recorded = recorded_tag;
   std::vector<std::shared_ptr<Vulkan::RecordedTag>>& tags = recorded.command_buffer->tags;
   std::erase_if(tags, [&](const std::shared_ptr<Vulkan::RecordedTag>& older) { return older->entry == *index; });
   tags.push_back(recorded_tag);
   entry->state.has_tags.store(true, std::memory_order_relaxed);
   entry->state.generation.fetch_add(1, std::memory_order_release);
}

void TagResource(VkCommandBuffer command_buffer, uint64_t name_hash, Tag tag)
{
   Vulkan::Image own;
   if (const std::optional<Vulkan::Entries> entry = Vulkan::FindEntry(Vulkan::Find(command_buffer).dispatch, name_hash))
   {
      entry->slot.own_used = entry->state.frame;
      own = Vulkan::ToImage(entry->slot.own);
   }
   if (own)
      TagResource(command_buffer, name_hash, own, tag);
}

Vulkan::Image TagBoundImage(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t set, uint32_t binding, uint64_t name_hash, Tag tag)
{
   const Vulkan::Image image = Vulkan::FindBoundImage(command_buffer, stage, set, binding);
   TagResource(command_buffer, name_hash, image, tag);
   return image;
}

Vulkan::Image TagBoundTarget(VkCommandBuffer command_buffer, uint32_t slot, uint64_t name_hash, Tag tag)
{
   const Vulkan::Image image = Vulkan::FindBoundTarget(command_buffer, slot);
   TagResource(command_buffer, name_hash, image, tag);
   return image;
}

Vulkan::Image TagBoundDepth(VkCommandBuffer command_buffer, uint64_t name_hash, Tag tag)
{
   const Vulkan::Image image = Vulkan::FindBoundDepth(command_buffer);
   TagResource(command_buffer, name_hash, image, tag);
   return image;
}

std::optional<Vulkan::Texture> GetTexture(VkDevice device, uint64_t name_hash, const Vulkan::TextureDesc& desc)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   std::optional<Vulkan::Entries> entry = Vulkan::FindEntry(dispatch.get(), name_hash);
   if (!entry || Get(entry->index).kind != Kind::RuntimeTexture || desc.width == 0 || desc.height == 0 || desc.depth == 0 || desc.mips == 0 ||
      desc.format == VK_FORMAT_UNDEFINED)
      return std::nullopt;
   const Allocator::Vulkan::ImageDesc wanted = {.name = Get(entry->index).name,
      .type = desc.depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
      .format = desc.format,
      .extent = {desc.width, desc.height, desc.depth},
      .mips = desc.mips,
      .usage = desc.usage};
   Vulkan::Slot& slot = entry->slot;
   slot.own_used = entry->state.frame;
   if (slot.refused && Allocator::Vulkan::Fits(wanted, *slot.refused))
      return std::nullopt;
   bool created = false;
   if (!slot.own || !Allocator::Vulkan::Fits(slot.own->GetDesc(), wanted))
   {
      uint64_t size = 0;
      for (uint32_t mip = 0; mip < desc.mips; mip++)
         size += Textures::GetMipSize(Utils::Format::Vulkan::ToDXGI(desc.format), desc.width, desc.height, desc.depth, mip);
      const bool has_data = !desc.data.empty() && desc.data.size() == size;
      if (!desc.data.empty() && !has_data)
         Log::Error("Vulkan: the initial data of \"{}\" is {} bytes instead of {}: it starts at zero", wanted.name, desc.data.size(), size);
      slot.own = Vulkan::CreateImage(entry->state, wanted, has_data ? std::vector(desc.data.begin(), desc.data.end()) : std::vector<std::byte>());
      slot.refused = slot.own ? std::nullopt : std::optional(wanted);
      created = true;
   }
   if (created || slot.tagged || slot.policy.IsCopySelected())
      entry->state.generation.fetch_add(1, std::memory_order_release);
   slot.tagged = {};
   slot.game.reset();
   slot.policy.OnManagedAcquired();
   if (!slot.own)
      return std::nullopt;
   auto texture = Vulkan::WithImage<Vulkan::Texture>(Vulkan::ToImage(slot.own));
   texture.created = created;
   return texture;
}

std::optional<Vulkan::Texture> GetTexture(VkDevice device, uint64_t name_hash, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage)
{
   return GetTexture(device, name_hash, {.width = width, .height = height, .format = format, .usage = usage});
}

std::optional<Vulkan::Texture> FindTexture(VkDevice device, uint64_t name_hash)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   const std::optional<Vulkan::Entries> entry = Vulkan::FindEntry(dispatch.get(), name_hash);
   if (!entry || !entry->slot.own)
      return std::nullopt;
   entry->slot.own_used = entry->state.frame;
   return Vulkan::WithImage<Vulkan::Texture>(Vulkan::ToImage(entry->slot.own));
}

Vulkan::EntryResource FindResource(VkDevice device, uint64_t name_hash)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   const std::optional<Vulkan::Entries> entry = Vulkan::FindEntry(dispatch.get(), name_hash);
   if (!entry)
      return {};
   Vulkan::Slot& slot = entry->slot;
   if (slot.tagged)
   {
      if (!Vulkan::IsAlive(*dispatch, slot.game))
         return {};
      auto resource = Vulkan::WithImage<Vulkan::EntryResource>(slot.tagged);
      resource.tagged = true;
      resource.reference = !slot.tagged.object;
      return resource;
   }
   if (!slot.policy.HasOwn())
      return {};
   auto resource = Vulkan::WithImage<Vulkan::EntryResource>(Vulkan::ToImage(slot.UseSelected(entry->state.frame)));
   resource.tagged = resource && slot.policy.IsCopySelected();
   return resource;
}

Vulkan::Image Vulkan::FindSubmitted(VkDevice device, uint64_t name_hash)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   const std::optional<Entries> entry = FindEntry(dispatch.get(), name_hash);
   return entry && IsAlive(*dispatch, entry->slot.submitted_game) ? entry->slot.submitted : Image();
}

void ClearFrameTags(VkDevice device)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->textures)
      return;
   const uint32_t idle_frames = Pool::GetOptions().idle_evict_frames;
   std::vector<Vulkan::OwnImage> idle; // Destroyed without the lock
   Vulkan::DeviceState& state = *dispatch->textures;
   std::scoped_lock lock(state.mutex);
   state.frame++;
   // One that a command buffer keeps can be used without a call here, even after the GPU is done: it may be submitted again. Only the slot
   // gives references, under this lock.
   const auto release = [&](Vulkan::OwnImage& image, uint64_t& used) {
      if (!image || state.frame - used < idle_frames)
         return false;
      used = state.frame;
      if (image.use_count() != 1)
         return false;
      idle.push_back(std::move(image));
      return true;
   };
   bool changed = false;
   for (uint32_t index = 0; index < state.slots.size(); index++)
   {
      Vulkan::Slot& slot = state.slots[index];
      slot.submitted = {};
      slot.submitted_game.reset();
      // Games record a frame on one thread while another presents the one before it (DXVK does)
      if (const std::shared_ptr<const Vulkan::RecordedTag> recorded = slot.recorded.lock(); !recorded || recorded->submitted)
      {
         changed |= slot.tagged || (slot.policy.IsCopySelected() && slot.policy.HasOwn());
         slot.tagged = {};
         slot.game.reset();
         slot.policy.ClearFrame();
      }
      if (idle_frames != 0 && Get(index).kind == Kind::RuntimeTexture && HasInvalidation(Get(index).invalidation, Invalidation::Idle))
      {
         changed |= release(slot.own, slot.own_used);
         changed |= release(slot.copy, slot.copy_used);
      }
   }
   if (changed)
      state.generation.fetch_add(1, std::memory_order_release);
}

void Invalidate(VkDevice device, Invalidation reason)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->textures || reason == Invalidation::None)
      return;
   std::scoped_lock lock(dispatch->textures->mutex);
   for (uint32_t index = 0; index < dispatch->textures->slots.size(); index++)
   {
      if (Get(index).kind != Kind::RuntimeTexture || !HasInvalidation(Get(index).invalidation, reason))
         continue;
      Vulkan::Slot& slot = dispatch->textures->slots[index];
      slot.own.reset();
      slot.copy.reset();
      slot.refused.reset();
      // A render size is the next frame's: this one's present still reads its own
      if (reason != Invalidation::RenderResolutionChange)
      {
         slot.submitted = {};
         slot.submitted_game.reset();
      }
      slot.tagged = {};
      slot.game.reset();
   }
   dispatch->textures->generation.fetch_add(1, std::memory_order_release);
   for (Vulkan::Transient& transient : dispatch->textures->transients)
      transient.stale = true;
   Vulkan::DropIdleStale(*dispatch->textures);
   dispatch->textures->refused_transients.clear();
}
} // namespace Database

Database::Vulkan::Image Allocator::Vulkan::AcquireTransient(VkCommandBuffer command_buffer, const Database::Vulkan::TextureDesc& desc)
{
   namespace Db = Database::Vulkan;
   const Db::Recorded recorded = Db::Find(command_buffer);
   if (!recorded || !recorded.dispatch->textures || desc.width == 0 || desc.height == 0 || desc.depth == 0 || desc.mips == 0 || desc.format == VK_FORMAT_UNDEFINED)
      return {};
   const ImageDesc wanted = {.name = "transient",
      .type = desc.depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
      .format = desc.format,
      .extent = {desc.width, desc.height, desc.depth},
      .mips = desc.mips,
      .usage = desc.usage,
      .transient = true};
   const auto is_wanted = [&](const ImageDesc& other) { return other.usage == wanted.usage && Fits(other, wanted); };
   Db::DeviceState& state = *recorded.dispatch->textures;
   Db::Image acquired;
   {
      std::scoped_lock lock(state.mutex);
      if (state.destroyed || std::ranges::any_of(state.refused_transients, is_wanted))
         return {};
      Db::DropIdleStale(state);
      // Only the pool gives references, under this lock: an idle one stays idle
      const auto idle = std::ranges::find_if(
         state.transients, [&](const Db::Transient& transient) { return !transient.stale && transient.image.use_count() == 1 && is_wanted(transient.image->GetDesc()); });
      if (idle != state.transients.end())
      {
         Internal::counters.transient_hits++;
         acquired = Db::ToImage(idle->image);
      }
      else if (const Db::OwnImage created = Db::CreateImage(state, wanted, {}))
      {
         Internal::counters.transient_misses++;
         state.transients.push_back({created});
         acquired = Db::ToImage(created);
      }
      else
      {
         state.refused_transients.push_back(wanted);
         return {};
      }
   }
   Db::Reference(command_buffer, acquired.object);
   return acquired;
}
} // namespace Resources
} // namespace Luma
