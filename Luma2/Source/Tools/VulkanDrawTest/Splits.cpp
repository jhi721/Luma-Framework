#include "Splits.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Luma.hpp"
#include "Hooks/Vulkan/VulkanFeatureHooks.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanUpgradesState.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#include "Tracking/Vulkan/VulkanSplits.hpp"

using namespace Luma;
namespace Database = Resources::Database;
namespace Vk = Tracking::Vulkan;
namespace Splits = Tracking::Vulkan::Splits;

namespace {
constexpr std::string_view TAGGED[] = {"split_head", "split_tail"}; // SplitTest.cpp's
bool splits_calls = false;
std::atomic<uint32_t> split_calls = 0;

std::string Split(VkCommandBuffer commands)
{
   const Hooks::Vulkan::DeviceDispatch* dispatch = Hooks::Vulkan::FindDeviceCached(commands);
   Vk::CommandBuffer* recorded = dispatch && dispatch->objects ? Vk::FindCommandBuffer(*dispatch, commands) : nullptr;
   if (!recorded)
      return "Luma doesn't follow it";
   const std::expected<void, std::string> split = Splits::Split(*dispatch, *recorded);
   return split ? "" : split.error();
}
} // namespace

void InitSplits(const char* mode)
{
   Splits::SetEnabled(true);
   splits_calls = std::string_view(mode) != "calls";
   if (splits_calls)
      return;
   for (const std::string_view name : TAGGED)
      Database::RegisterRuntimeTexture(name);
}

bool SplitsCalls()
{
   return splits_calls;
}

void SplitBefore(const Game::Vulkan::Call& call)
{
   if (!splits_calls)
      return;
   const Vk::CommandBuffer* recorded = Vk::FindCommandBuffer(*Hooks::Vulkan::FindDeviceCached(call.command_buffer), call.command_buffer);
   if (!recorded || recorded->secondary || recorded->state.outer_queries > 0 || !Vk::GetPassError(*recorded, VK_PIPELINE_BIND_POINT_COMPUTE).empty())
      return;
   if (!Draw::Vulkan::LeaveRenderPass(call.command_buffer, "a split"))
      return;
   // Check.py reads both
   if (const std::string error = Split(call.command_buffer); !error.empty())
      Log::Error("DrawTest: no split, {}", error);
   else if (++split_calls == 10)
      Log::Info("DrawTest: 10 splits");
}

Game::DrawResult SplitCall(const Game::Vulkan::Call& call)
{
   SplitBefore(call);
   return Game::DrawResult::None;
}

// Why not, empty if it did
extern "C" __declspec(dllexport) const char* LumaSplit(VkCommandBuffer commands)
{
   static std::string error;
   error = Split(commands);
   return error.c_str();
}

// Tags a texture of Luma's in the command buffer, one of TAGGED
extern "C" __declspec(dllexport) bool LumaSplitTag(VkDevice device, VkCommandBuffer commands, const char* name)
{
   const uint64_t hash = Utils::Hash::Name(name);
   if (!Database::GetTexture(device, hash, 4, 4, VK_FORMAT_R16G16B16A16_SFLOAT, 0))
      return false;
   Database::TagResource(commands, hash);
   return true;
}

// Whether a submitted command buffer has the tag
extern "C" __declspec(dllexport) bool LumaSplitIsTagged(VkDevice device, const char* name)
{
   return bool(Database::Vulkan::FindSubmitted(device, Utils::Hash::Name(name)));
}

// ---- With a driver that only writes down what it's told, through the hooks a game's calls take ----

