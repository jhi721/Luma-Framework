#include "Validation/Vulkan/VulkanProgress.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <memory>
#include <mutex>
#include <ranges>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <utility>

#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "Utils/Vulkan/VulkanMemory.hpp"
#include "Validation/Validation.hpp"
#include "Validation/Vulkan/VulkanValidation.hpp"

namespace Luma {
namespace Validation {
namespace Vulkan {
namespace Progress {
using Hooks::Vulkan::DeviceDispatch;
using Hooks::Vulkan::DeviceFunctions;
using LostDevice::Operation;
using LostDevice::Recording;

namespace {
constexpr uint32_t SLOTS_PER_BLOCK = 4096;
// A queue's that the GPU didn't finish. A game's present waits for the GPU long before it has that many.
constexpr size_t MAX_SUBMITTED = 1024;

// What the GPU writes, a slot per recording
struct Slots
{
   struct Block
   {
      VkBuffer buffer = VK_NULL_HANDLE;
      VkDeviceMemory memory = VK_NULL_HANDLE;
      volatile LostDevice::Progress* values = nullptr;
   };

   struct Slot
   {
      VkBuffer buffer = VK_NULL_HANDLE;
      uint32_t index = 0;
      volatile LostDevice::Progress* values = nullptr;
   };

   std::mutex mutex; // The innermost one
   std::vector<Block> blocks;
   std::vector<Slot> free;
   bool failed = false; // Not tried again
   bool destroyed = false;
};

struct Pool
{
   uint32_t queue_family = 0;
   bool is_marked = false; // Its command buffers can have markers
};

// One that is being recorded, or was. A thread at a time uses it.
struct Recorded
{
   VkCommandPool pool = VK_NULL_HANDLE;
   std::shared_ptr<Recording> recording; // Null before the first
   VkBuffer buffer = VK_NULL_HANDLE; // Of its slot, null without one
   VkDeviceSize offset = 0;
   bool only_secondaries = false; // In a pass whose commands are in secondary command buffers: no other command is allowed
   bool suspends = false; // The dynamic rendering it's in goes on in a later one
   bool is_suspended = false; // Between the two, where no command is allowed

   bool CanMark() const { return buffer != VK_NULL_HANDLE && !only_secondaries && !is_suspended; }
};
} // namespace

struct DeviceState
{
   VkDevice device = VK_NULL_HANDLE;
   DeviceFunctions next; // DeviceDispatch::functions without the redirection
   std::vector<uint32_t> queue_families; // Of the device's queues that can write markers
   std::vector<VkQueueFamilyProperties> families;
   VkPhysicalDeviceMemoryProperties memory = {};
   std::shared_ptr<Slots> slots = std::make_shared<Slots>();

   std::shared_mutex recorded_mutex; // For the maps, not for what is in them
   std::unordered_map<VkCommandPool, Pool> pools;
   std::unordered_map<VkCommandBuffer, Recorded> recorded;

   std::mutex queue_mutex;
   std::unordered_map<VkQueue, LostDevice::Queue> queues;

