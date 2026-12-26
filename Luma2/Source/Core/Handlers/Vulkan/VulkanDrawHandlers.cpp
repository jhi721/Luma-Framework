#include "Handlers/Vulkan/VulkanDrawHandlers.hpp"

#include <functional>
#include <mutex>
#include <optional>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Game/Vulkan/VulkanDrawEvents.hpp"
#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanScaling.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Shaders/Vulkan/VulkanShaderObjects.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanRayTracing.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace MotionVectors = Effects::MotionVectors::Vulkan;
namespace Scaling = Resources::Scaling::Vulkan;
namespace Upgrades = Resources::Upgrade::Vulkan;

namespace {
// Runs `original` with the game's events and what the features do around a draw or a dispatch, of a device with `objects`
void HandleCall(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Vk::Call& call, const std::function<void()>& original)
{
   const bool scales = Scaling::ScalesViewports();
   if (scales)
      Scaling::BeforeCall(dispatch, command_buffer, call.compute);
   if (Upgrades::FollowsCalls(dispatch))
      Upgrades::OnCall(dispatch, command_buffer, call.compute);
   const auto handle = [&](const std::function<void()>& run) {
#if DEVELOPMENT
      Trace::Vulkan::HandleCall(dispatch, command_buffer, call, run);
#else
      Game::DrawEvents::Vulkan::Run(dispatch, command_buffer, call, run);
#endif
   };
   if (call.compute || (!scales && !dispatch.motion_vectors))
      handle(original);
   else
   {
      handle([&] {
         Scaling::BindRects(dispatch, command_buffer);
         MotionVectors::OnDraw(dispatch, command_buffer, call);
         original();
      });
   }
   if (call.compute)
      Vk::OnDispatchWrites(dispatch, command_buffer);
   if (scales)
      Scaling::AfterCall(dispatch, command_buffer, call.compute);
}

// `call`: as the trace and the events show it
template <auto FUNCTION, typename... Arguments>
void RunCall(const DeviceDispatch& dispatch, const Vk::Call& call, VkCommandBuffer command_buffer, Arguments... arguments)
{
   if (Upgrades::IsRefused(dispatch, command_buffer))
      return;
   Variants::BindLuma(dispatch, command_buffer, call.compute);
   const auto original = [&] { (dispatch.functions.*FUNCTION)(command_buffer, arguments...); };
   if (dispatch.objects)
      HandleCall(dispatch, command_buffer, call, std::cref(original)); // By reference: a std::function with what most of them capture would allocate
   else
      original();
}

// Device generated commands name the pipeline they run with, which must be the bound one: a replaced one steps aside for them. Nothing for
// shader objects, whose replaced ones do too, null for the pipelines of an execution set, which aren't replaced.
template <typename Run>
void RunGenerated(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, std::optional<VkPipeline> pipeline, Run&& run)
{
   if (bind_point > VK_PIPELINE_BIND_POINT_COMPUTE)
      return run();
   if (!pipeline)
   {
      const bool replaced = Variants::ShaderObjects::GetVariant(dispatch, command_buffer, bind_point) != nullptr;
      const auto bind = [&](bool original) {
         if (replaced)
            OnBindShaders(dispatch, command_buffer, bind_point, Variants::ShaderObjects::Rebind(dispatch, command_buffer, bind_point, original));
      };
      bind(true);
      Variants::BindLuma(dispatch, command_buffer, bind_point == VK_PIPELINE_BIND_POINT_COMPUTE);
      run();
      bind(false);
      return;
   }
   if (bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS && Upgrades::GetTargetFormats(dispatch, command_buffer))
   {
      static std::once_flag reported;
      std::call_once(reported, [] { Log::Warning("Upgrades: device generated commands can't draw to upgraded images, their pipelines are made for the game's formats: what they draw is lost"); });
      return;
   }
   const bool replaced = *pipeline != VK_NULL_HANDLE && !UsesOriginal(dispatch, command_buffer, bind_point) && Variants::FindVariant(dispatch, command_buffer, bind_point, *pipeline, nullptr);
   if (replaced)
   {
      static std::once_flag reported;
      std::call_once(reported, [] { Log::Warning("Vulkan: device generated commands run the game's shaders, not the replaced ones"); });
      dispatch.functions.CmdBindPipeline(command_buffer, bind_point, *pipeline);
      if (dispatch.objects)
         Vk::OnBindPipeline(dispatch, command_buffer, bind_point, *pipeline, nullptr, {});
      if (Vk::CommandBuffer* const recorded = dispatch.objects ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr)
         Vk::BindSets(dispatch, *recorded, bind_point, nullptr);
   }
   else
      Variants::BindLuma(dispatch, command_buffer, bind_point == VK_PIPELINE_BIND_POINT_COMPUTE);
   run();
   if (replaced)
      BindPipeline(dispatch, command_buffer, bind_point, *pipeline);
}

// What the passes of a callback undid, for a command that reads it without being a draw or a dispatch
void RestoreClobbered(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   if (Vk::CommandBuffer* const recorded = dispatch.objects ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr)
   {
      Hooks::Scope::Guard scope;
      Vk::RestoreClobbered(dispatch, *recorded);
   }
}

// Rays run none of the replaced shaders, and may read the push data that Luma's have. They also read heaps and offsets of descriptor buffers.
template <typename Run>
void RunRays(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, Run&& run)
{
   RestoreClobbered(dispatch, command_buffer);
   const std::optional<Variants::LumaBinding> luma = Variants::RestorePushData(dispatch, command_buffer);
   run();
   if (luma)
      Variants::Bind(dispatch, command_buffer, *luma);
}

VkPipelineBindPoint GetBindPoint(VkShaderStageFlags stages)
{
   return stages == VK_SHADER_STAGE_COMPUTE_BIT        ? VK_PIPELINE_BIND_POINT_COMPUTE
      : (stages & VK_SHADER_STAGE_RAYGEN_BIT_KHR) != 0 ? VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR
                                                       : VK_PIPELINE_BIND_POINT_GRAPHICS;
}

std::optional<VkPipeline> GetPipeline(const VkGeneratedCommandsInfoEXT& info)
{
   for (auto* chain = static_cast<const VkBaseInStructure*>(info.pNext); chain; chain = chain->pNext)
   {
      if (chain->sType == VK_STRUCTURE_TYPE_GENERATED_COMMANDS_PIPELINE_INFO_EXT)
         return reinterpret_cast<const VkGeneratedCommandsPipelineInfoEXT*>(chain)->pipeline;
      if (chain->sType == VK_STRUCTURE_TYPE_GENERATED_COMMANDS_SHADER_INFO_EXT)
         return std::nullopt;
   }
   return VK_NULL_HANDLE;
}
} // namespace

void CmdPreprocessGeneratedCommandsEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkGeneratedCommandsInfoEXT* info, VkCommandBuffer state)
{
   RestoreClobbered(dispatch, state);
   RunGenerated(dispatch, state, GetBindPoint(info->shaderStages), GetPipeline(*info), [&] { dispatch.functions.CmdPreprocessGeneratedCommandsEXT(command_buffer, info, state); });
}

// One call for the trace, of the bound pipeline: what the GPU made of it, and the pipelines it picks from an execution set, aren't known
void CmdExecuteGeneratedCommandsEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 preprocessed, const VkGeneratedCommandsInfoEXT* info)
{
   const auto run = [&] { dispatch.functions.CmdExecuteGeneratedCommandsEXT(command_buffer, preprocessed, info); };
   const VkPipelineBindPoint bind_point = GetBindPoint(info->shaderStages);
   RunGenerated(dispatch, command_buffer, bind_point, GetPipeline(*info), [&] {
      const char* const name =
         info->indirectExecutionSet != VK_NULL_HANDLE ? "vkCmdExecuteGeneratedCommandsEXT (the GPU picks the shaders from a set)" : "vkCmdExecuteGeneratedCommandsEXT";
      if (dispatch.objects && bind_point != VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR)
         return HandleCall(dispatch, command_buffer, {.name = name, .compute = bind_point == VK_PIPELINE_BIND_POINT_COMPUTE, .indirect = true}, run);
#if DEVELOPMENT
      if (dispatch.objects)
         Trace::Vulkan::RecordTraceRays(dispatch, command_buffer, name, {}, true);
#endif
      if (bind_point == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR)
         return RunRays(dispatch, command_buffer, run);
      run();
   });
}

void CmdExecuteGeneratedCommandsNV(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 preprocessed, const VkGeneratedCommandsInfoNV* info)
{
   const auto run = [&] { dispatch.functions.CmdExecuteGeneratedCommandsNV(command_buffer, preprocessed, info); };
   RunGenerated(dispatch, command_buffer, info->pipelineBindPoint, info->pipeline, [&] {
      if (dispatch.objects)
         return HandleCall(dispatch, command_buffer, {.name = "vkCmdExecuteGeneratedCommandsNV", .compute = info->pipelineBindPoint == VK_PIPELINE_BIND_POINT_COMPUTE, .indirect = true}, run);
      run();
   });
}

void CmdDraw(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, uint32_t instances, uint32_t first, uint32_t first_instance)
{
   RunCall<&DeviceFunctions::CmdDraw>(dispatch, {.count = count, .instances = instances, .first = first, .first_instance = first_instance},
      command_buffer, count, instances, first, first_instance);
}