namespace {
std::string failed; // A line each
std::string told;

void Expect(const std::string& what, const auto& found, const auto& wanted)
{
   if (found != wanted)
      failed += std::format("{}:\n  {}\n  instead of\n  {}\n", what, found, wanted);
}

template <typename... Arguments>
void Tell(std::format_string<Arguments...> text, Arguments&&... arguments)
{
   told += std::format(text, std::forward<Arguments>(arguments)...) + "; ";
}

template <typename Handle>
Handle Fake(uint64_t id)
{
   return (Handle)id;
}

// The loader's dispatch key comes first
struct Dispatchable
{
   const void* key = nullptr;
   std::string name;
};

const std::string& GetName(const void* handle)
{
   return static_cast<const Dispatchable*>(handle)->name;
}

int device_key = 0;
std::deque<Dispatchable> handles; // They stay where they are
uint32_t parts = 0; // Luma's command buffers so far
std::string fails; // The function that does

template <typename Handle>
Handle MakeHandle(std::string name)
{
   return reinterpret_cast<Handle>(&handles.emplace_back(&device_key, std::move(name)));
}

VkResult GetResult(std::string_view function)
{
   return fails == function ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
}

std::string Describe(uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes)
{
   std::string text;
   for (uint32_t i = 0; i < count; i++)
      text += std::format(" {}+{}{}", Vk::ToId(buffers[i]), offsets[i], sizes ? std::format(":{}", sizes[i]) : "");
   return text;
}

std::string DescribeChain(const void* chain)
{
   std::string text;
   for (auto* info = static_cast<const VkBaseInStructure*>(chain); info; info = info->pNext)
   {
      switch (info->sType)
      {
      case VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO:
      {
         const auto& values = *reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(info);
         text += " timeline";
         for (const uint64_t value : std::span(values.pWaitSemaphoreValues, values.waitSemaphoreValueCount))
            text += std::format(" wait {}", value);
         for (const uint64_t value : std::span(values.pSignalSemaphoreValues, values.signalSemaphoreValueCount))
            text += std::format(" signal {}", value);
         break;
      }
      case VK_STRUCTURE_TYPE_D3D12_FENCE_SUBMIT_INFO_KHR:
      {
         const auto& values = *reinterpret_cast<const VkD3D12FenceSubmitInfoKHR*>(info);
         text += std::format(" fence {} {}", values.waitSemaphoreValuesCount, values.signalSemaphoreValuesCount);
         break;
      }
      case VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_KHR:
      {
         const auto& keys = *reinterpret_cast<const VkWin32KeyedMutexAcquireReleaseInfoKHR*>(info);
         text += std::format(" mutex {} {}", keys.acquireCount, keys.releaseCount);
         break;
      }
      case VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_NV:
      {
         const auto& keys = *reinterpret_cast<const VkWin32KeyedMutexAcquireReleaseInfoNV*>(info);
         text += std::format(" old mutex {} {}", keys.acquireCount, keys.releaseCount);
         break;
      }
      case VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO:
      {
         const auto& group = *reinterpret_cast<const VkDeviceGroupSubmitInfo*>(info);
         text += " cards";
         for (const uint32_t mask : std::span(group.pCommandBufferDeviceMasks, group.commandBufferCount))
            text += std::format(" {}", mask);
         break;
      }
      case VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV: text += std::format(" present {}", reinterpret_cast<const VkLatencySubmissionPresentIdNV*>(info)->presentID); break;
      case VK_STRUCTURE_TYPE_FRAME_BOUNDARY_EXT: text += " boundary"; break;
      default: text += std::format(" {}", int32_t(info->sType)); break;
      }
   }
   return text;
}

VkResult VKAPI_CALL FakeSubmit(VkQueue, uint32_t count, const VkSubmitInfo* submits, VkFence fence)
{
   for (const VkSubmitInfo& submit : std::span(submits, count))
   {
      std::string text = "batch:";
      for (uint32_t i = 0; i < submit.waitSemaphoreCount; i++)
         text += std::format(" waits {} at {}", Vk::ToId(submit.pWaitSemaphores[i]), submit.pWaitDstStageMask[i]);
      for (const VkCommandBuffer commands : std::span(submit.pCommandBuffers, submit.commandBufferCount))
         text += " " + GetName(commands);
      for (const VkSemaphore semaphore : std::span(submit.pSignalSemaphores, submit.signalSemaphoreCount))
         text += std::format(" signals {}", Vk::ToId(semaphore));
      Tell("{}{}", text, DescribeChain(submit.pNext));
   }
   Tell("fence {}", Vk::ToId(fence));
   return VK_SUCCESS;
}

VkResult VKAPI_CALL FakeSubmit2(VkQueue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence)
{
   for (const VkSubmitInfo2& submit : std::span(submits, count))
   {
      std::string text = "batch:";
      for (const VkSemaphoreSubmitInfo& wait : std::span(submit.pWaitSemaphoreInfos, submit.waitSemaphoreInfoCount))
         text += std::format(" waits {}={}", Vk::ToId(wait.semaphore), wait.value);
      for (const VkCommandBufferSubmitInfo& commands : std::span(submit.pCommandBufferInfos, submit.commandBufferInfoCount))
         text += " " + GetName(commands.commandBuffer);
      for (const VkSemaphoreSubmitInfo& signal : std::span(submit.pSignalSemaphoreInfos, submit.signalSemaphoreInfoCount))
         text += std::format(" signals {}={}", Vk::ToId(signal.semaphore), signal.value);
      Tell("{}{}", text, DescribeChain(submit.pNext));
   }
   Tell("fence {}", Vk::ToId(fence));
   return VK_SUCCESS;
}

PFN_vkVoidFunction VKAPI_CALL GetFakeFunction(VkDevice, const char* name)
{
#define FAKE(name, ...)                                                           \
   {                                                                              \
      "vk" #name, reinterpret_cast<PFN_vkVoidFunction>(PFN_vk##name(__VA_ARGS__)) \
   }
   static const std::map<std::string_view, PFN_vkVoidFunction> FUNCTIONS = {
      FAKE(CreateCommandPool, [](VkDevice, const VkCommandPoolCreateInfo* info, const VkAllocationCallbacks*, VkCommandPool* pool) {
         Tell("pool of {}", info->queueFamilyIndex);
         *pool = Fake<VkCommandPool>(1000 + parts);
         return GetResult("vkCreateCommandPool");
      }),
      FAKE(DestroyCommandPool, [](VkDevice, VkCommandPool, const VkAllocationCallbacks*) { Tell("pool destroyed"); }),
      FAKE(ResetCommandPool, [](VkDevice, VkCommandPool, VkCommandPoolResetFlags) { Tell("pool reset"); return VK_SUCCESS; }),
      FAKE(AllocateCommandBuffers, [](VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer* commands) {
         if (const VkResult result = GetResult("vkAllocateCommandBuffers"); result != VK_SUCCESS)
            return result;
         *commands = MakeHandle<VkCommandBuffer>(std::format("part{}", ++parts));
         return VK_SUCCESS;
      }),
      FAKE(FreeCommandBuffers, [](VkDevice, VkCommandPool, uint32_t, const VkCommandBuffer*) {}),
      FAKE(BeginCommandBuffer, [](VkCommandBuffer commands, const VkCommandBufferBeginInfo* info) {
         Tell("{} begins {}", GetName(commands), info->flags);
         return GetName(commands).starts_with("part") ? GetResult("vkBeginCommandBuffer") : VK_SUCCESS;
      }),
      FAKE(EndCommandBuffer, [](VkCommandBuffer commands) { Tell("{} ends", GetName(commands)); return fails == GetName(commands) ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS; }),
      FAKE(CmdExecuteCommands, [](VkCommandBuffer commands, uint32_t, const VkCommandBuffer*) { Tell("{} executes", GetName(commands)); }),
      FAKE(CmdBindPipeline, [](VkCommandBuffer commands, VkPipelineBindPoint bind_point, VkPipeline pipeline) { Tell("{} pipeline {} {}", GetName(commands), int(bind_point), Vk::ToId(pipeline)); }),
      FAKE(CmdBindIndexBuffer, [](VkCommandBuffer commands, VkBuffer buffer, VkDeviceSize offset, VkIndexType type) {
         Tell("{} index{} {}", GetName(commands), Describe(1, &buffer, &offset, nullptr), int(type));
      }),
      FAKE(CmdBindIndexBuffer2KHR, [](VkCommandBuffer commands, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, VkIndexType type) {
         Tell("{} index{} {}", GetName(commands), Describe(1, &buffer, &offset, &size), int(type));
      }),
      FAKE(CmdBindVertexBuffers, [](VkCommandBuffer commands, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets) {
         Tell("{} vertex {}{}", GetName(commands), first, Describe(count, buffers, offsets, nullptr));
      }),
      FAKE(CmdBindVertexBuffers2, [](VkCommandBuffer commands, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes, const VkDeviceSize* strides) {
         Tell("{} vertex {}{}{}", GetName(commands), first, Describe(count, buffers, offsets, sizes), strides ? std::format(" by {}", strides[0]) : "");
      }),
      FAKE(CmdBindTransformFeedbackBuffersEXT, [](VkCommandBuffer commands, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes) {
         Tell("{} feedback {}{}", GetName(commands), first, Describe(count, buffers, offsets, sizes));
      }),
      FAKE(CmdPushConstants, [](VkCommandBuffer commands, VkPipelineLayout, VkShaderStageFlags, uint32_t offset, uint32_t size, const void*) { Tell("{} constants {}+{}", GetName(commands), offset, size); }),
      FAKE(CmdSetLineWidth, [](VkCommandBuffer commands, float width) { Tell("{} width {}", GetName(commands), width); }),
      FAKE(CmdSetLineStippleEXT, [](VkCommandBuffer commands, uint32_t, uint16_t) { Tell("{} stipple", GetName(commands)); }),
      FAKE(CmdPushDescriptorSetWithTemplateKHR, [](VkCommandBuffer, VkDescriptorUpdateTemplate, VkPipelineLayout, uint32_t, const void*) {}),
      FAKE(CmdBeginQuery, [](VkCommandBuffer, VkQueryPool, uint32_t, VkQueryControlFlags) {}),
      FAKE(CmdEndQuery, [](VkCommandBuffer, VkQueryPool, uint32_t) {}),
      FAKE(CmdBeginConditionalRenderingEXT, [](VkCommandBuffer, const VkConditionalRenderingBeginInfoEXT*) {}),
      FAKE(CmdEndConditionalRenderingEXT, [](VkCommandBuffer) {}),
      FAKE(CmdBeginRendering, [](VkCommandBuffer, const VkRenderingInfo*) {}),
      FAKE(CmdEndRendering, [](VkCommandBuffer) {}),
      FAKE(CmdPipelineBarrier, [](VkCommandBuffer commands, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*, uint32_t, const VkImageMemoryBarrier*) {
         Tell("{} barrier", GetName(commands));
      }),
      FAKE(CmdResetQueryPool, [](VkCommandBuffer commands, VkQueryPool, uint32_t, uint32_t) { Tell("{} resets queries", GetName(commands)); }),
      FAKE(CmdSetEvent2KHR, [](VkCommandBuffer commands, VkEvent, const VkDependencyInfo*) { Tell("{} event", GetName(commands)); }),
      FAKE(CmdFillBuffer, [](VkCommandBuffer commands, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t) { Tell("{} fills", GetName(commands)); }),
      FAKE(CmdBeginVideoCodingKHR, [](VkCommandBuffer, const VkVideoBeginCodingInfoKHR*) {}),
      FAKE(QueueSubmit, &FakeSubmit),
      FAKE(QueueSubmit2, &FakeSubmit2),
   };
#undef FAKE
   const auto found = FUNCTIONS.find(name);
   return found != FUNCTIONS.end() ? found->second : nullptr;
}

template <typename Function>
Function GetHooked(const char* name)
{
   const auto detour = reinterpret_cast<Function>(Hooks::Vulkan::LookupFeatureDetour(name));
   if (!detour)
      failed += std::format("{} isn't hooked\n", name);
   return detour;
}

#define HOOKED(name) const auto name = GetHooked<PFN_##name>(#name)

constexpr VkCommandBufferUsageFlags ONCE = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

struct Device
{
   VkDevice device = MakeHandle<VkDevice>("device");
   VkQueue queue = MakeHandle<VkQueue>("queue");
   VkCommandBuffer commands = MakeHandle<VkCommandBuffer>("game"), secondary = MakeHandle<VkCommandBuffer>("secondary");
   std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch;

