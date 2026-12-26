#include "Trace/Vulkan/VulkanReadback.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <atomic>
#include <expected>
#include <format>
#include <list>
#include <mutex>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Resources/Vulkan/VulkanBufferCopies.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Trace/ResourceReadback.hpp"
#include "Trace/Vulkan/VulkanResolve.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include "Utils/Hash.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma {
namespace Trace {
namespace Readback {
namespace Vulkan {
namespace {
using Hooks::Vulkan::DeviceFunctions;
using Resources::Allocator::Vulkan::MappedBuffer;
using Resources::Vulkan::Owned;
using Resources::Vulkan::Owner;
using Trace::Vulkan::BoundDescriptors;
using Trace::Vulkan::BoundView;
using Trace::Vulkan::FormatId;
using Trace::Vulkan::Image;
using Trace::Vulkan::ToId;

constexpr uint64_t WAIT_NS = 2'000'000'000;

// A copy to read once the GPU made it: `result` has everything but the bytes
struct Copy
{
   MappedBuffer staging;
   Resolved resolved; // Of a multisampled image, what the copy is made from
   VkDeviceSize size = 0;
   Result result;
};

// Views whose descriptors are only in memory when the call is submitted. Their images and buffers are copied when it's recorded, so they are
// guessed to be the last frames', and the copies kept if they were.
struct Late
{
   struct Item
   {
      View view;
      size_t read = 0; // In Pending::reads
      std::optional<BoundView> guess; // Empty for none
   };