   // Valid until it's freed
   Recorded* Find(VkCommandBuffer command_buffer)
   {
      std::shared_lock lock(recorded_mutex);
      const auto found = recorded.find(command_buffer);
      return found != recorded.end() ? &found->second : nullptr;
   }
};

namespace {
// With the lock of the slots
void AddBlock(DeviceState& state)
{
   Slots& slots = *state.slots;
   const auto fail = [&](VkResult result) {
      slots.failed = true;
      Log::Error("Vulkan: no memory for the progress of more command buffers ({}), the report of a lost device leaves them out", int(result));
   };
   const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = SLOTS_PER_BLOCK * sizeof(LostDevice::Progress),
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      .sharingMode = state.queue_families.size() > 1 ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
      .queueFamilyIndexCount = uint32_t(state.queue_families.size()),
      .pQueueFamilyIndices = state.queue_families.data()};
   Slots::Block block;
   if (const VkResult result = state.next.CreateBuffer(state.device, &info, nullptr, &block.buffer); result != VK_SUCCESS)
      return fail(result);
   VkMemoryRequirements requirements = {};
   state.next.GetBufferMemoryRequirements(state.device, block.buffer, &requirements);
   constexpr VkMemoryPropertyFlags READABLE = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   VkResult result = Utils::Vulkan::AllocateMemory(state.memory, requirements.size, requirements.memoryTypeBits, {READABLE | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, READABLE}, [&](uint32_t type) {
      const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size, .memoryTypeIndex = type};
      return state.next.AllocateMemory(state.device, &allocate, nullptr, &block.memory);
   });
   void* mapped = nullptr;
   if (result == VK_SUCCESS)
      result = state.next.BindBufferMemory(state.device, block.buffer, block.memory, 0);
   if (result == VK_SUCCESS)
      result = state.next.MapMemory(state.device, block.memory, 0, VK_WHOLE_SIZE, 0, &mapped);
   if (result != VK_SUCCESS)
   {
      state.next.DestroyBuffer(state.device, block.buffer, nullptr);
      state.next.FreeMemory(state.device, block.memory, nullptr);
      return fail(result);
   }
   block.values = static_cast<volatile LostDevice::Progress*>(mapped);
   slots.blocks.push_back(block);
   for (uint32_t i = SLOTS_PER_BLOCK; i-- > 0;)
      slots.free.push_back({.buffer = block.buffer, .index = i, .values = block.values + i});
}

void Restart(volatile LostDevice::Progress& progress)
{
   progress.done = LostDevice::NOT_REACHED;
   progress.begun = LostDevice::NOT_REACHED;
}

// Given back once nobody keeps the recording: the game began the command buffer again or freed it, so the GPU is done with it
void TakeSlot(DeviceState& state, Recorded& recorded)
{
   std::scoped_lock lock(state.slots->mutex);
   if (state.slots->free.empty() && !state.slots->failed && !state.slots->destroyed)
      AddBlock(state);
   if (state.slots->free.empty())
      return;
   const Slots::Slot slot = state.slots->free.back();
   state.slots->free.pop_back();
   Restart(*slot.values);
   recorded.buffer = slot.buffer;
   recorded.offset = slot.index * sizeof(LostDevice::Progress);
   recorded.recording->progress = {slot.values, [slot, owner = std::weak_ptr(state.slots)](volatile LostDevice::Progress*) {
                                      const std::shared_ptr<Slots> slots = owner.lock();
                                      if (!slots)
                                         return;
                                      std::scoped_lock released_lock(slots->mutex);
                                      if (!slots->destroyed)
                                         slots->free.push_back(slot);
                                   }};
}

// All before the next operation is done, once the GPU writes it
void MarkDone(const DeviceState& state, VkCommandBuffer command_buffer, const Recorded& recorded)
{
   Recording& recording = *recorded.recording;
   recording.last_mark = uint32_t(recording.operations.size());
   state.next.CmdWriteBufferMarkerAMD(command_buffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, recorded.buffer, recorded.offset + offsetof(LostDevice::Progress, done), recording.last_mark);
}

enum class Kind : uint8_t
{
   None, // Not an operation
   Draw,
   Dispatch,
   Other,
};

constexpr Kind GetKind(std::string_view group, std::string_view name)
{
   if (!name.starts_with("Cmd"))
      return Kind::None;
   if (group == "Draw")
      return Kind::Draw;
   if (group == "Dispatch")
      return name.starts_with("CmdTraceRays") ? Kind::Other : Kind::Dispatch;
   return group == "Copy" || group == "Clear" || group == "RenderPass" || name == "CmdExecuteCommands" || name.contains("GeneratedCommands") ? Kind::Other : Kind::None;
}

// The game's shader that a call runs, the one it most likely stops in
void SetShader(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, bool compute, Operation& operation)
{
   const Tracking::Vulkan::CommandBuffer* tracked = dispatch.objects ? Tracking::Vulkan::FindCommandBuffer(dispatch, command_buffer) : nullptr;
   const Tracking::Vulkan::Pipeline* pipeline = tracked ? tracked->state.pipelines[compute].get() : nullptr;
   if (!pipeline)
      return;
   constexpr std::array<std::pair<ShaderStage, const char*>, 4> STAGES = {{{ShaderStage::Compute, "cs"}, {ShaderStage::Pixel, "ps"}, {ShaderStage::Mesh, "ms"}, {ShaderStage::Vertex, "vs"}}};
   for (const auto& [stage, name] : STAGES)
   {
      const Shaders::Database::Shader* shader = pipeline->shaders[size_t(stage)];
      if (!shader)
         continue;
      operation.stage = name;
      operation.hash = shader->hash;
      const auto& variant = tracked->state.variants[compute];
      operation.is_replaced = variant && variant->compiled[size_t(stage)];
      return;
   }
}

// What a command changes of where markers can be written. Nothing but for those of a pass.
template <auto Member>
struct Pass
{
   static bool Resumes(const auto&...) { return false; }