   explicit Device(const Hooks::Vulkan::DeviceCreation& creation = {}, VkCommandPoolCreateFlags pool_flags = 0)
   {
      Hooks::Vulkan::RegisterDevice(device, VK_NULL_HANDLE, VK_NULL_HANDLE, nullptr, &GetFakeFunction, 0, creation);
      Vk::OnCreateDevice(device);
      Splits::OnCreateDevice(device);
      dispatch = Hooks::Vulkan::FindDevice(device);
      const VkCommandPool pool = Fake<VkCommandPool>(1);
      Vk::AddCommandPool(*dispatch->objects, pool, {.flags = pool_flags, .queueFamilyIndex = 3});
      Vk::AddCommandBuffers(*dispatch->objects, {.commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1}, &commands);
      Vk::AddCommandBuffers(*dispatch->objects, {.commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY, .commandBufferCount = 1}, &secondary);
      Begin();
   }

   ~Device()
   {
      Vk::OnDestroyDevice(device);
      Splits::OnDestroyDevice(*dispatch);
      Hooks::Vulkan::UnregisterDevice(device);
      fails.clear();
      told.clear();
   }

   VkResult Begin(VkCommandBufferUsageFlags flags = ONCE) const
   {
      HOOKED(vkBeginCommandBuffer);
      const VkCommandBufferBeginInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = flags};
      return vkBeginCommandBuffer(commands, &info);
   }