   std::vector<Item> items;
   BoundDescriptors bound;
   ShaderStage stage = ShaderStage::Pixel;
   bool copied = false; // Or only to learn the images from
};

// What the armed call's late views were in the last frames
struct Learned
{
   uint64_t request = 0;
   std::vector<std::optional<BoundView>> views;
   uint32_t frames = 0;
   uint32_t same_frames = 0; // In a row
};

constexpr uint32_t MAX_LEARNED_FRAMES = 16;

// The armed call's views
struct Pending
{
   VkDevice device = VK_NULL_HANDLE;
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   uint64_t pool = 0;
   VkCommandBuffer primary = VK_NULL_HANDLE; // The one that runs it, of a secondary one
   uint64_t primary_pool = 0;
   uint64_t request = 0;
   std::vector<std::variant<Copy, Result>> reads;
   Late late;
   VkFence fence = VK_NULL_HANDLE; // Of a submit after the command buffer's
   Owned owned_fence;
   bool finished = false; // Its results were handed over. The command buffer can still run again, so the copies stay.
};

// Never held with another lock of Luma's
std::mutex mutex;
std::list<Pending> pending;
std::atomic<uint32_t> pending_count = 0;
Learned learned;

// Under `mutex`
void AddPending(Pending copied)
{
   pending.push_back(std::move(copied));
   pending_count++;
}

std::expected<MappedBuffer, std::string> Allocate(const DeviceDispatch& dispatch, VkDeviceSize size)
{
   // Cached memory first: the CPU reads the other kind very slowly
   std::expected<MappedBuffer, VkResult> staging = Resources::Allocator::Vulkan::CreateMappedBuffer(
      Resources::Database::Vulkan::GetOwner(dispatch), size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
   if (staging)
      return std::move(*staging);
   switch (staging.error())
   {
   case VK_ERROR_MEMORY_MAP_FAILED: return std::unexpected("the readback buffer couldn't be mapped");
   case VK_ERROR_OUT_OF_HOST_MEMORY:
   case VK_ERROR_OUT_OF_DEVICE_MEMORY: return std::unexpected("there is no memory left for the readback");
   default: return std::unexpected(std::format("the readback buffer couldn't be created (VkResult {})", int32_t(staging.error())));
   }
}

// The copies are visible to the CPU, and everything is to what the game does next
void ShowCopies(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   const VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
   dispatch.functions.CmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0,
      nullptr, 0, nullptr);
}

// Records the copy of a mip of `image`, whose `range` is in `layout`, outside a render pass
std::variant<Copy, Result> CopyImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Image& image, VkFormat view_format,
   const VkImageSubresourceRange& range, VkImageLayout layout, VkImageAspectFlagBits aspect, uint32_t mip, uint32_t queue_family, uint64_t& bytes_left)
{
   const bool is_color = aspect == VK_IMAGE_ASPECT_COLOR_BIT;
   if ((!is_color || image.samples != VK_SAMPLE_COUNT_1_BIT) && std::ranges::contains(dispatch.creation.compute_families, queue_family))
      return Result{.error = "a depth or multisampled image can't be copied on a queue without graphics: read it at a draw"};
   if (!image.readable && (image.samples == VK_SAMPLE_COUNT_1_BIT || is_color))
      return Result{.error = "the image can't be copied from (a transient attachment, or created with a structure chain)"};
   // The layouts of the mips out of the view aren't known. Without a mip asked for, it's the view's first one.
   if (mip == 0)
      mip = range.baseMipLevel;
   if (mip < range.baseMipLevel || mip >= range.baseMipLevel + range.levelCount)
      return Result{.error = std::format("mip {} isn't in the view, which has mips {} to {}", mip, range.baseMipLevel, range.baseMipLevel + range.levelCount - 1)};
   const DXGI_FORMAT format = is_color ? Utils::Format::Vulkan::ToDXGI(image.format) : Utils::Format::Vulkan::GetAspectFormat(image.format, aspect);
   const uint32_t bits = Utils::Format::DXGI::GetBitsPerPixel(format);
   if (bits == 0)
      return Result{.error = std::format("images of VkFormat {} aren't read back yet", uint32_t(image.format))};
   const bool compressed = Utils::Format::DXGI::IsBlockCompressed(format);
   const VkExtent3D extent = {std::max(image.extent.width >> mip, 1u), std::max(image.extent.height >> mip, 1u), std::max(image.extent.depth >> mip, 1u)};
   const DXGI_FORMAT dxgi_view_format = Utils::Format::Vulkan::ToDXGI(view_format);
   Texture texture = {
      .dimension = image.type == VK_IMAGE_TYPE_3D ? "3d" : image.type == VK_IMAGE_TYPE_1D ? "1d"
                                                                                          : "2d",
      .width = extent.width,
      .height = extent.height,
      .depth = extent.depth,
      .slices = range.layerCount,
      .mip = mip,
      .mips = image.mips,
      .samples = uint32_t(image.samples),
      .format = uint32_t(Utils::Format::Vulkan::ToDXGI(image.format)),
      .view_format = uint32_t(is_color && dxgi_view_format != DXGI_FORMAT_UNKNOWN ? dxgi_view_format : format),
      .row_pitch = compressed ? (extent.width + 3) / 4 * bits * 2 : extent.width * bits / 8,
      .rows = compressed ? (extent.height + 3) / 4 : extent.height,
      .block_compressed = compressed,
      .resource = FormatId(ToId(image.handle)),
   };
   Copy copy = {.size = VkDeviceSize(texture.row_pitch) * texture.rows * texture.depth * texture.slices};
   if (copy.size > bytes_left)
      return Result{.error = DescribeOverBudget(copy.size, bytes_left)};
   std::expected<MappedBuffer, std::string> staging = Allocate(dispatch, copy.size);
   if (!staging)
      return Result{.error = std::move(staging.error())};
   copy.staging = std::move(*staging);
   copy.result.texture = std::move(texture);

   VkBufferImageCopy region = {.imageSubresource = {VkImageAspectFlags(aspect), mip, range.baseArrayLayer, range.layerCount}, .imageExtent = extent};
   if (image.samples != VK_SAMPLE_COUNT_1_BIT)
   {
      std::expected<Resolved, std::string> resolved = Resolve(dispatch, command_buffer, image, range, layout);
      if (!resolved)
         return Result{.error = std::move(resolved.error())};
      copy.resolved = std::move(*resolved);
      bytes_left -= copy.size;
      region.imageSubresource.baseArrayLayer = 0;
      dispatch.functions.CmdCopyImageToBuffer(command_buffer, copy.resolved.image.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy.staging.handle, 1, &region);
      return copy;
   }

   bytes_left -= copy.size;
   const VkImageAspectFlags moved = Trace::Vulkan::GetMovedAspects(image.format, layout, aspect);
   const VkImageSubresourceRange copied = {moved, mip, 1, range.baseArrayLayer, range.layerCount};
   Trace::Vulkan::MoveImage(dispatch, command_buffer, image.handle, copied, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   dispatch.functions.CmdCopyImageToBuffer(command_buffer, image.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy.staging.handle, 1, &region);
   Trace::Vulkan::MoveImage(dispatch, command_buffer, image.handle, copied, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout);
   return copy;
}

// Records the copy of the part of a buffer the view has. `result` says what it is.
std::variant<Copy, Result> CopyBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const BoundView& bound, Result result, uint64_t& bytes_left)
{
   if (bound.size == 0 || bound.size > bytes_left)
      return Result{.error = bound.size == 0 ? std::string("the buffer's view is empty") : DescribeOverBudget(bound.size, bytes_left)};
   if (std::string error = Resources::CBufferReadback::Vulkan::GetCopyError(*bound.buffer, bound.offset, bound.size); !error.empty())
      return Result{.error = "the buffer can't be copied from: " + std::move(error)};
   std::expected<MappedBuffer, std::string> staging = Allocate(dispatch, bound.size);
   if (!staging)
      return Result{.error = std::move(staging.error())};
   bytes_left -= bound.size;
   const VkBufferCopy region = {bound.offset, 0, bound.size};
   dispatch.functions.CmdCopyBuffer(command_buffer, bound.buffer->handle, staging->handle, 1, &region);
   return Copy{.staging = std::move(*staging), .size = bound.size, .result = std::move(result)};
}

// A texel or storage buffer as one row: the texels of its format, or its dwords
Texture DescribeBuffer(const BoundView& bound)
{
   DXGI_FORMAT format = Utils::Format::Vulkan::ToDXGI(bound.format);
   if (Utils::Format::DXGI::GetBitsPerPixel(format) == 0)
      format = DXGI_FORMAT_R32_UINT;
   const uint32_t stride = Utils::Format::DXGI::GetBitsPerPixel(format) / 8;
   const uint32_t width = uint32_t(bound.size / stride);
   return {.dimension = "buffer",
      .width = width,
      .format = uint32_t(format),
      .view_format = uint32_t(format),
      .row_pitch = width * stride,
      .rows = 1,
      .resource = FormatId(ToId(bound.buffer->handle))};
}

// `bytes`: the part of the buffer the view has
ConstantBuffer DescribeConstants(const BoundView& bound, std::string_view without_buffer, VkDeviceSize bytes)
{
   return {.resource = bound.buffer ? FormatId(ToId(bound.buffer->handle)) : std::string(without_buffer),
      .first_constant = uint32_t(bound.offset / 16),
      .constant_count = uint32_t((bytes + 15) / 16)};
}

std::variant<Copy, Result> CopyView(const DeviceDispatch& dispatch, const CommandBuffer& recorded, const View& view,
   const std::optional<BoundView>& bound, uint64_t& bytes_left)
{
   if (!bound)
      return Result{.error = Trace::Vulkan::DescribeMissing(view)};
   // One of the last frame's can be gone
   if (bound->buffer && dispatch.objects->buffers.Find(bound->buffer->handle) != bound->buffer)
      return Result{.error = "the view's buffer was destroyed"};
   if (view.kind == ViewKind::ConstantBuffer)
   {
      Result result = {.constant_buffer = DescribeConstants(*bound, "push constants", bound->buffer ? bound->size : bound->contents.size())};
      if (bound->buffer)
         return CopyBuffer(dispatch, recorded.handle, *bound, std::move(result), bytes_left);
      result.constant_buffer->contents = bound->contents;
      return result;
   }
   if (bound->buffer)
   {
      // A size the format doesn't divide leaves bytes no texel has
      BoundView whole = *bound;
      Texture texture = DescribeBuffer(*bound);
      whole.size = texture.row_pitch;
      return CopyBuffer(dispatch, recorded.handle, whole, {.texture = std::move(texture)}, bytes_left);
   }
   if (!bound->image || !bound->image->image)
      return Result{.error = "the view's image or buffer isn't known"};
   const Image& image = *bound->image->image;
   // Luma's aren't followed: the command buffer keeps them
   if (const std::shared_ptr<const Image> found = dispatch.objects->images.Find(image.handle); found ? found != bound->image->image : !Trace::Vulkan::IsLumaView(view))
      return Result{.error = "the view's image was destroyed"};
   const VkImageAspectFlags aspects = Utils::Format::Vulkan::GetAspects(image.format) & bound->image->range.aspectMask;
   const VkImageAspectFlagBits aspect = Trace::Vulkan::GetAspect(view.kind, aspects);
   if (!(aspects & aspect))
      return Result{.error = std::format("the target has no {}", GetName(view.kind))};
   return CopyImage(dispatch, recorded.handle, image, bound->image->format, bound->image->range,
      Trace::Vulkan::FindSuspendedLayout(recorded.state, image.handle, bound->image->range).value_or(bound->layout), aspect, view.mip, recorded.queue_family, bytes_left);
}

bool IsLate(const View& view)
{
   return (view.kind == ViewKind::ShaderResource && !Trace::Vulkan::IsLumaView(view)) || view.kind == ViewKind::UnorderedAccess ||
      (view.kind == ViewKind::ConstantBuffer && view.space != Shaders::Spirv::PUSH_CONSTANT_SPACE);
}

// Of a view whose descriptor is known at the submit: the CPU reads it, nothing was copied
Result ReadLateBuffer(const Late::Item& item, const std::optional<BoundView>& bound)
{
   if (!bound)
      return Result{.error = Trace::Vulkan::DescribeMissing(item.view)};
   std::vector<std::byte> contents = bound->buffer ? Trace::Vulkan::ReadMapped(*bound->buffer, bound->offset, bound->size) : bound->contents;
   if (contents.empty())
      return Result{.error = "the constant buffer isn't in memory the CPU can read, and the game chose it too late to copy it"};
   Result result = {.constant_buffer = DescribeConstants(*bound, "push data", contents.size())};
   result.constant_buffer->contents = std::move(contents);
   return result;
}

// Once the GPU made the copy
Result Read(const Copy& copy)
{
   Result result = copy.result;
   (result.texture ? result.texture->bytes : result.constant_buffer->contents).assign(copy.staging.data, copy.staging.data + copy.size);
   return result;
}

// Whether a submit of `command_buffers` runs the copies
bool Runs(const Pending& copied, std::span<const VkCommandBuffer> command_buffers)
{
   return std::ranges::contains(command_buffers, copied.primary ? copied.primary : copied.command_buffer);
}

// Hands over the results of a call the GPU ran
void FinishPending(Pending& copied)
{
   copied.finished = true;
   if (copied.request != GetRequest())
      return;
   std::vector<Result> results;
   for (std::variant<Copy, Result>& read : copied.reads)
      results.push_back(std::holds_alternative<Copy>(read) ? Read(std::get<Copy>(read)) : std::move(std::get<Result>(read)));
   Finish(copied.request, std::move(results));
}

// Whether the armed target is a call of the game's (not the swapchain, nor Luma's passes)
std::shared_ptr<const Target> GetCallTarget()
{
   std::shared_ptr<const Target> target = IsArmed() ? GetTarget() : nullptr;
   return target && !target->IsPresent() && target->luma_pass.empty() ? target : nullptr;
}

// Between the game's last submission and its present
Result ReadAtPresent(const DeviceDispatch& dispatch, const Image& image, const VkImageSubresourceRange& range, VkImageLayout layout, VkQueue queue,
   std::span<const VkSemaphore> wait_semaphores, uint32_t mip, VkSemaphore& signaled)
{
   const std::shared_ptr<Owner>& owner = Resources::Database::Vulkan::GetOwner(dispatch);
   const uint32_t known_family = Hooks::Vulkan::FindQueueFamily(queue);
   const uint32_t family = known_family != UINT32_MAX ? known_family : dispatch.graphics_queue_family;
   VkCommandPool pool = VK_NULL_HANDLE;
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   if (Hooks::Vulkan::CreateCommandBuffer(dispatch, family, pool, command_buffer) != VK_SUCCESS)
      return {.error = "the readback command pool couldn't be created"};
   const Owned owned_pool(owner, &DeviceFunctions::DestroyCommandPool, pool);
   const Result failed = {.error = "the readback couldn't be submitted"};
   const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
   if (dispatch.functions.BeginCommandBuffer(command_buffer, &begin) != VK_SUCCESS)
      return failed;
   uint64_t bytes_left = UINT64_MAX;
   // The queue's last commands wrote it, without a semaphore the wait below is on
   Trace::Vulkan::Synchronize(dispatch, command_buffer);
   std::variant<Copy, Result> read = CopyImage(
      dispatch, command_buffer, image, image.format, range, layout, Trace::Vulkan::GetAspect(ViewKind::Swapchain, range.aspectMask), mip, family, bytes_left);
   const Copy* const copy = std::get_if<Copy>(&read);
   if (!copy)
      return std::move(std::get<Result>(read));
   ShowCopies(dispatch, command_buffer);
   VkFence fence = VK_NULL_HANDLE;
   const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   if (dispatch.functions.EndCommandBuffer(command_buffer) != VK_SUCCESS || dispatch.functions.CreateFence(dispatch.device, &fence_info, nullptr, &fence) != VK_SUCCESS)
      return failed;
   const Owned owned_fence(owner, &DeviceFunctions::DestroyFence, fence);
   VkSemaphore semaphore = VK_NULL_HANDLE;
   const VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
   if (dispatch.functions.CreateSemaphore(dispatch.device, &semaphore_info, nullptr, &semaphore) != VK_SUCCESS)
      return failed;
   // Nothing tells when a present is done with one it waits for: it stays until the device goes
   owner->Add([semaphore](const Owner& owner) { owner.functions.DestroySemaphore(owner.device, semaphore, nullptr); });
   if (Hooks::Vulkan::Submit(dispatch, queue, command_buffer, wait_semaphores, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, semaphore, fence) != VK_SUCCESS)
      return failed;
   signaled = semaphore;
   // A one off read: the stall is fine
   return dispatch.functions.WaitForFences(dispatch.device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS ? Read(*copy) : failed;
}
} // namespace

// The call as it was when it was recorded, which can be before it can be copied
struct ArmedCall
{
   uint64_t request = 0;
   BoundDescriptors bound;
   std::vector<std::optional<BoundView>> views; // Without a secondary command buffer's attachments, only the primary one may know them
   uint32_t writes = 0; // Recording's, at the call
};

namespace {
bool IsAttachment(ViewKind kind)
{
   return kind == ViewKind::RenderTarget || kind == ViewKind::Depth || kind == ViewKind::Stencil;
}

bool IsWritten(ViewKind kind)
{
   return IsAttachment(kind) || kind == ViewKind::UnorderedAccess;
}

// Records the copies of the call's views, splitting the pass the command buffer is in
void CopyCall(const DeviceDispatch& dispatch, CommandBuffer& recorded, const Target& target, const ArmedCall& call)
{
   CommandBuffer::State& state = recorded.state;
   if (target.stage != ShaderStage::Compute && !state.splittable)
   {
      // The pass was begun before the read: a frame can be recorded while the last one is presented. The next frame's is read.
      if (state.unsplittable.empty())
         return Retry(call.request);
      return Finish(call.request, std::unexpected(std::format("the draw's render pass can't be split to read after it: {}", state.unsplittable)));
   }
   Pending copied = {.device = dispatch.device, .command_buffer = recorded.handle, .pool = recorded.pool, .request = call.request};
   if (Trace::Vulkan::AreInMemory(call.bound))
   {
      std::scoped_lock lock(mutex);
      if (learned.request != copied.request)
         learned = {.request = copied.request};
      bool known = true;
      for (size_t i = 0; i < target.views.size(); i++)
      {
         if (!IsLate(target.views[i]))
            continue;
         Late::Item& item = copied.late.items.emplace_back(target.views[i], i);
         if (item.view.kind == ViewKind::ConstantBuffer)
            continue;
         known = learned.same_frames > 0;
         if (known)
            item.guess = learned.views[i];
      }
      copied.late.bound = call.bound;
      copied.late.stage = target.stage;
      copied.late.copied = known;
      if (!known)
      {
         return AddPending(std::move(copied));
      }
   }
   Trace::Vulkan::Suspend(dispatch, recorded);
   uint64_t bytes_left = target.max_bytes;
   for (size_t i = 0; i < target.views.size(); i++)
   {
      const View& view = target.views[i];
      const auto late = std::ranges::find(copied.late.items, i, &Late::Item::read);
      if (late != copied.late.items.end() && !late->guess)
      {
         copied.reads.push_back(Result()); // At the submit
         continue;
      }
      std::optional<BoundView> bound = late != copied.late.items.end() ? late->guess : call.views[i];
      if (!bound && IsAttachment(view.kind))
         bound = Trace::Vulkan::FindAttachment(state.targets, view);
      copied.reads.push_back(CopyView(dispatch, recorded, view, bound, bytes_left));
   }
   ShowCopies(dispatch, recorded.handle);
   Trace::Vulkan::Resume(dispatch, recorded);
   std::scoped_lock lock(mutex);
   AddPending(std::move(copied));
}
} // namespace

bool HasCallTarget()
{
   return GetCallTarget() != nullptr;
}

void ReadAfterCall(const DeviceDispatch& dispatch, CommandBuffer& recorded, const Pipeline& pipeline)
{
   const std::shared_ptr<const Target> target = GetCallTarget();
   if (!target)
      return;
   const Shaders::Database::Shader* shader = pipeline.shaders[size_t(target->stage)];
   if (!shader || shader->hash != target->hash || !CountCall())
      return;
   MarkCopied();
   const CommandBuffer::State& state = recorded.state;
   Trace::Vulkan::Recording& recording = Trace::Vulkan::GetRecording(recorded);
   ArmedCall call = {.request = target->request, .bound = Trace::Vulkan::GetBound(state, target->stage == ShaderStage::Compute), .writes = recording.writes};
   for (const View& view : target->views)
   {
      std::optional<BoundView> luma = Trace::Vulkan::FindLumaView(dispatch, recorded, view, target->stage);
      call.views.push_back(luma ? std::move(luma) : Trace::Vulkan::FindBoundView(*dispatch.objects, recorded, view, target->stage));
   }
   // The pass can only be split once the secondary command buffer or the query is over
   if (state.inherited_pass || state.queries > 0)
      recording.deferred = std::make_shared<ArmedCall>(std::move(call));
   else
      CopyCall(dispatch, recorded, *target, call);
}

void ReadDeferred(const DeviceDispatch& dispatch, CommandBuffer& recorded)
{
   const CommandBuffer::State& state = recorded.state;
   if (!recorded.recording || !recorded.recording->deferred || state.inherited_pass || state.queries > 0)
      return;
   const std::shared_ptr<const ArmedCall> call = std::exchange(recorded.recording->deferred, nullptr);
   const std::shared_ptr<const Target> target = GetCallTarget();
   if (!target || call->request != target->request)
      return;
   // What a call reads doesn't change in its pass, what it writes does
   const uint32_t later = recorded.recording->writes - call->writes;
   if (later > 0 && std::ranges::any_of(target->views, &IsWritten, &View::kind))
   {
      return Finish(call->request, std::unexpected(std::format("{} later draws or clears of the draw's secondary command buffer or query write after it, and a render pass can only be split "
                                                               "after those: read the last one's targets, or this one's srv, cb or push constants",
                                      later)));
   }
   CopyCall(dispatch, recorded, *target, *call);
}

bool ExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries)
{
   CommandBuffer* recorded = Trace::Vulkan::FindCommandBuffer(dispatch, command_buffer);
   if (pending_count > 0)
   {
      std::scoped_lock lock(mutex);
      for (Pending& copied : pending)
      {
         if (copied.device != dispatch.device || !std::ranges::contains(secondaries, copied.primary ? copied.primary : copied.command_buffer))
            continue;
         copied.primary = command_buffer;
         copied.primary_pool = recorded ? recorded->pool : 0;
      }
   }
   if (!recorded || !IsArmed())
      return false;
   for (size_t i = 0; i < secondaries.size(); i++)
   {
      const std::shared_ptr<CommandBuffer> secondary = dispatch.objects->command_buffers.Find(secondaries[i]);
      if (!secondary || !secondary->recording || !secondary->recording->deferred)
         continue;
      Trace::Vulkan::Recording& recording = Trace::Vulkan::GetRecording(*recorded);
      const bool in_query = recorded->state.queries > 0;
      // Counted on in this one, whose writes have all the secondary ones' already. Those after it only follow it while a query is open.
      recording.deferred = std::exchange(secondary->recording->deferred, nullptr);
      recording.deferred->writes += recording.writes - secondary->recording->writes;
      for (const VkCommandBuffer after : secondaries.subspan(i + 1))
      {
         if (const std::shared_ptr<const CommandBuffer> found = in_query ? dispatch.objects->command_buffers.Find(after) : nullptr; found && found->recording)
            recording.deferred->writes -= found->recording->writes;
      }
      const uint32_t executed = uint32_t(i) + 1;
      dispatch.functions.CmdExecuteCommands(command_buffer, executed, secondaries.data());
      ReadDeferred(dispatch, *recorded);
      if (executed < secondaries.size())
         dispatch.functions.CmdExecuteCommands(command_buffer, uint32_t(secondaries.size()) - executed, secondaries.data() + executed);
      return true;
   }
   return false;
}

Trace::Vulkan::ImageView Describe(const DeviceDispatch& dispatch, const Resources::Database::Vulkan::Image& image)
{
   Trace::Vulkan::ImageView view = {.handle = image.view, .format = image.format, .range = image.range};
   if (!image.object)
      view.image = dispatch.objects->images.Find(image.image);
   if (!view.image)
   {
      view.image = std::make_shared<Image>(Image{.handle = image.image,
         .type = image.type,
         .format = image.format,
         .extent = image.extent,
         .mips = image.range.baseMipLevel + image.range.levelCount,
         .layers = image.range.baseArrayLayer + image.range.layerCount,
         .samples = image.samples,
         .readable = image.object != nullptr});
   }
   return view;
}

Trace::Vulkan::BoundView DescribeBuffer(const DeviceDispatch& dispatch, const PassView& view)
{
   std::shared_ptr<const Trace::Vulkan::Buffer> buffer = dispatch.objects->buffers.Find(view.buffer.buffer);
   if (!buffer)
      buffer = std::make_shared<Trace::Vulkan::Buffer>(view.buffer.buffer, view.buffer.offset + view.buffer.size);
   return {.buffer = std::move(buffer), .offset = view.buffer.offset, .size = view.buffer.size, .format = view.format};
}

std::expected<const PassView*, std::string> FindView(std::string_view pass, std::span<const PassView> views, ViewKind kind, uint32_t slot, uint32_t space)
{
   if (kind == ViewKind::ConstantBuffer)
      return std::unexpected("the constant buffers of Luma's passes are read by luma_read_cbuffer");
   const auto found = std::ranges::find_if(views, [&](const PassView& view) { return view.kind == kind && view.slot == slot && view.space == space && ((view.image && *view.image) || view.buffer.buffer != VK_NULL_HANDLE); });
   if (found == views.end())
      return std::unexpected(std::format("the Luma pass {} has no {} at slot {}{}", pass, GetName(kind), slot, space ? std::format(" space {}", space) : ""));
   return &*found;
}

void ReadAfterPass(const DeviceDispatch& dispatch, CommandBuffer& recorded, std::string_view name, std::span<const PassView> views)
{
   const std::shared_ptr<const Target> target = IsArmed() ? GetTarget() : nullptr;
   if (!target || target->luma_pass != name || !CountCall())
      return;
   MarkCopied();
   Pending copied = {.device = dispatch.device, .command_buffer = recorded.handle, .pool = recorded.pool, .request = target->request};
   uint64_t bytes_left = target->max_bytes;
   for (const View& view : target->views)
   {
      const std::expected<const PassView*, std::string> found = FindView(name, views, view.kind, view.slot, view.space);
      if (!found)
      {
         copied.reads.push_back(Result{.error = found.error()});
         continue;
      }
      if ((*found)->buffer.buffer != VK_NULL_HANDLE)
      {
         const BoundView bound = DescribeBuffer(dispatch, **found);
         if (dispatch.objects->buffers.Find(bound.buffer->handle))
            copied.reads.push_back(CopyView(dispatch, recorded, view, bound, bytes_left));
         else
            copied.reads.push_back(Result{.error = "the buffer can't be copied from: Luma didn't see it created"});
         continue;
      }
      const Resources::Database::Vulkan::Image& image = *(*found)->image;
      const Trace::Vulkan::ImageView described = Describe(dispatch, image);
      copied.reads.push_back(CopyImage(dispatch, recorded.handle, *described.image, image.format, described.range, image.layout,
         Trace::Vulkan::GetAspect(view.kind, described.range.aspectMask), view.mip, recorded.queue_family, bytes_left));
   }
   ShowCopies(dispatch, recorded.handle);
   std::scoped_lock lock(mutex);
   AddPending(std::move(copied));
}

void OnSubmit(const DeviceDispatch& dispatch, std::span<const VkCommandBuffer> command_buffers)
{
   if (pending_count == 0)
      return;
   const std::shared_ptr<const Target> target = GetTarget();
   if (!target)
      return;
   const uint64_t request = target->request;
   std::optional<Late> late;
   {
      std::scoped_lock lock(mutex);
      // One for an earlier read can still be there, in the same submit too
      const auto copied = std::ranges::find_if(pending, [&](const Pending& entry) {
         return entry.request == request && entry.device == dispatch.device && !entry.late.items.empty() && Runs(entry, command_buffers);
      });
      if (copied != pending.end())
         late = std::exchange(copied->late, {});
   }
   if (!late)
      return;
   std::vector<std::optional<BoundView>> found;
   for (const Late::Item& item : late->items)
      found.push_back(Trace::Vulkan::FindBoundDescriptor(*dispatch.objects, late->bound, item.view, late->stage));

   std::optional<std::string> error;
   bool usable = late->copied;
   {
      std::scoped_lock lock(mutex);
      const auto copied = std::ranges::find_if(pending, [&](const Pending& entry) { return entry.request == request && Runs(entry, command_buffers); });
      if (copied == pending.end())
         return;
      std::vector<std::optional<BoundView>> views(target->views.size());
      for (size_t i = 0; i < found.size(); i++)
      {
         const Late::Item& item = late->items[i];
         if (item.view.kind != ViewKind::ConstantBuffer)
         {
            if (found[i] && (found[i]->buffer || (found[i]->image && found[i]->image->image)))
               views[item.read] = found[i];
            usable &= item.guess == views[item.read];
         }
         if (late->copied && item.view.kind == ViewKind::ConstantBuffer)
            copied->reads[item.read] = ReadLateBuffer(item, found[i]);
         else if (late->copied && !item.guess)
            copied->reads[item.read] = Result{.error = Trace::Vulkan::DescribeMissing(item.view) + ", or its descriptor isn't in memory the CPU can read"};
      }
      if (!usable)
      {
         learned.same_frames = views == learned.views ? learned.same_frames + 1 : 0;
         learned.views = std::move(views);
         if (++learned.frames >= MAX_LEARNED_FRAMES)
            error = "the view's image or buffer changes from frame to frame, and the game writes its descriptor after recording the call: too late to copy it";
      }
      if (error || !usable)
         copied->request = 0; // Its copies aren't the result
   }
   if (error)
      Finish(request, std::unexpected(std::move(*error)));
   else if (!usable)
      Retry(request);
}

void OnSubmitted(const DeviceDispatch& dispatch, VkQueue queue, std::span<const VkCommandBuffer> command_buffers)
{
   if (pending_count == 0)
      return;
   std::scoped_lock lock(mutex);
   for (Pending& copied : pending)
   {
      if (!Runs(copied, command_buffers) || copied.device != dispatch.device || copied.fence != VK_NULL_HANDLE)
         continue;
      const VkFenceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      if (dispatch.functions.CreateFence(dispatch.device, &info, nullptr, &copied.fence) != VK_SUCCESS)
         continue;
      copied.owned_fence = Owned(Resources::Database::Vulkan::GetOwner(dispatch), &DeviceFunctions::DestroyFence, copied.fence);
      if (dispatch.functions.QueueSubmit(queue, 0, nullptr, copied.fence) != VK_SUCCESS)
      {
         copied.fence = VK_NULL_HANDLE;
         copied.owned_fence = Owned();
      }
   }
}

void OnRetired(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint64_t pool)
{
   if (pending_count == 0)
      return;
   std::scoped_lock lock(mutex);
   // Recorded again without having run the copies: its next submit doesn't, the secondary command buffer can be executed in another one
   for (Pending& copied : pending)
   {
      if (copied.device == dispatch.device && copied.fence == VK_NULL_HANDLE && (command_buffer ? copied.primary == command_buffer : copied.primary_pool == pool))
      {
         copied.primary = VK_NULL_HANDLE;
         copied.primary_pool = 0;
      }
   }
   pending_count -= uint32_t(std::erase_if(pending, [&](Pending& copied) {
      if (copied.device != dispatch.device || (command_buffer ? copied.command_buffer != command_buffer : copied.pool != pool))
         return false;
      // The command buffer is done, so the submit right after it is about to be
      if (copied.fence != VK_NULL_HANDLE && dispatch.functions.WaitForFences(dispatch.device, 1, &copied.fence, VK_TRUE, WAIT_NS) != VK_SUCCESS)
         return false;
      if (!copied.finished && copied.fence != VK_NULL_HANDLE)
         FinishPending(copied);
      return true;
   }));
}

VkSemaphore ReadBack(const DeviceDispatch& dispatch, VkQueue queue, std::span<const PresentedImage> presented, std::span<const VkSemaphore> wait_semaphores)
{
   if (pending_count > 0)
   {
      std::scoped_lock lock(mutex);
      for (Pending& copied : pending)
      {
         if (copied.device == dispatch.device && !copied.finished && copied.fence != VK_NULL_HANDLE &&
            dispatch.functions.GetFenceStatus(dispatch.device, copied.fence) == VK_SUCCESS)
            FinishPending(copied);
      }
   }
   const std::shared_ptr<const Target> target = IsArmed() ? GetTarget() : nullptr;
   if (!target || !target->IsPresent())
      return VK_NULL_HANDLE;
   VkSemaphore signaled = VK_NULL_HANDLE;
   const View& view = target->views.front();
   Result result;
   if (view.kind == ViewKind::Swapchain && view.slot >= presented.size())
      result.error = std::format("the present has {} swapchain{}: pass its place in it, from 0, as 'slot'", presented.size(), presented.size() == 1 ? "" : "s");
   else if (view.kind == ViewKind::Swapchain)
   {
      const PresentedImage& shown = presented[view.slot];
      const std::vector<VkImage> images = dispatch.GetSwapchainImages(shown.swapchain);
      const std::shared_ptr<const Image> image = shown.image_index < images.size() ? dispatch.objects->images.Find(images[shown.image_index]) : nullptr;
      if (image)
         result = ReadAtPresent(dispatch, *image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, image->layers}, shown.layout, queue, wait_semaphores, view.mip, signaled);
      else
         result.error = "the swapchain's image isn't known";
   }
   else
   {
      const std::vector<Resources::Database::Vulkan::ManagedTexture> textures = Resources::Database::Vulkan::GetTextures(dispatch);
      const auto texture = std::ranges::find(textures, target->registered, &Resources::Database::Vulkan::ManagedTexture::name);
      if (texture == textures.end())
         result.error = std::format("no texture of Luma's is named {} now: luma_status lists them", target->registered);
      else if (texture->reference)
         result.error = "the entry names an image of the game's this frame: read it at the call that writes or reads it";
      else
      {
         Resources::Database::FindResource(dispatch.device, Utils::Hash::Name(target->registered)); // Watching it is a use: it isn't released as idle
         Resources::Database::Vulkan::OnSubmit(dispatch, queue, texture->image); // Its first contents may still wait for one
         const Trace::Vulkan::ImageView described = Describe(dispatch, texture->image);
         result = ReadAtPresent(dispatch, *described.image, described.range, texture->image.layout, queue, wait_semaphores, view.mip, signaled);
      }
   }
   Finish(target->request, std::vector{std::move(result)});
   return signaled;
}

void OnDestroyDevice(const DeviceDispatch& dispatch)
{
   std::scoped_lock lock(mutex);
   pending_count -= uint32_t(std::erase_if(pending, [&](const Pending& copied) { return copied.device == dispatch.device; }));
}
} // namespace Vulkan
} // namespace Readback
} // namespace Trace
} // namespace Luma
#endif
