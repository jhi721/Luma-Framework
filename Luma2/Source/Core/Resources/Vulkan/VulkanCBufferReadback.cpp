#include "Resources/Vulkan/VulkanCBufferReadback.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <expected>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/Vulkan/VulkanBufferCopies.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Tracking/Vulkan/VulkanUploads.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"

namespace Luma {
namespace Resources {
namespace CBufferReadback {
namespace Vulkan {
namespace Vk = Tracking::Vulkan;
using Allocator::Vulkan::MappedBuffer;
using Hooks::Vulkan::ToId;
using Resources::Vulkan::Owned;
using Resources::Vulkan::Owner;

namespace {
constexpr uint64_t WAIT_NS = 2'000'000'000;
constexpr size_t MAX_COPIES = 8; // Of a range at once: more than a game has frames in flight
constexpr size_t MAX_SLOTS = 256;
constexpr uint64_t MAX_IDLE_FRAMES = 60; // A range that wasn't read for longer starts over: its last copy is too old
constexpr VkDeviceSize MAX_POOLED_BYTES = 16 << 20;

// Of the game's command buffers with copies, by a fence that follows them on the queue
struct Submission
{
   VkFence fence = VK_NULL_HANDLE;
   bool done = false;
};

struct Staging
{
   MappedBuffer buffer;
   VkDeviceSize capacity = 0;
};

// What a copy is asked for again by
struct Key
{
   std::shared_ptr<const void> object; // The buffer, or the pipeline that has it bound. Kept: another one may get its handle.
   ShaderStage stage = ShaderStage::Pixel;
   uint32_t set = 0;
   uint32_t binding = 0;
   VkDeviceSize offset = 0;
   VkDeviceSize size = 0;

   bool operator==(const Key&) const = default;
};

struct Slot
{
   Key key;
   std::vector<std::shared_ptr<Copy>> copies; // The oldest first
   uint64_t last_frame = 0;
};
} // namespace

struct DeviceState
{
   std::shared_ptr<Owner> owner;
   std::vector<VkQueueFamilyProperties> families;
   std::atomic<uint32_t> copies = 0; // Alive: nothing is looked up without any

   // Before the owner's, never held with another lock. Nor while a Copy is released, which takes it.
   std::mutex mutex;
   std::vector<std::shared_ptr<Submission>> submissions; // Not known to be done
   std::vector<VkFence> free_fences;
   std::vector<Owned> fences;
   std::vector<Staging> free_staging;
   std::vector<Slot> slots;
   bool closed = false;
};

class Copy
{
public:
   Copy(std::shared_ptr<DeviceState> state, Staging staging, VkDeviceSize size)
       : state(std::move(state)), staging(std::move(staging)), size(size)
   {
      this->state->copies++;
   }

   // The command buffer that made it held it until the GPU was done
   ~Copy()
   {
      state->copies--;
      std::scoped_lock lock(state->mutex);
      VkDeviceSize pooled = staging.capacity;
      for (const Staging& free : state->free_staging)
         pooled += free.capacity;
      if (!state->closed && pooled <= MAX_POOLED_BYTES)
         state->free_staging.push_back(std::move(staging));
   }

   Copy(const Copy&) = delete;
   Copy& operator=(const Copy&) = delete;