   void AddPipeline(uint64_t id, const std::vector<VkDynamicState>& dynamic = {}) const
   {
      dispatch->objects->pipelines.Add(Fake<VkPipeline>(id), std::make_shared<Vk::Pipeline>(Vk::Pipeline{.handle = Fake<VkPipeline>(id), .dynamic = Vk::DynamicStates(dynamic)}));
   }
};

// With its number in place of the parts' names, which go on from test to test
std::string TakeTold(uint32_t first)
{
   std::string text = std::exchange(told, {});
   for (uint32_t i = parts; i > first; i--)
   {
      const std::string name = std::format("part{}", i), number = std::format("#{}", i - first);
      for (size_t at = text.find(name); at != std::string::npos; at = text.find(name, at))
         text.replace(at, name.size(), number);
   }
   return text;
}

// All that isn't in the new command buffer, and where the commands go from then on
void CheckState()
{
   const uint32_t first = parts;
   const Device test;
   test.AddPipeline(5, {VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE});
   test.AddPipeline(6);
   test.AddPipeline(7);
   HOOKED(vkCmdBindPipeline);
   HOOKED(vkCmdBindIndexBuffer);
   HOOKED(vkCmdBindIndexBuffer2);
   HOOKED(vkCmdBindVertexBuffers);
   HOOKED(vkCmdBindVertexBuffers2);
   HOOKED(vkCmdBindTransformFeedbackBuffersEXT);
   HOOKED(vkCmdPushConstants);
   HOOKED(vkCmdSetLineWidth);
   HOOKED(vkCmdFillBuffer);
   HOOKED(vkCmdSetEvent2);
   HOOKED(vkCmdResetQueryPool);
   HOOKED(vkCmdExecuteCommands);
   HOOKED(vkEndCommandBuffer);
   const VkBuffer buffers[] = {Fake<VkBuffer>(10), Fake<VkBuffer>(11)};
   constexpr VkDeviceSize OFFSETS[] = {4, 8}, SIZES[] = {64, 128}, STRIDES[] = {16, 16};
   constexpr uint32_t VALUE = 0;
   vkCmdBindPipeline(test.commands, VK_PIPELINE_BIND_POINT_COMPUTE, Fake<VkPipeline>(7));
   vkCmdBindPipeline(test.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, Fake<VkPipeline>(5));
   vkCmdBindIndexBuffer(test.commands, buffers[0], 2, VK_INDEX_TYPE_UINT32);
   vkCmdBindVertexBuffers2(test.commands, 0, 1, buffers, OFFSETS, SIZES, STRIDES);
   vkCmdBindVertexBuffers(test.commands, 3, 1, buffers + 1, OFFSETS + 1);
   vkCmdBindTransformFeedbackBuffersEXT(test.commands, 1, 2, buffers, OFFSETS, SIZES);
   vkCmdPushConstants(test.commands, Fake<VkPipelineLayout>(1), VK_SHADER_STAGE_ALL, 0, sizeof(VALUE), &VALUE);
   vkCmdSetLineWidth(test.commands, 1.f);
   told.clear();
   Expect("the first split", Split(test.commands), std::string());
   Expect("what it binds again", TakeTold(first),
      std::string("pool of 3; #1 begins 1; game ends; #1 index 10+2 1; #1 vertex 0 10+4:64; #1 vertex 3 11+8; #1 feedback 1 10+4:64; #1 feedback 2 11+8:128; "
                  "#1 pipeline 0 5; #1 constants 0+4; #1 width 1; #1 vertex 0 10+4:64 by 16; #1 pipeline 1 7; #1 constants 0+4; "));

   // Commands of each list: hooked, Luma's own, the split ones'
   vkCmdFillBuffer(test.commands, buffers[0], 0, 4, 0);
   vkCmdResetQueryPool(test.commands, VK_NULL_HANDLE, 0, 1);
   vkCmdSetEvent2(test.commands, VK_NULL_HANDLE, nullptr);
   test.dispatch->functions.CmdFillBuffer(test.commands, buffers[0], 0, 4, 0);
   Expect("the commands after it", TakeTold(first), std::string("#1 fills; #1 resets queries; #1 event; #1 fills; "));

   vkCmdBindPipeline(test.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, Fake<VkPipeline>(6)); // With strides of its own
   vkCmdBindIndexBuffer2(test.commands, buffers[1], 4, 8, VK_INDEX_TYPE_UINT16);
   told.clear();
   Expect("the second split", Split(test.commands), std::string());
   Expect("what it binds again", TakeTold(first),
      std::string("#2 begins 1; #1 ends; #2 index 11+4:8 0; #2 vertex 0 10+4:64; #2 vertex 3 11+8; #2 feedback 1 10+4:64; #2 feedback 2 11+8:128; "
                  "#2 pipeline 0 6; #2 constants 0+4; #2 pipeline 1 7; #2 constants 0+4; "));
   vkCmdExecuteCommands(test.commands, 1, &test.secondary);
   told.clear();
   Expect("the third split", Split(test.commands), std::string());
   Expect("nothing is bound again after secondary command buffers", TakeTold(first), std::string("#3 begins 1; #2 ends; "));
   Expect("the end", int(vkEndCommandBuffer(test.commands)), int(VK_SUCCESS));
   Expect("the last part's", TakeTold(first), std::string("#3 ends; "));

   // Recorded again: the parts are, too
   test.Begin(0);
   Expect("the next recording", TakeTold(first), std::string("pool reset; game begins 0; "));
   vkCmdFillBuffer(test.commands, buffers[0], 0, 4, 0);
   Expect("its split", Split(test.commands), std::string());
   Expect("the commands around it", TakeTold(first), std::string("game fills; #1 begins 0; game ends; "));
   Vk::RemoveCommandBuffers(*test.dispatch->objects, {&test.commands, 1});
   Expect("a freed command buffer", TakeTold(first), std::string("pool reset; "));
}

