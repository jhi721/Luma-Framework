#include <functional>
#include <mutex>
#include <optional>

#include "Handlers/Vulkan/VulkanDrawHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanUnmovedDetours.hpp"
#include "Log/Log.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanRayTracing.hpp"
#endif

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
// Device generated commands name the pipeline they run with, which must be the bound one: a replaced one steps aside for them. Nothing for
// shader objects, whose replaced ones do too, null for the pipelines of an execution set, which aren't replaced.
template <typename Run>
void RunGenerated(const Context& context, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, std::optional<VkPipeline> pipeline, Run&& run)
{
   if (!context.from_game || bind_point > VK_PIPELINE_BIND_POINT_COMPUTE)
      return run();
   if (!pipeline)
   {
      const bool replaced = Variants::ShaderObjects::GetVariant(*context.dispatch, command_buffer, bind_point) != nullptr;
      const auto bind = [&](bool original) {
         if (replaced)
            Handlers::Vulkan::OnBindShaders(*context.dispatch, command_buffer, bind_point, Variants::ShaderObjects::Rebind(*context.dispatch, command_buffer, bind_point, original));
      };
      bind(true);
      Variants::BindLuma(*context.dispatch, command_buffer, bind_point == VK_PIPELINE_BIND_POINT_COMPUTE);
      run();
      bind(false);
      return;
   }
   if (bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS && Upgrades::GetTargetFormats(*context.dispatch, command_buffer))
   {
      static std::once_flag reported;
      std::call_once(reported, [] { Log::Warning("Upgrades: device generated commands can't draw to upgraded images, their pipelines are made for the game's formats: what they draw is lost"); });
      return;
   }
   const bool replaced = *pipeline != VK_NULL_HANDLE && !Handlers::Vulkan::UsesOriginal(*context.dispatch, command_buffer, bind_point) && Variants::FindVariant(*context.dispatch, command_buffer, bind_point, *pipeline, nullptr);
   if (replaced)
   {
      static std::once_flag reported;
      std::call_once(reported, [] { Log::Warning("Vulkan: device generated commands run the game's shaders, not the replaced ones"); });
      context->functions.CmdBindPipeline(command_buffer, bind_point, *pipeline);
      LUMA_FOLLOW(Vk::OnBindPipeline(*context.dispatch, command_buffer, bind_point, *pipeline, nullptr, {}))
      if (Vk::CommandBuffer* recorded = context.followed ? Vk::FindCommandBuffer(*context.dispatch, command_buffer) : nullptr)
         Vk::BindSets(*context.dispatch, *recorded, bind_point, nullptr);
   }
   else
      Variants::BindLuma(*context.dispatch, command_buffer, bind_point == VK_PIPELINE_BIND_POINT_COMPUTE);
   run();
   if (replaced)
      Handlers::Vulkan::BindPipeline(*context.dispatch, command_buffer, bind_point, *pipeline);
}

// What the passes of a callback undid, for a command that reads it without being a draw or a dispatch
void RestoreClobbered(const Context& context, VkCommandBuffer command_buffer)
{
   if (Vk::CommandBuffer* recorded = context.followed ? Vk::FindCommandBuffer(*context.dispatch, command_buffer) : nullptr)
   {
      Scope::Guard scope;
      Vk::RestoreClobbered(*context.dispatch, *recorded);
   }
}