   static void Follow(Recorded&, const auto&...) {}
};

template <>
struct Pass<&DeviceFunctions::CmdBeginRenderPass>
{
   static bool Resumes(const auto&...) { return false; }

   static void Follow(Recorded& recorded, const VkRenderPassBeginInfo*, VkSubpassContents contents) { recorded.only_secondaries = contents == VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS; }
};

template <>
struct Pass<&DeviceFunctions::CmdBeginRenderPass2>
{
   static bool Resumes(const auto&...) { return false; }

   static void Follow(Recorded& recorded, const VkRenderPassBeginInfo*, const VkSubpassBeginInfo* info) { recorded.only_secondaries = info->contents == VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS; }
};

template <>
struct Pass<&DeviceFunctions::CmdNextSubpass>
{
   static bool Resumes(const auto&...) { return false; }

   static void Follow(Recorded& recorded, VkSubpassContents contents) { recorded.only_secondaries = contents == VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS; }
};

template <>
struct Pass<&DeviceFunctions::CmdNextSubpass2>
{
   static bool Resumes(const auto&...) { return false; }

   static void Follow(Recorded& recorded, const VkSubpassBeginInfo* info, const VkSubpassEndInfo*) { recorded.only_secondaries = info->contents == VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS; }
};

template <>
struct Pass<&DeviceFunctions::CmdBeginRendering>
{
   static bool Resumes(const VkRenderingInfo* info) { return info->flags & VK_RENDERING_RESUMING_BIT; }

   static void Follow(Recorded& recorded, const VkRenderingInfo* info)
   {
      recorded.is_suspended = false;
      recorded.suspends = info->flags & VK_RENDERING_SUSPENDING_BIT;
      recorded.only_secondaries = (info->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT) && !(info->flags & VK_RENDERING_CONTENTS_INLINE_BIT_EXT);
   }
};

struct PassEnd
{
   static bool Resumes(const auto&...) { return false; }

   static void Follow(Recorded& recorded, const auto&...)
   {
      recorded.is_suspended = std::exchange(recorded.suspends, false);
      recorded.only_secondaries = false;
   }
};

template <>
struct Pass<&DeviceFunctions::CmdEndRenderPass> : PassEnd
{
};

template <>
struct Pass<&DeviceFunctions::CmdEndRenderPass2> : PassEnd
{
};

template <>
struct Pass<&DeviceFunctions::CmdEndRendering> : PassEnd
{
};

template <>
struct Pass<&DeviceFunctions::CmdEndRendering2> : PassEnd
{
};

// In the place of the device's `Member`
template <auto Member, Kind KIND, typename Type = decltype(Member)>
struct Marked;

template <auto Member, Kind KIND, typename... Arguments>
struct Marked<Member, KIND, void (VKAPI_PTR* DeviceFunctions::*)(VkCommandBuffer, Arguments...)>
{
   static inline const char* name = "";

   static void VKAPI_CALL Call(VkCommandBuffer command_buffer, Arguments... arguments)
   {
      const DeviceDispatch* const dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
      if (!dispatch || !dispatch->progress)
         return;
      DeviceState& state = *dispatch->progress;
      const auto function = state.next.*Member;
      Recorded* const recorded = state.Find(command_buffer);
      if (!recorded || !recorded->recording)
         return function(command_buffer, arguments...);
      Recording& recording = *recorded->recording;
      Operation operation = {.name = name, .is_luma = Hooks::Scope::IsActive(), .is_marked = recorded->CanMark() && !Pass<Member>::Resumes(arguments...)};
      if constexpr (KIND == Kind::Draw || KIND == Kind::Dispatch)
      {
         if (!operation.is_luma)
            SetShader(*dispatch, command_buffer, KIND == Kind::Dispatch, operation);
      }
      if (operation.is_marked)
         MarkDone(state, command_buffer, *recorded);
      if constexpr (requires { FollowSecondaries(state, recording, arguments...); })
         FollowSecondaries(state, recording, arguments...);
      recording.operations.push_back(operation);
      if (operation.is_marked)
         state.next.CmdWriteBufferMarkerAMD(command_buffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, recorded->buffer, recorded->offset + offsetof(LostDevice::Progress, begun), uint32_t(recording.operations.size()));
      function(command_buffer, arguments...);
      Pass<Member>::Follow(*recorded, arguments...);
   }