void CheckSubmits()
{
   const uint32_t first = parts;
   const Device test;
   HOOKED(vkEndCommandBuffer);
   HOOKED(vkQueueSubmit);
   HOOKED(vkQueueSubmit2);
   Split(test.commands);
   Split(test.commands);
   vkEndCommandBuffer(test.commands);
   const VkCommandBuffer other = MakeHandle<VkCommandBuffer>("other");
   const VkCommandBuffer command_buffers[] = {other, test.commands, other};
   const VkSemaphore semaphores[] = {Fake<VkSemaphore>(20), Fake<VkSemaphore>(21)};
   constexpr VkPipelineStageFlags STAGES[] = {1, 2};
   constexpr uint64_t VALUES[] = {5, 6};
   const VkBaseInStructure unknown = {.sType = VkStructureType(12345)};
   const VkFrameBoundaryEXT boundary = {.sType = VK_STRUCTURE_TYPE_FRAME_BOUNDARY_EXT, .pNext = &unknown};
   const VkWin32KeyedMutexAcquireReleaseInfoNV old_mutex = {.sType = VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_NV, .pNext = &boundary, .acquireCount = 1, .releaseCount = 1};
   const VkWin32KeyedMutexAcquireReleaseInfoKHR mutex = {.sType = VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_KHR, .pNext = &old_mutex, .acquireCount = 1, .releaseCount = 1};
   const VkD3D12FenceSubmitInfoKHR fence = {.sType = VK_STRUCTURE_TYPE_D3D12_FENCE_SUBMIT_INFO_KHR, .pNext = &mutex, .waitSemaphoreValuesCount = 2, .signalSemaphoreValuesCount = 1};
   const VkLatencySubmissionPresentIdNV present = {.sType = VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV, .pNext = &fence, .presentID = 9};
   const VkTimelineSemaphoreSubmitInfo timeline = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
      .pNext = &present,
      .waitSemaphoreValueCount = 2,
      .pWaitSemaphoreValues = VALUES,
      .signalSemaphoreValueCount = 1,
      .pSignalSemaphoreValues = VALUES + 1};
   const VkSubmitInfo submits[] = {{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                      .pNext = &timeline,
                                      .waitSemaphoreCount = 2,
                                      .pWaitSemaphores = semaphores,
                                      .pWaitDstStageMask = STAGES,
                                      .commandBufferCount = 3,
                                      .pCommandBuffers = command_buffers,
                                      .signalSemaphoreCount = 1,
                                      .pSignalSemaphores = semaphores + 1},
      {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &unknown, .commandBufferCount = 1, .pCommandBuffers = &other, .signalSemaphoreCount = 1, .pSignalSemaphores = semaphores}};
   told.clear();
   vkQueueSubmit(test.queue, 2, submits, Fake<VkFence>(30));
   Expect("the batches of vkQueueSubmit", TakeTold(first),
      std::string("batch: waits 20 at 1 waits 21 at 2 other game timeline wait 5 wait 6 present 9 fence 2 0 mutex 1 0 old mutex 1 0; "
                  "batch: #1 timeline present 9 fence 0 0 mutex 0 0 old mutex 0 0; "
                  "batch: #2 other signals 21 timeline signal 6 present 9 fence 0 1 mutex 0 1 old mutex 0 1 boundary; "
                  "batch: other signals 20 12345; fence 30; "));

   const VkSemaphoreSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = semaphores[0], .value = 5}, signal = {.semaphore = semaphores[1], .value = 6};
   const VkLatencySubmissionPresentIdNV present2 = {.sType = VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV, .presentID = 9};
   const VkCommandBufferSubmitInfo infos[] = {{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = test.commands},
      {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = other}};
   const VkSubmitInfo2 submit2 = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
      .pNext = &present2,
      .waitSemaphoreInfoCount = 1,
      .pWaitSemaphoreInfos = &wait,
      .commandBufferInfoCount = 2,
      .pCommandBufferInfos = infos,
      .signalSemaphoreInfoCount = 1,
      .pSignalSemaphoreInfos = &signal};
   for (const char* const what : {"the batches of vkQueueSubmit2", "the same submitted again"})
   {
      vkQueueSubmit2(test.queue, 1, &submit2, Fake<VkFence>(31));
      Expect(what, TakeTold(first), std::string("batch: waits 20=5 game present 9; batch: #1 present 9; batch: #2 other signals 21=6 present 9; fence 31; "));
   }
}