   const std::shared_ptr<DeviceState> state;
   Staging staging;
   const VkDeviceSize size;
   // Under the state's mutex from here on
   std::shared_ptr<Submission> submission; // The last one, until its contents are read
   std::vector<std::byte> contents; // Of the last one that was done: the command buffer can be submitted again
   bool submitted = false;
};

namespace {
// Once for each buffer and reason
void Refuse(uint64_t buffer, std::string_view reason)
{
   constexpr size_t MAX_REPORTS = 64; // A game can make a buffer a frame
   static std::mutex mutex;
   static std::unordered_set<std::string> reported;
   std::string message = std::format("Vulkan: the buffer {:#x} can't be read back: {}", buffer, reason);
   std::scoped_lock lock(mutex);
   if (reported.size() < MAX_REPORTS && reported.insert(message).second)
      Log::Warning("{}", message);
}

std::string GetRangeError(VkDeviceSize size, VkDeviceSize offset, VkDeviceSize read)
{
   return read == 0 || offset > size || read > size - offset ? std::format("the {} bytes at {} aren't in its {}", read, offset, size) : std::string();
}

constexpr std::string_view UNKNOWN = "it was destroyed, or it's no buffer of the game's";
constexpr std::string_view NOT_ASKED = "the CPU hasn't mapped it, and the game's module doesn't set Resources::Bindings::Options::read_buffers";

// Reads from what the game pushed or bound. Without a known buffer there's nothing to read: an inline uniform block isn't tracked, so nothing tells it
// from a buffer that is gone.
bool ReadUploaded(const Vk::Objects& objects, const Vk::Descriptor& bound, VkDeviceSize offset, std::span<std::byte> out)
{
   if (const std::string error = bound.buffer ? GetRangeError(bound.range, offset, out.size()) : std::string("it was destroyed, it's no buffer of the game's, or it's an inline uniform block, which isn't read"); !error.empty())
   {
      Refuse(bound.buffer ? ToId(bound.buffer->handle) : 0, error);
      return false;
   }
   return objects.uploads->Read(objects, *bound.buffer, bound.offset + offset, out) != Vk::Uploads::Source::None;
}

// The command buffer and its device, null without the tracking
std::pair<const DeviceDispatch*, Vk::CommandBuffer*> Find(VkCommandBuffer command_buffer)
{
   const DeviceDispatch* dispatch = command_buffer ? Hooks::Vulkan::FindDeviceCached(command_buffer) : nullptr;
   Vk::CommandBuffer* found = dispatch && dispatch->objects ? Vk::FindCommandBuffer(*dispatch, command_buffer) : nullptr;
   return {found ? dispatch : nullptr, found};
}

// Whether any copy waits for the game's commands
bool HasCopies(const DeviceDispatch& dispatch)
{
   return dispatch.readbacks && dispatch.readbacks->copies.load(std::memory_order_relaxed) > 0;
}

// Outside a pass of the game's, or one that is suspended into the next
bool CanCopy(const Vk::CommandBuffer::State& state)
{
   return state.suspended || (!state.in_pass && !state.suspending);
}

bool ReadMapped(const Vk::Buffer& buffer, VkDeviceSize offset, std::span<std::byte> out)
{
   const std::vector<std::byte> bytes = Vk::ReadMapped(buffer, offset, out.size());
   std::ranges::copy(bytes, out.begin());
   return !bytes.empty();
}

std::expected<Staging, VkResult> GetStaging(DeviceState& state, VkDeviceSize size)
{
   const VkDeviceSize capacity = size <= MAX_POOLED_BYTES ? std::max<VkDeviceSize>(std::bit_ceil(size), 256) : size;
   {
      std::scoped_lock lock(state.mutex);
      const auto free = std::ranges::find(state.free_staging, capacity, &Staging::capacity);
      if (free != state.free_staging.end())
      {
         Staging staging = std::move(*free);
         state.free_staging.erase(free);
         return staging;
      }
   }
   // The CPU reads other memory than cached very slowly
   std::expected<MappedBuffer, VkResult> buffer =
      Allocator::Vulkan::CreateMappedBuffer(state.owner, capacity, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
   if (!buffer)
      return std::unexpected(buffer.error());
   return Staging{std::move(*buffer), capacity};
}

// Outside a pass
void MakeCopies(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const Vk::BufferCopy> copies)
{
   Hooks::Scope::Guard scope;
   // The last write can be of any kind, and the staging buffers' own when the command buffer runs again
   const VkMemoryBarrier before = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
   dispatch.functions.CmdPipelineBarrier(
      command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, nullptr, 0, nullptr);
   for (const Vk::BufferCopy& copy : copies)
   {
      const VkBufferCopy region = {copy.offset, 0, copy.target->size};
      dispatch.functions.CmdCopyBuffer(command_buffer, copy.source->handle, copy.target->staging.buffer.handle, 1, &region);
   }
   // The game's next writes come after the copies too, which its own barriers don't know of
   const VkMemoryBarrier after = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
   dispatch.functions.CmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
      &after, 0, nullptr, 0, nullptr);
}

// ---- Under the state's mutex ----

void Poll(DeviceState& state)
{
   std::erase_if(state.submissions, [&](const std::shared_ptr<Submission>& submission) {
      if (state.owner->functions.GetFenceStatus(state.owner->device, submission->fence) != VK_SUCCESS)
         return false;
      submission->done = true;
      state.free_fences.push_back(submission->fence);
      return true;
   });
}

// Takes what the last submission wrote, once it's done
void Collect(Copy& copy)
{
   if (!copy.submission || !copy.submission->done)
      return;
   copy.contents.assign(copy.staging.buffer.data, copy.staging.buffer.data + copy.size);
   copy.submission.reset();
}

std::shared_ptr<Submission> AddSubmission(DeviceState& state)
{
   const Hooks::Vulkan::DeviceFunctions& functions = state.owner->functions;
   auto submission = std::make_shared<Submission>();
   if (!state.free_fences.empty())
   {
      submission->fence = state.free_fences.back();
      if (functions.ResetFences(state.owner->device, 1, &submission->fence) != VK_SUCCESS)
         return nullptr;
      state.free_fences.pop_back();
      return submission;
   }
   const VkFenceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   if (functions.CreateFence(state.owner->device, &info, nullptr, &submission->fence) != VK_SUCCESS)
      return nullptr;
   state.fences.emplace_back(state.owner, &Hooks::Vulkan::DeviceFunctions::DestroyFence, submission->fence);
   return submission;
}

// The copies of `key`, what isn't of use any more goes to `released`
Slot& GetSlot(DeviceState& state, const Key& key, std::vector<std::shared_ptr<Copy>>& released)
{
   const uint64_t frame = Shaders::GetFrame();
   std::erase_if(state.slots, [&](Slot& slot) {
      if (frame - slot.last_frame <= MAX_IDLE_FRAMES)
         return false;
      released.append_range(slot.copies);
      return true;
   });
   auto slot = std::ranges::find(state.slots, key, &Slot::key);
   if (slot == state.slots.end())
   {
      if (state.slots.size() == MAX_SLOTS)
      {
         const auto oldest = std::ranges::min_element(state.slots, {}, &Slot::last_frame);
         released.append_range(oldest->copies);
         state.slots.erase(oldest);
      }
      slot = state.slots.insert(state.slots.end(), Slot{.key = key});
   }
   slot->last_frame = frame;
   return *slot;
}

// ---- Without it ----

// The last copy of `key` that is done, and the next one is recorded
bool ReadCopies(const DeviceDispatch& dispatch, Vk::CommandBuffer& command_buffer, const std::shared_ptr<const Vk::Buffer>& source, VkDeviceSize offset, const Key& key,
   std::span<std::byte> out)
{
   if (!Bindings::GetOptions().read_buffers || !dispatch.readbacks)
   {
      Refuse(ToId(source->handle), NOT_ASKED);
      return false;
   }
   DeviceState& state = *dispatch.readbacks;
   std::vector<std::shared_ptr<Copy>> released;
   bool found = false;
   bool full = false;
   {
      std::scoped_lock lock(state.mutex);
      Poll(state);
      std::vector<std::shared_ptr<Copy>>& copies = GetSlot(state, key, released).copies;
      for (const std::shared_ptr<Copy>& copy : copies)
         Collect(*copy);
      const auto newest = std::ranges::find_last_if(copies, [](const std::shared_ptr<Copy>& copy) { return !copy->contents.empty(); }).begin();
      if (newest != copies.end())
      {
         std::ranges::copy((*newest)->contents, out.begin());
         found = true;
         released.insert(released.end(), copies.begin(), newest);
         copies.erase(copies.begin(), newest);
      }
      // Those of command buffers that were given up
      std::erase_if(copies, [&](const std::shared_ptr<Copy>& copy) {
         if (copy->submitted || copy.use_count() > 1)
            return false;
         released.push_back(copy);
         return true;
      });
      full = copies.size() >= MAX_COPIES;
   }
   if (full)
      return found;
   if (std::shared_ptr<Copy> copy = RecordCopy(dispatch, command_buffer, source, offset, out.size()))
   {
      std::scoped_lock lock(state.mutex);
      GetSlot(state, key, released).copies.push_back(std::move(copy));
   }
   return found;
}

template <typename Barrier>
void AddBarriers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const Barrier> barriers)
{
   for (const Barrier& barrier : barriers)
   {
      if (barrier.srcQueueFamilyIndex == barrier.dstQueueFamilyIndex)
         continue;
      Vk::CommandBuffer* const found = Vk::FindCommandBuffer(dispatch, command_buffer);
      if (!found)
         return;
      std::vector<VkBuffer>& released = found->state.released_buffers;
      std::erase(released, barrier.buffer);
      if (barrier.srcQueueFamilyIndex == found->queue_family)
         released.push_back(barrier.buffer);
   }
}
} // namespace

bool IsNeeded()
{
#if DEVELOPMENT
   return true;
#else
   return Bindings::GetOptions().read_buffers || Effects::MotionVectors::Vulkan::IsConfigured();
#endif
}

void OnCreateDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!IsNeeded() || !dispatch || !dispatch->textures)
      return;
   auto state = std::make_shared<DeviceState>();
   state->owner = Database::Vulkan::GetOwner(*dispatch);
   if (const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch->physical_device))
      state->families = instance->GetQueueFamilies(dispatch->physical_device);
   dispatch->readbacks = std::move(state);
}