void CmdDrawIndexed(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, uint32_t instances, uint32_t first, int32_t vertex_offset, uint32_t first_instance)
{
   RunCall<&DeviceFunctions::CmdDrawIndexed>(dispatch, {.indexed = true, .count = count, .instances = instances, .first = first, .base_vertex = vertex_offset, .first_instance = first_instance},
      command_buffer, count, instances, first, vertex_offset, first_instance);
}

void CmdDispatch(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t z)
{
   RunCall<&DeviceFunctions::CmdDispatch>(dispatch, {.compute = true, .groups = {x, y, z}}, command_buffer, x, y, z);
}

void CmdDrawIndirect(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride)
{
   RunCall<&DeviceFunctions::CmdDrawIndirect>(dispatch, {.indirect = true, .buffer = buffer, .offset = offset, .draws = draws, .stride = stride},
      command_buffer, buffer, offset, draws, stride);
}

void CmdDrawIndexedIndirect(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride)
{
   RunCall<&DeviceFunctions::CmdDrawIndexedIndirect>(dispatch, {.indexed = true, .indirect = true, .buffer = buffer, .offset = offset, .draws = draws, .stride = stride},
      command_buffer, buffer, offset, draws, stride);
}

void CmdDrawIndirectCount(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride)
{
   RunCall<&DeviceFunctions::CmdDrawIndirectCount>(dispatch, {.indirect = true, .buffer = buffer, .offset = offset, .count_buffer = count_buffer, .count_offset = count_offset, .draws = max_draws, .stride = stride},
      command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride);
}

void CmdDrawIndexedIndirectCount(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride)
{
   RunCall<&DeviceFunctions::CmdDrawIndexedIndirectCount>(dispatch, {.indexed = true, .indirect = true, .buffer = buffer, .offset = offset, .count_buffer = count_buffer, .count_offset = count_offset, .draws = max_draws, .stride = stride},
      command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride);
}

// One call for the trace, as its draws only differ by their ranges: the first one's
void CmdDrawMultiEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t draws, const VkMultiDrawInfoEXT* infos, uint32_t instances, uint32_t first_instance, uint32_t stride)
{
   RunCall<&DeviceFunctions::CmdDrawMultiEXT>(dispatch, {.count = draws ? infos->vertexCount : 0, .instances = instances, .first = draws ? infos->firstVertex : 0, .first_instance = first_instance, .draws = draws, .stride = stride, .multi_draws = infos},
      command_buffer, draws, infos, instances, first_instance, stride);
}

void CmdDrawMultiIndexedEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t draws, const VkMultiDrawIndexedInfoEXT* infos, uint32_t instances, uint32_t first_instance, uint32_t stride, const int32_t* vertex_offset)
{
   const Vk::Call call = {
      .indexed = true,
      .count = draws ? infos->indexCount : 0,
      .instances = instances,
      .first = draws ? infos->firstIndex : 0,
      .base_vertex = vertex_offset ? *vertex_offset : (draws ? infos->vertexOffset : 0),
      .first_instance = first_instance,
      .draws = draws,
      .stride = stride,
      .multi_draws = infos,
      .vertex_offset = vertex_offset,
   };
   RunCall<&DeviceFunctions::CmdDrawMultiIndexedEXT>(dispatch, call, command_buffer, draws, infos, instances, first_instance, stride, vertex_offset);
}

void CmdDrawIndirectByteCountEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t instances, uint32_t first_instance, VkBuffer buffer, VkDeviceSize offset, uint32_t counter_offset, uint32_t stride)
{
   RunCall<&DeviceFunctions::CmdDrawIndirectByteCountEXT>(dispatch, {.indirect = true, .instances = instances, .first_instance = first_instance},
      command_buffer, instances, first_instance, buffer, offset, counter_offset, stride);
}

void CmdDrawMeshTasksEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t z)
{
   RunCall<&DeviceFunctions::CmdDrawMeshTasksEXT>(dispatch, {.groups = {x, y, z}}, command_buffer, x, y, z);
}

void CmdDrawMeshTasksIndirectEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride)
{
   RunCall<&DeviceFunctions::CmdDrawMeshTasksIndirectEXT>(dispatch, {.indirect = true}, command_buffer, buffer, offset, draws, stride);
}

void CmdDrawMeshTasksIndirectCountEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride)
{
   RunCall<&DeviceFunctions::CmdDrawMeshTasksIndirectCountEXT>(dispatch, {.indirect = true}, command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride);
}