// Command buffers that mustn't run (Resources::Upgrade::Vulkan::IsRefused)
void CheckRefusedSubmits()
{
   const Device test;
   namespace Upgrade = Resources::Upgrade::Vulkan;
   HOOKED(vkCmdBeginRendering);
   HOOKED(vkCmdEndRendering);
   HOOKED(vkQueueSubmit);
   HOOKED(vkQueueSubmit2);
   const auto pool = Fake<VkCommandPool>(1);
   VkCommandBuffer command_buffers[] = {MakeHandle<VkCommandBuffer>("first"), MakeHandle<VkCommandBuffer>("suspended"), MakeHandle<VkCommandBuffer>("empty"), MakeHandle<VkCommandBuffer>("resumed"), MakeHandle<VkCommandBuffer>("last")};
   const VkCommandBufferAllocateInfo info = {.commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 5};
   test.dispatch->upgrades = std::make_shared<Upgrade::DeviceState>();
   Vk::AddCommandBuffers(*test.dispatch->objects, info, command_buffers);
   Upgrade::AddCommandBuffers(*test.dispatch, info, command_buffers);
   for (const size_t i : {1, 3})
   {
      const VkRenderingInfo rendering = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .flags = VkRenderingFlags(i == 1 ? VK_RENDERING_SUSPENDING_BIT : VK_RENDERING_RESUMING_BIT), .layerCount = 1};
      vkCmdBeginRendering(command_buffers[i], &rendering);
      vkCmdEndRendering(command_buffers[i]);
   }
   constexpr uint32_t MASKS[] = {1, 2, 3, 4, 5};
   const VkLatencySubmissionPresentIdNV present = {.sType = VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV, .presentID = 9};
   const VkDeviceGroupSubmitInfo group = {.sType = VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO, .pNext = &present, .commandBufferCount = 5, .pCommandBufferDeviceMasks = MASKS};
   const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &group, .commandBufferCount = 5, .pCommandBuffers = command_buffers};
   VkCommandBufferSubmitInfo infos[5];
   for (size_t i = 0; i < 5; i++)
      infos[i] = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = command_buffers[i]};
   const VkSubmitInfo2 submit2 = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 5, .pCommandBufferInfos = infos};
   const auto expect = [&](const char* what, size_t refused, const std::string& left, const std::string& cards) {
      Upgrade::DeviceState& state = *test.dispatch->upgrades;
      state.has_refused = true;
      for (size_t i = 0; i < 5; i++)
         state.recordings[command_buffers[i]]->refused = i == refused;
      told.clear();
      vkQueueSubmit(test.queue, 1, &submit, VK_NULL_HANDLE);
      Expect(what, std::exchange(told, {}), std::format("batch:{} cards{} present 9; fence 0; ", left, cards));
      vkQueueSubmit2(test.queue, 1, &submit2, VK_NULL_HANDLE);
      Expect(what, std::exchange(told, {}), std::format("batch:{}; fence 0; ", left));
   };
   expect("a refused command buffer", 0, " suspended empty resumed last", " 2 3 4 5");
   expect("one that suspends a rendering, with the one that resumes it", 1, " first last", " 1 5");
   expect("one that resumes it", 3, " first last", " 1 5");
   expect("one after it", 4, " first suspended empty resumed", " 1 2 3 4");
   Upgrade::RemoveCommandBuffers(*test.dispatch, pool, command_buffers);
   Vk::RemoveCommandBuffers(*test.dispatch->objects, command_buffers);
}