void OnDestroyDevice(const DeviceDispatch& dispatch)
{
   if (!dispatch.readbacks)
      return;
   DeviceState& state = *dispatch.readbacks;
   std::vector<Slot> slots;
   std::vector<Staging> staging;
   std::vector<Owned> fences;
   {
      std::scoped_lock lock(state.mutex);
      state.closed = true;
      // The game's work is done, its fences came just before these
      for (const std::shared_ptr<Submission>& submission : state.submissions)
         state.owner->functions.WaitForFences(state.owner->device, 1, &submission->fence, VK_TRUE, WAIT_NS);
      state.submissions.clear();
      state.free_fences.clear();
      slots.swap(state.slots);
      staging.swap(state.free_staging);
      fences.swap(state.fences);
   }
}

BufferRequest::BufferRequest(const VkBufferCreateInfo& game)
    : info(game)
{
   // The usages external memory can have are limited
   if (!IsNeeded() || (info.flags & (VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_PROTECTED_BIT)) ||
      Utils::Vulkan::FindInChain<VkExternalMemoryBufferCreateInfo>(info.pNext, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO))
      return;
   // These replace the other ones. They can only be changed where nothing points to them but the create info: the rest of the chain is the game's.
   const auto* const own = Utils::Vulkan::FindInChain<VkBufferUsageFlags2CreateInfoKHR>(info.pNext, VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR);
   if (!own)
      info.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
   else if (own == info.pNext)
   {
      usage = *own;
      usage.usage |= VK_BUFFER_USAGE_2_TRANSFER_SRC_BIT_KHR;
      info.pNext = &usage;
   }
}