   // Of vkCmdExecuteCommands
   static void FollowSecondaries(DeviceState& state, Recording& recording, uint32_t count, const VkCommandBuffer* command_buffers)
   {
      std::vector<std::shared_ptr<const Recording>>& secondaries = recording.secondaries[uint32_t(recording.operations.size())];
      for (const VkCommandBuffer secondary : std::span(command_buffers, count))
      {
         const Recorded* const found = state.Find(secondary);
         if (found && found->recording)
            secondaries.push_back(found->recording);
      }
   }
};

template <auto Member, Kind KIND>
void Redirect(DeviceFunctions& functions, const char* name)
{
   if constexpr (KIND != Kind::None)
   {
      Marked<Member, KIND>::name = name + std::string_view("Cmd").size();
      if (functions.*Member)
         functions.*Member = &Marked<Member, KIND>::Call;
   }
}

// ---- Command buffers and queues ----

DeviceState* FindState(const void* handle)
{
   const DeviceDispatch* const dispatch = Hooks::Vulkan::FindDeviceCached(handle);
   return dispatch ? dispatch->progress.get() : nullptr;
}

VkResult VKAPI_CALL CreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* info, const VkAllocationCallbacks* allocator, VkCommandPool* pool)
{
   DeviceState* const state = FindState(device);
   if (!state)
      return VK_ERROR_DEVICE_LOST;
   const VkResult result = state->next.CreateCommandPool(device, info, allocator, pool);
   if (result == VK_SUCCESS)
   {
      std::unique_lock lock(state->recorded_mutex);
      state->pools[*pool] = {.queue_family = info->queueFamilyIndex,
         .is_marked = !(info->flags & VK_COMMAND_POOL_CREATE_PROTECTED_BIT) && std::ranges::contains(state->queue_families, info->queueFamilyIndex)};
   }
   return result;
}

void VKAPI_CALL DestroyCommandPool(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks* allocator)
{
   DeviceState* const state = FindState(device);
   if (!state)
      return;
   {
      std::unique_lock lock(state->recorded_mutex);
      state->pools.erase(pool);
      std::erase_if(state->recorded, [&](const auto& entry) {
         if (entry.second.pool != pool)
            return false;
         ForgetName(entry.first);
         return true;
      });
   }
   state->next.DestroyCommandPool(device, pool, allocator);
}

VkResult VKAPI_CALL AllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* command_buffers)
{
   DeviceState* const state = FindState(device);
   if (!state)
      return VK_ERROR_DEVICE_LOST;
   const VkResult result = state->next.AllocateCommandBuffers(device, info, command_buffers);
   if (result == VK_SUCCESS)
   {
      std::unique_lock lock(state->recorded_mutex);
      for (const VkCommandBuffer command_buffer : std::span(command_buffers, info->commandBufferCount))
         state->recorded[command_buffer] = {.pool = info->commandPool};
   }
   return result;
}

void VKAPI_CALL FreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t count, const VkCommandBuffer* command_buffers)
{
   DeviceState* const state = FindState(device);
   if (!state)
      return;
   {
      std::unique_lock lock(state->recorded_mutex);
      for (const VkCommandBuffer command_buffer : std::span(command_buffers, count))
      {
         state->recorded.erase(command_buffer);
         ForgetName(command_buffer);
      }
   }
   state->next.FreeCommandBuffers(device, pool, count, command_buffers);
}

VkResult VKAPI_CALL BeginCommandBuffer(VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo* info)
{
   DeviceState* const state = FindState(command_buffer);
   if (!state)
      return VK_ERROR_DEVICE_LOST;
   const VkResult result = state->next.BeginCommandBuffer(command_buffer, info);
   Recorded* const recorded = result == VK_SUCCESS ? state->Find(command_buffer) : nullptr;
   if (!recorded)
      return result;
   *recorded = {.pool = recorded->pool, .recording = std::make_shared<Recording>()};
   recorded->recording->command_buffer = command_buffer;
   recorded->recording->is_luma = Hooks::Scope::IsActive();
   recorded->recording->is_simultaneous = info->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
   const bool is_marked = [&] {
      std::shared_lock lock(state->recorded_mutex);
      const auto pool = state->pools.find(recorded->pool);
      return pool != state->pools.end() && pool->second.is_marked;
   }();
   if (is_marked)
      TakeSlot(*state, *recorded);
   return result;
}