// A command buffer of a device with the handle of one that went with its device
void CheckDevices()
{
   const Device second;
   std::optional<Device> first(std::in_place);
   const VkCommandBuffer commands = first->commands;
   Vk::FindCommandBuffer(*first->dispatch, commands); // This thread keeps it
   first.reset();
   Vk::AddCommandBuffers(*second.dispatch->objects, {.commandPool = Fake<VkCommandPool>(1), .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1}, &commands);
   Expect("a command buffer with the handle of another device's", Vk::FindCommandBuffer(*second.dispatch, commands) == second.dispatch->objects->command_buffers.Find(commands).get(), true);
}

// The semaphores of another process between the parts, after the game's own
void CheckHandoffs()
{
   const uint32_t first = parts;
   const Device test;
   Split(test.commands);
   Split(test.commands);
   told.clear();
   const std::span<const VkCommandBuffer> own = std::span(Vk::FindCommandBuffer(*test.dispatch, test.commands)->parts->handles);
   const auto get_semaphore = [](uint64_t id, uint64_t value) { return Splits::SemaphoreValue{Fake<VkSemaphore>(id), value}; };
   const Splits::Handoff handoffs[] = {{.before_waits = {get_semaphore(40, 1)}, .before_signals = {get_semaphore(41, 2)}, .after_waits = {get_semaphore(42, 3)}, .after_signals = {get_semaphore(43, 4)}},
      {.before_signals = {get_semaphore(41, 5)}, .after_waits = {get_semaphore(42, 6)}}};
   std::string asked;
   const auto get_handoff = [&](VkCommandBuffer part) {
      const size_t i = std::ranges::find(own, part) - own.begin();
      asked += std::to_string(i);
      return &handoffs[i];
   };
   Utils::Vulkan::Arena arena;
   const VkSemaphore semaphores[] = {Fake<VkSemaphore>(20), Fake<VkSemaphore>(21)};
   constexpr VkPipelineStageFlags STAGE = 1;
   constexpr uint64_t VALUES[] = {7, 8};
   const VkTimelineSemaphoreSubmitInfo timeline = {
      .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = VALUES, .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = VALUES + 1};
   VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .waitSemaphoreCount = 1,
      .pWaitSemaphores = semaphores,
      .pWaitDstStageMask = &STAGE,
      .commandBufferCount = 1,
      .pCommandBuffers = &test.commands,
      .signalSemaphoreCount = 1,
      .pSignalSemaphores = semaphores + 1};
   for (const bool is_binary : {true, false})
   {
      submit.pNext = is_binary ? nullptr : &timeline;
      const std::vector<VkSubmitInfo> batches = Splits::GetBatches(*test.dispatch, {&submit, 1}, arena, get_handoff);
      FakeSubmit(test.queue, uint32_t(batches.size()), batches.data(), VK_NULL_HANDLE);
      const int wait = is_binary ? 0 : 7;
      Expect(is_binary ? "a handoff with binary semaphores" : "a handoff with timeline ones", TakeTold(first),
         std::format("batch: waits 20 at 1 waits 40 at 65536 game signals 41 timeline wait {} wait 1 signal 2; "
                     "batch: waits 42 at 65536 #1 signals 43 signals 41 timeline wait 3 signal 4 signal 5; "
                     "batch: waits 42 at 65536 #2 signals 21 timeline wait 6{}; fence 0; ",
            wait, is_binary ? "" : " signal 8"));
   }
   const VkSemaphoreSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = semaphores[0], .value = 7}, signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = semaphores[1], .value = 8};
   const VkCommandBufferSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = test.commands};
   const VkSubmitInfo2 submit2 = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
      .waitSemaphoreInfoCount = 1,
      .pWaitSemaphoreInfos = &wait,
      .commandBufferInfoCount = 1,
      .pCommandBufferInfos = &info,
      .signalSemaphoreInfoCount = 1,
      .pSignalSemaphoreInfos = &signal};
   const std::vector<VkSubmitInfo2> batches = Splits::GetBatches(*test.dispatch, {&submit2, 1}, arena, get_handoff);
   FakeSubmit2(test.queue, uint32_t(batches.size()), batches.data(), VK_NULL_HANDLE);
   Expect("a handoff in vkQueueSubmit2", TakeTold(first),
      std::string("batch: waits 20=7 waits 40=1 game signals 41=2; batch: waits 42=3 #1 signals 43=4 signals 41=5; batch: waits 42=6 #2 signals 21=8; fence 0; "));
   Expect("the parts it was asked for", asked, std::string("010101"));
}

// Nothing may have changed after a refusal
void ExpectRefusal(const std::string& reason, const Device& test, VkCommandBuffer commands = VK_NULL_HANDLE)
{
   told.clear();
   Expect("the reason of a refusal", Split(commands ? commands : test.commands), reason);
   Expect("what it did: " + reason, told, std::string());
}