void CmdDispatchBase(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t base_x, uint32_t base_y, uint32_t base_z, uint32_t x, uint32_t y, uint32_t z)
{
   RunCall<&DeviceFunctions::CmdDispatchBase>(dispatch, {.compute = true, .groups = {x, y, z}, .base_groups = {base_x, base_y, base_z}},
      command_buffer, base_x, base_y, base_z, x, y, z);
}

void CmdDispatchIndirect(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset)
{
   RunCall<&DeviceFunctions::CmdDispatchIndirect>(dispatch, {.compute = true, .indirect = true}, command_buffer, buffer, offset);
}

void CmdDrawMeshTasksNV(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, uint32_t first)
{
   RunCall<&DeviceFunctions::CmdDrawMeshTasksNV>(dispatch, {.groups = {count, 1, 1}}, command_buffer, count, first);
}

void CmdDrawMeshTasksIndirectNV(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride)
{
   RunCall<&DeviceFunctions::CmdDrawMeshTasksIndirectNV>(dispatch, {.indirect = true}, command_buffer, buffer, offset, draws, stride);
}

void CmdDrawMeshTasksIndirectCountNV(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride)
{
   RunCall<&DeviceFunctions::CmdDrawMeshTasksIndirectCountNV>(dispatch, {.indirect = true}, command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride);
}

// By device address (VK_KHR_device_address_commands)
void CmdDrawIndirect2KHR(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info)
{
   RunCall<&DeviceFunctions::CmdDrawIndirect2KHR>(dispatch, {.indirect = true}, command_buffer, info);
}

void CmdDrawIndexedIndirect2KHR(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info)
{
   RunCall<&DeviceFunctions::CmdDrawIndexedIndirect2KHR>(dispatch, {.indexed = true, .indirect = true}, command_buffer, info);
}

void CmdDrawIndirectCount2KHR(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info)
{
   RunCall<&DeviceFunctions::CmdDrawIndirectCount2KHR>(dispatch, {.indirect = true}, command_buffer, info);
}

void CmdDrawIndexedIndirectCount2KHR(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info)
{
   RunCall<&DeviceFunctions::CmdDrawIndexedIndirectCount2KHR>(dispatch, {.indexed = true, .indirect = true}, command_buffer, info);
}

void CmdDrawMeshTasksIndirect2EXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info)
{
   RunCall<&DeviceFunctions::CmdDrawMeshTasksIndirect2EXT>(dispatch, {.indirect = true}, command_buffer, info);
}

void CmdDrawMeshTasksIndirectCount2EXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info)
{
   RunCall<&DeviceFunctions::CmdDrawMeshTasksIndirectCount2EXT>(dispatch, {.indirect = true}, command_buffer, info);
}

void CmdDispatchIndirect2KHR(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDispatchIndirect2InfoKHR* info)
{
   RunCall<&DeviceFunctions::CmdDispatchIndirect2KHR>(dispatch, {.compute = true, .indirect = true}, command_buffer, info);
}

void CmdTraceRaysKHR(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkStridedDeviceAddressRegionKHR* raygen, const VkStridedDeviceAddressRegionKHR* miss, const VkStridedDeviceAddressRegionKHR* hit, const VkStridedDeviceAddressRegionKHR* callable, uint32_t width, uint32_t height, uint32_t depth)
{
#if DEVELOPMENT
   if (dispatch.objects)
      Trace::Vulkan::RecordTraceRays(dispatch, command_buffer, "vkCmdTraceRaysKHR", {width, height, depth}, false);
#endif
   RunRays(dispatch, command_buffer, [&] { dispatch.functions.CmdTraceRaysKHR(command_buffer, raygen, miss, hit, callable, width, height, depth); });
}

void CmdTraceRaysIndirectKHR(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkStridedDeviceAddressRegionKHR* raygen, const VkStridedDeviceAddressRegionKHR* miss, const VkStridedDeviceAddressRegionKHR* hit, const VkStridedDeviceAddressRegionKHR* callable, VkDeviceAddress size)
{
#if DEVELOPMENT
   if (dispatch.objects)
      Trace::Vulkan::RecordTraceRays(dispatch, command_buffer, "vkCmdTraceRaysIndirectKHR", {}, true);
#endif
   RunRays(dispatch, command_buffer, [&] { dispatch.functions.CmdTraceRaysIndirectKHR(command_buffer, raygen, miss, hit, callable, size); });
}

void CmdTraceRaysIndirect2KHR(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkDeviceAddress arguments)
{
#if DEVELOPMENT
   if (dispatch.objects)
      Trace::Vulkan::RecordTraceRays(dispatch, command_buffer, "vkCmdTraceRaysIndirect2KHR", {}, true);
#endif
   RunRays(dispatch, command_buffer, [&] { dispatch.functions.CmdTraceRaysIndirect2KHR(command_buffer, arguments); });
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