VkResult VKAPI_CALL EndCommandBuffer(VkCommandBuffer command_buffer)
{
   DeviceState* const state = FindState(command_buffer);
   if (!state)
      return VK_ERROR_DEVICE_LOST;
   const Recorded* const recorded = state->Find(command_buffer);
   if (recorded && recorded->recording && recorded->CanMark())
      MarkDone(*state, command_buffer, *recorded);
   return state->next.EndCommandBuffer(command_buffer);
}

void RestartForSubmit(const Recording& recording)
{
   if (!LostDevice::CanRestart(recording))
      return;
   if (recording.progress)
      Restart(*recording.progress);
   for (const auto& [index, secondaries] : recording.secondaries)
   {
      for (const std::shared_ptr<const Recording>& secondary : secondaries)
         RestartForSubmit(*secondary);
   }
}

template <typename Submit>
VkResult FollowSubmit(DeviceState& state, VkQueue queue, std::span<const VkCommandBuffer> command_buffers, Submit&& submit)
{
   std::vector<std::shared_ptr<const Recording>> recordings;
   for (const VkCommandBuffer command_buffer : command_buffers)
   {
      const Recorded* const recorded = state.Find(command_buffer); // None for the other parts of a split one: they go on with its recording
      if (recorded && recorded->recording)
         recordings.push_back(recorded->recording);
   }
   {
      std::scoped_lock lock(state.queue_mutex);
      for (auto& [handle, other] : state.queues)
         std::erase_if(other.submitted, [&](const auto& submitted) { return LostDevice::CanRestart(*submitted) && std::ranges::contains(recordings, submitted); });
      for (const std::shared_ptr<const Recording>& recording : recordings)
         RestartForSubmit(*recording);
   }
   const VkResult result = submit();
   if (result != VK_SUCCESS)
      return result;
   std::scoped_lock lock(state.queue_mutex);
   LostDevice::Queue& followed = state.queues[queue];
   if (followed.handle == VK_NULL_HANDLE)
   {
      followed.handle = queue;
      const uint32_t family = Hooks::Vulkan::FindQueueFamily(queue);
      const VkQueueFlags flags = family < state.families.size() ? state.families[family].queueFlags : 0;
      followed.kind = flags & VK_QUEUE_GRAPHICS_BIT ? "graphics" : flags & VK_QUEUE_COMPUTE_BIT ? "compute"
         : flags & VK_QUEUE_TRANSFER_BIT                                                        ? "transfer"
                                                                                                : "of another kind";
   }
   for (std::shared_ptr<const Recording>& recording : recordings)
   {
      if (recording->progress && recording->last_mark != LostDevice::NOT_REACHED)
         followed.submitted.push_back(std::move(recording));
      else
         followed.unfollowed++;
   }
   LostDevice::RemoveFinished(followed);
   while (followed.submitted.size() > MAX_SUBMITTED)
      followed.submitted.pop_front();
   return result;
}

VkResult VKAPI_CALL QueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence)
{
   DeviceState* const state = FindState(queue);
   if (!state)
      return VK_ERROR_DEVICE_LOST;
   std::vector<VkCommandBuffer> command_buffers;
   for (const VkSubmitInfo& submit : std::span(submits, count))
      command_buffers.append_range(std::span(submit.pCommandBuffers, submit.commandBufferCount));
   return FollowSubmit(*state, queue, command_buffers, [&] { return state->next.QueueSubmit(queue, count, submits, fence); });
}

VkResult VKAPI_CALL QueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence)
{
   DeviceState* const state = FindState(queue);
   if (!state)
      return VK_ERROR_DEVICE_LOST;
   std::vector<VkCommandBuffer> command_buffers;
   for (const VkSubmitInfo2& submit : std::span(submits, count))
   {
      for (const VkCommandBufferSubmitInfo& info : std::span(submit.pCommandBufferInfos, submit.commandBufferInfoCount))
         command_buffers.push_back(info.commandBuffer);
   }
   return FollowSubmit(*state, queue, command_buffers, [&] { return state->next.QueueSubmit2(queue, count, submits, fence); });
}