std::string GetCopyError(const Vk::Buffer& buffer, VkDeviceSize offset, VkDeviceSize size)
{
   if (buffer.flags & VK_BUFFER_CREATE_SPARSE_BINDING_BIT)
      return "it's sparse, parts of it may have no memory";
   if (buffer.flags & VK_BUFFER_CREATE_PROTECTED_BIT)
      return "its memory is protected";
   if (!buffer.readable)
      return "it was created without the transfer source usage, which can't be added to its external memory or structure chain";
   if (buffer.memory == VK_NULL_HANDLE)
      return "it has no memory yet";
   return GetRangeError(buffer.size, offset, size);
}

std::shared_ptr<Copy> RecordCopy(const DeviceDispatch& dispatch, Vk::CommandBuffer& command_buffer, const std::shared_ptr<const Vk::Buffer>& source, VkDeviceSize offset,
   VkDeviceSize size)
{
   if (!dispatch.readbacks)
      return nullptr;
   Vk::CommandBuffer::State& state = command_buffer.state;
   const std::vector<VkQueueFamilyProperties>& families = dispatch.readbacks->families;
   constexpr VkQueueFlags COPIES = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
   std::string error = GetCopyError(*source, offset, size);
   if (error.empty() && command_buffer.queue_family < families.size() && !(families[command_buffer.queue_family].queueFlags & COPIES))
      error = std::format("the command buffer's queue family {} makes no copies", command_buffer.queue_family);
   if (error.empty() && std::ranges::contains(state.released_buffers, source->handle))
      error = "the command buffer has released it to another queue family: read it before, or there";
   std::expected<Staging, VkResult> staging = std::unexpected(VK_SUCCESS);
   if (error.empty())
   {
      staging = GetStaging(*dispatch.readbacks, size);
      if (!staging)
         error = std::format("there is no memory for the copy (VkResult {})", int32_t(staging.error()));
   }
   if (!error.empty())
   {
      Refuse(ToId(source->handle), error);
      return nullptr;
   }
   auto copy = std::make_shared<Copy>(dispatch.readbacks, std::move(*staging), size);
   command_buffer.readbacks.push_back(copy);
   const Vk::BufferCopy made = {source, offset, copy};
   if (CanCopy(state))
      MakeCopies(dispatch, command_buffer.handle, {&made, 1});
   else
      state.deferred_copies.push_back(made);
   return copy;
}

void OnEndPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   Vk::CommandBuffer* const found = HasCopies(dispatch) ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr;
   if (!found || found->state.deferred_copies.empty() || !CanCopy(found->state))
      return;
   MakeCopies(dispatch, command_buffer, found->state.deferred_copies);
   found->state.deferred_copies.clear();
}

void OnExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries)
{
   Vk::CommandBuffer* const found = dispatch.readbacks ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr;
   if (!found)
      return;
   for (const VkCommandBuffer secondary : secondaries)
   {
      const std::shared_ptr<const Vk::CommandBuffer> executed = dispatch.objects->command_buffers.Find(secondary);
      if (!executed)
         continue;
      found->readbacks.append_range(executed->readbacks);
      found->state.deferred_copies.append_range(executed->state.deferred_copies);
      found->state.released_buffers.append_range(executed->state.released_buffers);
   }
}

void OnEndCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   Vk::CommandBuffer* const found = HasCopies(dispatch) ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr;
   // The primary one makes those of a pass it began
   if (!found || found->state.inherited_pass)
      return;
   for (const Vk::BufferCopy& copy : std::exchange(found->state.deferred_copies, {}))
   {
      Refuse(ToId(copy.source->handle), "the pass it's read in goes on in another command buffer");
      std::erase(found->readbacks, copy.target);
   }
}

void OnBarriers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkBufferMemoryBarrier> barriers)
{
   if (dispatch.readbacks)
      AddBarriers(dispatch, command_buffer, barriers);
}

void OnBarriers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDependencyInfo& info)
{
   if (dispatch.readbacks)
      AddBarriers(dispatch, command_buffer, std::span(info.pBufferMemoryBarriers, info.bufferMemoryBarrierCount));
}