// Rays run none of the replaced shaders, and may read the push data that Luma's have. They also read heaps and offsets of descriptor buffers.
template <typename Run>
void RunRays(const Context& context, VkCommandBuffer command_buffer, Run&& run)
{
   RestoreClobbered(context, command_buffer);
   const std::optional<Variants::LumaBinding> luma = context.from_game ? Variants::RestorePushData(*context.dispatch, command_buffer) : std::nullopt;
   run();
   if (luma)
      Variants::Bind(*context.dispatch, command_buffer, *luma);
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

void VKAPI_CALL DetourCmdPreprocessGeneratedCommandsEXT(VkCommandBuffer command_buffer, const VkGeneratedCommandsInfoEXT* info, VkCommandBuffer state)
{
   LUMA_CONTEXT(command_buffer)
   RestoreClobbered(context, state);
   RunGenerated(context, state, GetBindPoint(info->shaderStages), GetPipeline(*info), [&] { context->functions.CmdPreprocessGeneratedCommandsEXT(command_buffer, info, state); });
}

// One call for the trace, of the bound pipeline: what the GPU made of it, and the pipelines it picks from an execution set, aren't known
void VKAPI_CALL DetourCmdExecuteGeneratedCommandsEXT(VkCommandBuffer command_buffer, VkBool32 preprocessed, const VkGeneratedCommandsInfoEXT* info)
{
   LUMA_CONTEXT(command_buffer)
   const auto run = [&] { context->functions.CmdExecuteGeneratedCommandsEXT(command_buffer, preprocessed, info); };
   const VkPipelineBindPoint bind_point = GetBindPoint(info->shaderStages);
   RunGenerated(context, command_buffer, bind_point, GetPipeline(*info), [&] {
      const char* const name =
         info->indirectExecutionSet != VK_NULL_HANDLE ? "vkCmdExecuteGeneratedCommandsEXT (the GPU picks the shaders from a set)" : "vkCmdExecuteGeneratedCommandsEXT";
      if (context.followed && bind_point != VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR)
         return Handlers::Vulkan::HandleCall(*context.dispatch, command_buffer, {.name = name, .compute = bind_point == VK_PIPELINE_BIND_POINT_COMPUTE, .indirect = true}, run);
      LUMA_FOLLOW(LUMA_TRACE(Trace::Vulkan::RecordTraceRays(*context.dispatch, command_buffer, name, {}, true)))
      if (bind_point == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR)
         return RunRays(context, command_buffer, run);
      run();
   });
}

void VKAPI_CALL DetourCmdExecuteGeneratedCommandsNV(VkCommandBuffer command_buffer, VkBool32 preprocessed, const VkGeneratedCommandsInfoNV* info)
{
   LUMA_CONTEXT(command_buffer)
   const auto run = [&] { context->functions.CmdExecuteGeneratedCommandsNV(command_buffer, preprocessed, info); };
   RunGenerated(context, command_buffer, info->pipelineBindPoint, info->pipeline, [&] {
      if (context.followed)
         return Handlers::Vulkan::HandleCall(*context.dispatch, command_buffer,
            {.name = "vkCmdExecuteGeneratedCommandsNV", .compute = info->pipelineBindPoint == VK_PIPELINE_BIND_POINT_COMPUTE, .indirect = true}, run);
      run();
   });
}

void VKAPI_CALL DetourCmdDraw(VkCommandBuffer command_buffer, uint32_t count, uint32_t instances, uint32_t first, uint32_t first_instance)
{
   PassToHandler<&DeviceFunctions::CmdDraw, &Handlers::Vulkan::CmdDraw>(command_buffer, count, instances, first, first_instance);
}

void VKAPI_CALL DetourCmdDrawIndexed(VkCommandBuffer command_buffer, uint32_t count, uint32_t instances, uint32_t first, int32_t vertex_offset, uint32_t first_instance)
{
   PassToHandler<&DeviceFunctions::CmdDrawIndexed, &Handlers::Vulkan::CmdDrawIndexed>(command_buffer, count, instances, first, vertex_offset, first_instance);
}

void VKAPI_CALL DetourCmdDispatch(VkCommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t z)
{
   PassToHandler<&DeviceFunctions::CmdDispatch, &Handlers::Vulkan::CmdDispatch>(command_buffer, x, y, z);
}

// The last argument is the call as the trace shows it. By reference: a std::function with what most of them capture would allocate.
#define LUMA_CALL_DETOUR(name, parameters, arguments, ...)                                           \
   void VKAPI_CALL Detour##name parameters                                                           \
   {                                                                                                 \
      LUMA_CONTEXT(command_buffer)                                                                   \
      const auto original = [&] { context->functions.name arguments; };                              \
      const Vk::Call call = __VA_ARGS__;                                                             \
      if (context.from_game && Upgrades::IsRefused(*context.dispatch, command_buffer))               \
         return;                                                                                     \
      if (context.from_game)                                                                         \
         Variants::BindLuma(*context.dispatch, command_buffer, call.compute);                        \
      if (context.followed)                                                                          \
         Handlers::Vulkan::HandleCall(*context.dispatch, command_buffer, call, std::cref(original)); \
      else                                                                                           \
         original();                                                                                 \
   }

LUMA_CALL_DETOUR(CmdDrawIndirect, (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride),
   (command_buffer, buffer, offset, draws, stride), {.indirect = true, .buffer = buffer, .offset = offset, .draws = draws, .stride = stride})
LUMA_CALL_DETOUR(CmdDrawIndexedIndirect, (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride),
   (command_buffer, buffer, offset, draws, stride), {.indexed = true, .indirect = true, .buffer = buffer, .offset = offset, .draws = draws, .stride = stride})
LUMA_CALL_DETOUR(CmdDrawIndirectCount,
   (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride),
   (command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride),
   {.indirect = true, .buffer = buffer, .offset = offset, .count_buffer = count_buffer, .count_offset = count_offset, .draws = max_draws, .stride = stride})
LUMA_CALL_DETOUR(CmdDrawIndexedIndirectCount,
   (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride),
   (command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride),
   {.indexed = true, .indirect = true, .buffer = buffer, .offset = offset, .count_buffer = count_buffer, .count_offset = count_offset, .draws = max_draws, .stride = stride})
// One call for the trace, as its draws only differ by their ranges: the first one's
LUMA_CALL_DETOUR(CmdDrawMultiEXT,
   (VkCommandBuffer command_buffer, uint32_t draws, const VkMultiDrawInfoEXT* infos, uint32_t instances, uint32_t first_instance, uint32_t stride),
   (command_buffer, draws, infos, instances, first_instance, stride),
   {.count = draws ? infos->vertexCount : 0, .instances = instances, .first = draws ? infos->firstVertex : 0, .first_instance = first_instance, .draws = draws, .stride = stride, .multi_draws = infos})
LUMA_CALL_DETOUR(CmdDrawMultiIndexedEXT,
   (VkCommandBuffer command_buffer, uint32_t draws, const VkMultiDrawIndexedInfoEXT* infos, uint32_t instances, uint32_t first_instance, uint32_t stride,
      const int32_t* vertex_offset),
   (command_buffer, draws, infos, instances, first_instance, stride, vertex_offset),
   {.indexed = true,
      .count = draws ? infos->indexCount : 0,
      .instances = instances,
      .first = draws ? infos->firstIndex : 0,
      .base_vertex = vertex_offset ? *vertex_offset : (draws ? infos->vertexOffset : 0),
      .first_instance = first_instance,
      .draws = draws,
      .stride = stride,
      .multi_draws = infos,
      .vertex_offset = vertex_offset})
LUMA_CALL_DETOUR(CmdDrawIndirectByteCountEXT,
   (VkCommandBuffer command_buffer, uint32_t instances, uint32_t first_instance, VkBuffer buffer, VkDeviceSize offset, uint32_t counter_offset, uint32_t stride),
   (command_buffer, instances, first_instance, buffer, offset, counter_offset, stride), {.indirect = true, .instances = instances, .first_instance = first_instance})
LUMA_CALL_DETOUR(CmdDrawMeshTasksEXT, (VkCommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t z), (command_buffer, x, y, z), {.groups = {x, y, z}})
LUMA_CALL_DETOUR(CmdDrawMeshTasksIndirectEXT, (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride),
   (command_buffer, buffer, offset, draws, stride), {.indirect = true})
LUMA_CALL_DETOUR(CmdDrawMeshTasksIndirectCountEXT,
   (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride),
   (command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride), {.indirect = true})
LUMA_CALL_DETOUR(CmdDispatchBase,
   (VkCommandBuffer command_buffer, uint32_t base_x, uint32_t base_y, uint32_t base_z, uint32_t x, uint32_t y, uint32_t z),
   (command_buffer, base_x, base_y, base_z, x, y, z), {.compute = true, .groups = {x, y, z}, .base_groups = {base_x, base_y, base_z}})
LUMA_CALL_DETOUR(CmdDispatchIndirect, (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset), (command_buffer, buffer, offset),
   {.compute = true, .indirect = true})
LUMA_CALL_DETOUR(CmdDrawMeshTasksNV, (VkCommandBuffer command_buffer, uint32_t count, uint32_t first), (command_buffer, count, first), {.groups = {count, 1, 1}})
LUMA_CALL_DETOUR(CmdDrawMeshTasksIndirectNV, (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride),
   (command_buffer, buffer, offset, draws, stride), {.indirect = true})
LUMA_CALL_DETOUR(CmdDrawMeshTasksIndirectCountNV,
   (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride),
   (command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride), {.indirect = true})
// By device address (VK_KHR_device_address_commands)
LUMA_CALL_DETOUR(CmdDrawIndirect2KHR, (VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info), (command_buffer, info), {.indirect = true})
LUMA_CALL_DETOUR(CmdDrawIndexedIndirect2KHR, (VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info), (command_buffer, info), {.indexed = true, .indirect = true})
LUMA_CALL_DETOUR(CmdDrawIndirectCount2KHR, (VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info), (command_buffer, info), {.indirect = true})
LUMA_CALL_DETOUR(CmdDrawIndexedIndirectCount2KHR, (VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info), (command_buffer, info),
   {.indexed = true, .indirect = true})
LUMA_CALL_DETOUR(CmdDrawMeshTasksIndirect2EXT, (VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info), (command_buffer, info), {.indirect = true})
LUMA_CALL_DETOUR(CmdDrawMeshTasksIndirectCount2EXT, (VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info), (command_buffer, info), {.indirect = true})
LUMA_CALL_DETOUR(CmdDispatchIndirect2KHR, (VkCommandBuffer command_buffer, const VkDispatchIndirect2InfoKHR* info), (command_buffer, info), {.compute = true, .indirect = true})
#undef LUMA_CALL_DETOUR

// As LUMA_COMMAND_DETOUR
#define LUMA_RAYS_DETOUR(name, parameters, arguments, ...)                          \
   void VKAPI_CALL Detour##name parameters                                          \
   {                                                                                \
      LUMA_CONTEXT(command_buffer)                                                  \
      LUMA_EVENT(name, LUMA_UNWRAP arguments)                                       \
      LUMA_FOLLOW(__VA_ARGS__)                                                      \
      RunRays(context, command_buffer, [&] { context->functions.name arguments; }); \
   }

LUMA_RAYS_DETOUR(CmdTraceRaysKHR,
   (VkCommandBuffer command_buffer, const VkStridedDeviceAddressRegionKHR* raygen, const VkStridedDeviceAddressRegionKHR* miss, const VkStridedDeviceAddressRegionKHR* hit,
      const VkStridedDeviceAddressRegionKHR* callable, uint32_t width, uint32_t height, uint32_t depth),
   (command_buffer, raygen, miss, hit, callable, width, height, depth),
   LUMA_TRACE(Trace::Vulkan::RecordTraceRays(*context.dispatch, command_buffer, "vkCmdTraceRaysKHR", {width, height, depth}, false)))
LUMA_RAYS_DETOUR(CmdTraceRaysIndirectKHR,
   (VkCommandBuffer command_buffer, const VkStridedDeviceAddressRegionKHR* raygen, const VkStridedDeviceAddressRegionKHR* miss, const VkStridedDeviceAddressRegionKHR* hit,
      const VkStridedDeviceAddressRegionKHR* callable, VkDeviceAddress size),
   (command_buffer, raygen, miss, hit, callable, size), LUMA_TRACE(Trace::Vulkan::RecordTraceRays(*context.dispatch, command_buffer, "vkCmdTraceRaysIndirectKHR", {}, true)))
LUMA_RAYS_DETOUR(CmdTraceRaysIndirect2KHR, (VkCommandBuffer command_buffer, VkDeviceAddress arguments), (command_buffer, arguments),
   LUMA_TRACE(Trace::Vulkan::RecordTraceRays(*context.dispatch, command_buffer, "vkCmdTraceRaysIndirect2KHR", {}, true)))

#undef LUMA_RAYS_DETOUR
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