std::string GetError(const DeviceDispatch& dispatch)
{
   if (!dispatch.functions.CmdWriteBufferMarkerAMD || !std::ranges::contains(dispatch.creation.extensions, VK_AMD_BUFFER_MARKER_EXTENSION_NAME))
      return "the device has no VK_AMD_buffer_marker";
   return dispatch.creation.device_group ? "the device has several cards" : std::string();
}
} // namespace

void OnCreateDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = WantsDred() ? Hooks::Vulkan::FindDevice(device) : nullptr;
   if (!dispatch)
      return;
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch->physical_device);
   if (!GetError(*dispatch).empty() || !instance || !instance->get_physical_device_memory_properties)
      return;
   const auto state = std::make_shared<DeviceState>();
   state->device = device;
   state->next = dispatch->functions;
   state->families = instance->GetQueueFamilies(dispatch->physical_device);
   instance->get_physical_device_memory_properties(dispatch->physical_device, &state->memory);
   for (const std::vector<uint32_t>* families : {&dispatch->creation.queue_families, &dispatch->creation.other_families})
   {
      for (const uint32_t family : *families)
      {
         constexpr VkQueueFlags MARKED = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
         if (family < state->families.size() && (state->families[family].queueFlags & MARKED) && !std::ranges::contains(state->queue_families, family))
            state->queue_families.push_back(family);
      }
   }
   DeviceFunctions& functions = dispatch->functions;
#define LUMA_REDIRECT(group, name) Redirect<&DeviceFunctions::name, GetKind(#group, #name)>(functions, #name);
   LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_REDIRECT)
#undef LUMA_REDIRECT
   functions.CreateCommandPool = &CreateCommandPool;
   functions.DestroyCommandPool = &DestroyCommandPool;
   functions.AllocateCommandBuffers = &AllocateCommandBuffers;
   functions.FreeCommandBuffers = &FreeCommandBuffers;
   functions.BeginCommandBuffer = &BeginCommandBuffer;
   functions.EndCommandBuffer = &EndCommandBuffer;
   functions.QueueSubmit = &QueueSubmit;
   if (functions.QueueSubmit2)
      functions.QueueSubmit2 = &QueueSubmit2;
   dispatch->progress = state;
}

void OnDestroyDevice(const DeviceDispatch& dispatch)
{
   if (!dispatch.progress)
      return;
   DeviceState& state = *dispatch.progress;
   std::scoped_lock lock(state.slots->mutex);
   state.slots->destroyed = true;
   state.slots->free.clear();
   for (const Slots::Block& block : std::exchange(state.slots->blocks, {}))
   {
      state.next.DestroyBuffer(dispatch.device, block.buffer, nullptr);
      state.next.FreeMemory(dispatch.device, block.memory, nullptr);
   }
}

void NamePass(VkCommandBuffer command_buffer, std::string_view name)
{
   DeviceState* const state = FindState(command_buffer);
   const Recorded* const recorded = state ? state->Find(command_buffer) : nullptr;
   if (!recorded || !recorded->recording)
      return;
   Recording& recording = *recorded->recording;
   recording.passes.emplace_back(name);
   for (Operation& operation : recording.operations | std::views::reverse)
   {
      if (!operation.is_luma || operation.pass != 0)
         break;
      operation.pass = uint32_t(recording.passes.size());
   }
}

std::vector<std::string> Describe(const DeviceDispatch& dispatch, const LostDevice::GetName& get_name)
{
   if (!dispatch.progress)
   {
      const std::string error = GetError(dispatch);
      return {std::format("how far the queues got isn't known: {}", error.empty() ? "it wasn't followed" : error)};
   }
   std::vector<std::string> lines;
   std::scoped_lock lock(dispatch.progress->queue_mutex);
   for (const auto& [handle, queue] : dispatch.progress->queues)
      lines.append_range(LostDevice::Describe(queue, get_name));
   if (lines.empty())
      lines.push_back("nothing was submitted to a queue");
   return lines;
}
} // namespace Progress
} // namespace Vulkan
} // namespace Validation
} // namespace Luma