std::vector<std::shared_ptr<Copy>> OnSubmit(const DeviceDispatch& dispatch, std::span<const VkCommandBuffer> command_buffers)
{
   std::vector<std::shared_ptr<Copy>> copies;
   if (!HasCopies(dispatch))
      return copies;
   for (const VkCommandBuffer command_buffer : command_buffers)
   {
      if (const std::shared_ptr<const Vk::CommandBuffer> found = dispatch.objects->command_buffers.Find(command_buffer))
         copies.append_range(found->readbacks);
   }
   if (copies.empty())
      return copies;
   // One that ran before is about to be written again
   std::scoped_lock lock(dispatch.readbacks->mutex);
   Poll(*dispatch.readbacks);
   for (const std::shared_ptr<Copy>& copy : copies)
   {
      Collect(*copy);
      copy->submission.reset();
   }
   return copies;
}

void OnSubmitted(const DeviceDispatch& dispatch, VkQueue queue, std::span<const std::shared_ptr<Copy>> copies)
{
   if (copies.empty())
      return;
   DeviceState& state = *dispatch.readbacks;
   std::scoped_lock lock(state.mutex);
   const std::shared_ptr<Submission> submission = AddSubmission(state);
   if (!submission)
      return;
   if (dispatch.functions.QueueSubmit(queue, 0, nullptr, submission->fence) != VK_SUCCESS)
   {
      state.free_fences.push_back(submission->fence);
      return;
   }
   state.submissions.push_back(submission);
   for (const std::shared_ptr<Copy>& copy : copies)
   {
      copy->submission = submission;
      copy->submitted = true;
   }
}

bool ReadBytes(VkDevice device, VkBuffer buffer, VkDeviceSize byte_offset, std::span<std::byte> out)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->objects)
      return false;
   const std::shared_ptr<const Vk::Buffer> found = dispatch->objects->buffers.Find(buffer);
   std::string error = found ? GetRangeError(found->size, byte_offset, out.size()) : std::string(UNKNOWN);
   if (error.empty() && !ReadMapped(*found, byte_offset, out))
      error = "the CPU hasn't mapped it: read it on a command buffer";
   if (!error.empty())
      Refuse(ToId(buffer), error);
   return error.empty();
}

bool ReadBytes(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize byte_offset, std::span<std::byte> out)
{
   const auto [dispatch, recorded] = Find(command_buffer);
   if (!recorded)
      return false;
   const std::shared_ptr<const Vk::Buffer> found = dispatch->objects->buffers.Find(buffer);
   if (const std::string error = found ? GetRangeError(found->size, byte_offset, out.size()) : std::string(UNKNOWN); !error.empty())
   {
      Refuse(ToId(buffer), error);
      return false;
   }
   return ReadMapped(*found, byte_offset, out) || ReadCopies(*dispatch, *recorded, found, byte_offset, {.object = found, .offset = byte_offset, .size = out.size()}, out);
}

bool ReadBytes(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t set, uint32_t binding, VkDeviceSize byte_offset, std::span<std::byte> out)
{
   const auto [dispatch, recorded] = Find(command_buffer);
   if (!recorded)
      return false;
   const std::optional<Vk::Descriptor> bound = Database::Vulkan::FindBoundDescriptor(*dispatch, *recorded, stage, set, binding);
   if (!bound || (!bound->buffer && bound->contents.empty()))
      return false;
   const std::string error = GetRangeError(bound->buffer ? bound->range : bound->contents.size(), byte_offset, out.size());
   if (!error.empty())
   {
      Refuse(bound->buffer ? ToId(bound->buffer->handle) : 0, std::format("what is bound of it is smaller, {}", error));
      return false;
   }
   if (!bound->buffer)
   {
      std::memcpy(out.data(), bound->contents.data() + byte_offset, out.size());
      return true;
   }
   const VkDeviceSize offset = bound->offset + byte_offset;
   const Key key = {.object = recorded->state.pipelines[stage == ShaderStage::Compute], .stage = stage, .set = set, .binding = binding, .offset = byte_offset, .size = out.size()};
   return ReadMapped(*bound->buffer, offset, out) || ReadCopies(*dispatch, *recorded, bound->buffer, offset, key, out);
}