void CheckRefusals()
{
   {
      const Device test;
      ExpectRefusal("it's a secondary command buffer", test, test.secondary);
      test.Begin(VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT);
      ExpectRefusal("the game may submit it again while it runs", test);
      test.Begin();

      HOOKED(vkCmdBeginQuery);
      HOOKED(vkCmdEndQuery);
      HOOKED(vkCmdBeginConditionalRenderingEXT);
      HOOKED(vkCmdEndConditionalRenderingEXT);
      HOOKED(vkCmdBeginRendering);
      HOOKED(vkCmdEndRendering);
      HOOKED(vkCmdBindPipeline);
      vkCmdBeginQuery(test.commands, VK_NULL_HANDLE, 0, 0);
      ExpectRefusal("a query is active", test);
      vkCmdEndQuery(test.commands, VK_NULL_HANDLE, 0);
      constexpr VkConditionalRenderingBeginInfoEXT CONDITIONAL = {.sType = VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT};
      vkCmdBeginConditionalRenderingEXT(test.commands, &CONDITIONAL);
      ExpectRefusal("conditional rendering is on", test);
      vkCmdEndConditionalRenderingEXT(test.commands);
      const VkRenderingInfo rendering = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .flags = VK_RENDERING_SUSPENDING_BIT, .layerCount = 1};
      vkCmdBeginRendering(test.commands, &rendering);
      ExpectRefusal("it's in a render pass", test);
      vkCmdEndRendering(test.commands);
      ExpectRefusal("it's between two parts of a suspended dynamic rendering", test);

      test.Begin();
      test.AddPipeline(1, {VK_DYNAMIC_STATE_LINE_STIPPLE_EXT});
      vkCmdBindPipeline(test.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, Fake<VkPipeline>(1));
      ExpectRefusal(std::format("the game's pipeline has a dynamic state Luma doesn't follow (VkDynamicState {})", int(VK_DYNAMIC_STATE_LINE_STIPPLE_EXT)), test);
      test.Begin();
      vkCmdBindPipeline(test.commands, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, Fake<VkPipeline>(1));
      ExpectRefusal("the game called a command for a ray tracing pipeline, which can't be done again", test);
      test.Begin();
      const auto update_template = Fake<VkDescriptorUpdateTemplate>(1);
      test.dispatch->objects->update_templates.Add(update_template, std::make_shared<Vk::UpdateTemplate>(Vk::UpdateTemplate{.bind_point = VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR}));
      HOOKED(vkCmdPushDescriptorSetWithTemplateKHR);
      vkCmdPushDescriptorSetWithTemplateKHR(test.commands, update_template, Fake<VkPipelineLayout>(1), 0, nullptr);
      ExpectRefusal("the game called a command for a ray tracing pipeline, which can't be done again", test);
      // The core name and the extensions'
      for (const char* name : {"vkCmdSetLineStipple", "vkCmdSetLineStippleKHR", "vkCmdSetLineStippleEXT"})
      {
         test.Begin();
         if (const auto set = GetHooked<PFN_vkCmdSetLineStippleEXT>(name))
            set(test.commands, 1, 1);
         ExpectRefusal("the game called vkCmdSetLineStipple, which can't be done again", test);
      }
      test.Begin();

      Vk::CommandBuffer& recorded = *Vk::FindCommandBuffer(*test.dispatch, test.commands);
      const uint32_t family = std::exchange(recorded.queue_family, UINT32_MAX);
      ExpectRefusal("its pool was made before Luma's hooks", test);
      recorded.queue_family = family;
   }
   ExpectRefusal("it's a protected command buffer", Device({}, VK_COMMAND_POOL_CREATE_PROTECTED_BIT));
   ExpectRefusal("the device has several cards", Device({.device_group = true}));

   // The driver has no memory
   const uint32_t first = parts;
   HOOKED(vkCmdFillBuffer);
   HOOKED(vkEndCommandBuffer);
   const auto expect_failure = [&](const char* function, const char* reason) {
      const Device test;
      fails = function;
      Expect(std::format("a split when {} fails", function), Split(test.commands), std::string(reason));
      fails.clear();
      told.clear();
      vkCmdFillBuffer(test.commands, VK_NULL_HANDLE, 0, 4, 0);
      Expect("the next command", TakeTold(first), std::string("game fills; "));
      Expect("the next split", Split(test.commands), std::string());
   };
   expect_failure("vkCreateCommandPool", "no command pool could be made");
   expect_failure("vkAllocateCommandBuffers", "no command buffer could be begun (-2)");
   expect_failure("vkBeginCommandBuffer", "no command buffer could be begun (-2)");
   {
      const Device test;
      fails = "game";
      Expect("a split when the end of the first part fails", Split(test.commands), std::string());
      Expect("the end tells it", int(vkEndCommandBuffer(test.commands)), int(VK_ERROR_OUT_OF_HOST_MEMORY));
      fails.clear();
      test.Begin();
      Split(test.commands);
      Expect("the next recording's end", int(vkEndCommandBuffer(test.commands)), int(VK_SUCCESS));
   }

   // Last: the names that the game asked for stay
   const Device test;
   Hooks::Vulkan::ReportUnfollowed("vkCmdNothingHasKHR");
   Hooks::Vulkan::ReportUnfollowed("vkCmdFillBuffer");
   Expect("a split when the game asked for a command that the device hasn't", Split(test.commands), std::string());
   Hooks::Vulkan::ReportUnfollowed("vkCmdBeginVideoCodingKHR");
   ExpectRefusal("the game may call vkCmdBeginVideoCodingKHR, which Luma doesn't know", test);
}
} // namespace

// Empty, or a text for each failure
extern "C" __declspec(dllexport) const char* LumaSplitCheck()
{
   failed.clear();
   CheckState();
   CheckSubmits();
   CheckRefusedSubmits();
   CheckDevices();
   CheckHandoffs();
   CheckRefusals();
   return failed.c_str();
}