bool ReadPushedBytes(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t push_offset, VkDeviceSize byte_offset, std::span<std::byte> out)
{
   const auto [dispatch, recorded] = Find(command_buffer);
   VkDeviceAddress address = 0;
   if (!recorded || recorded->state.push_constants.size() < push_offset + sizeof(address))
      return false;
   std::memcpy(&address, recorded->state.push_constants.data() + push_offset, sizeof(address));
   const Vk::Descriptor bound = dispatch->objects->descriptors.FindBuffer(address);
   if (!bound.buffer)
      return false;
   if (const std::string error = GetRangeError(bound.range, byte_offset, out.size()); !error.empty())
   {
      Refuse(ToId(bound.buffer->handle), error);
      return false;
   }
   const VkDeviceSize offset = bound.offset + byte_offset;
   const Key key = {
      .object = recorded->state.pipelines[stage == ShaderStage::Compute], .stage = stage, .set = UINT32_MAX, .binding = push_offset, .offset = byte_offset, .size = out.size()};
   return ReadMapped(*bound.buffer, offset, out) || ReadCopies(*dispatch, *recorded, bound.buffer, offset, key, out);
}

bool ReadNow(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t set, uint32_t binding, VkDeviceSize byte_offset, std::span<std::byte> out)
{
   const auto [dispatch, recorded] = Find(command_buffer);
   if (!recorded || !dispatch->objects->uploads)
      return false;
   const std::optional<Vk::Descriptor> bound = Database::Vulkan::FindBoundDescriptor(*dispatch, *recorded, stage, set, binding);
   return ReadUploaded(*dispatch->objects, bound.value_or(Vk::Descriptor()), byte_offset, out);
}

bool ReadPushedNow(VkCommandBuffer command_buffer, uint32_t push_offset, VkDeviceSize byte_offset, std::span<std::byte> out)
{
   const auto [dispatch, recorded] = Find(command_buffer);
   VkDeviceAddress address = 0;
   if (!recorded || !dispatch->objects->uploads || recorded->state.push_constants.size() < push_offset + sizeof(address))
      return false;
   std::memcpy(&address, recorded->state.push_constants.data() + push_offset, sizeof(address));
   return ReadUploaded(*dispatch->objects, dispatch->objects->descriptors.FindBuffer(address), byte_offset, out);
}

std::shared_ptr<Copy> RecordCopy(VkCommandBuffer command_buffer, VkBuffer source, VkDeviceSize byte_offset, VkDeviceSize size)
{
   const auto [dispatch, recorded] = Find(command_buffer);
   if (!recorded)
      return nullptr;
   const std::shared_ptr<const Vk::Buffer> found = dispatch->objects->buffers.Find(source);
   if (!found || !Bindings::GetOptions().read_buffers)
   {
      Refuse(ToId(source), found ? NOT_ASKED : UNKNOWN);
      return nullptr;
   }
   return RecordCopy(*dispatch, *recorded, found, byte_offset, size);
}

bool TryReadCopy(const std::shared_ptr<Copy>& copy, std::span<std::byte> out)
{
   if (!copy || out.size() > copy->size)
      return false;
   std::scoped_lock lock(copy->state->mutex);
   if (copy->submission && !copy->state->closed)
   {
      Poll(*copy->state);
      Collect(*copy);
   }
   if (copy->contents.empty())
      return false;
   std::memcpy(out.data(), copy->contents.data(), out.size());
   return true;
}
} // namespace Vulkan
} // namespace CBufferReadback
} // namespace Resources
} // namespace Luma
