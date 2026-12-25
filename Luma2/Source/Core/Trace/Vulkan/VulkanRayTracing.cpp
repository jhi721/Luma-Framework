#include "Trace/Vulkan/VulkanRayTracing.hpp"

#if DEVELOPMENT
#include <format>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanStats.hpp"
#include "Utils/Hash.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"

namespace Luma {
namespace Trace {
namespace Vulkan {
namespace {
std::string_view GetStageName(VkShaderStageFlagBits stage)
{
   switch (stage)
   {
   case VK_SHADER_STAGE_RAYGEN_BIT_KHR: return "ray generation";
   case VK_SHADER_STAGE_ANY_HIT_BIT_KHR: return "any hit";
   case VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR: return "closest hit";
   case VK_SHADER_STAGE_MISS_BIT_KHR: return "miss";
   case VK_SHADER_STAGE_INTERSECTION_BIT_KHR: return "intersection";
   case VK_SHADER_STAGE_CALLABLE_BIT_KHR: return "callable";
   default: return "unknown";
   }
}

uint32_t FindHash(const Objects& objects, const VkPipelineShaderStageCreateInfo& stage)
{
   if (const std::shared_ptr<const uint32_t> hash = objects.ray_modules.Find(stage.module))
      return *hash;
   if (const auto* code = Utils::Vulkan::FindInChain<VkShaderModuleCreateInfo>(stage.module == VK_NULL_HANDLE ? stage.pNext : nullptr, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO))
      return Utils::Hash::CRC32({reinterpret_cast<const uint8_t*>(code->pCode), code->codeSize});
   return 0;
}

std::vector<Capture::Shader> DescribeShaders(const Objects& objects, const VkRayTracingPipelineCreateInfoKHR& info)
{
   std::vector<Capture::Shader> shaders;
   for (const VkPipelineShaderStageCreateInfo& stage : std::span(info.pStages, info.stageCount))
      shaders.push_back({.stage = ShaderStage::Compute, .hash = FindHash(objects, stage), .name = std::format("{} {}", GetStageName(stage.stage), stage.pName)});
   for (uint32_t i = 0; info.pLibraryInfo && i < info.pLibraryInfo->libraryCount; i++)
   {
      if (const std::shared_ptr<const RayTracingPipeline> library = objects.ray_pipelines.Find(info.pLibraryInfo->pLibraries[i]))
         shaders.append_range(library->shaders);
   }
   return shaders;
}

void Add(Objects& objects, const std::vector<std::vector<Capture::Shader>>& shaders, const VkPipeline* pipelines)
{
   for (size_t i = 0; i < shaders.size(); i++)
   {
      if (pipelines[i] != VK_NULL_HANDLE)
         objects.ray_pipelines.Add(pipelines[i], std::make_shared<RayTracingPipeline>(pipelines[i], shaders[i]));
   }
}

struct Deferred
{
   std::vector<std::vector<Capture::Shader>> shaders;
   const VkPipeline* pipelines = nullptr; // The game's, written once the operation is done
};

// Held alone
std::mutex deferred_mutex;
std::unordered_map<uint64_t, Deferred> deferred;
} // namespace

void AddRayTracingPipelines(Objects& objects, VkDeferredOperationKHR operation, std::span<const VkRayTracingPipelineCreateInfoKHR> infos, const VkPipeline* pipelines)
{
   std::vector<std::vector<Capture::Shader>> shaders;
   for (const VkRayTracingPipelineCreateInfoKHR& info : infos)
      shaders.push_back(DescribeShaders(objects, info));
   if (operation == VK_NULL_HANDLE)
      return Add(objects, shaders, pipelines);
   std::scoped_lock lock(deferred_mutex);
   deferred[ToId(operation)] = {std::move(shaders), pipelines};
}

void FinishRayTracingPipelines(Objects& objects, VkDeferredOperationKHR operation)
{
   Deferred finished;
   {
      std::scoped_lock lock(deferred_mutex);
      auto entry = deferred.extract(ToId(operation));
      if (entry.empty())
         return;
      finished = std::move(entry.mapped());
   }
   Add(objects, finished.shaders, finished.pipelines);
}

void RecordTraceRays(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const char* name, const std::array<uint32_t, 3>& size, bool indirect)
{
   Stats::Vulkan::Add(Stats::Vulkan::Counter::TraceRays);
   RecordResourceEvent(dispatch, command_buffer, [&](Capture::Event& event) {
      const CommandBuffer* recorded = FindCommandBuffer(dispatch, command_buffer);
      event.type = Capture::EventType::Dispatch;
      event.name = name;
      event.dispatch = size;
      event.indirect = indirect;
      const std::shared_ptr<const RayTracingPipeline> pipeline = recorded ? recorded->state.ray_pipeline : nullptr;
      if (!pipeline)
         return;
      event.shaders = pipeline->shaders;
      event.native_object = uintptr_t(ToId(pipeline->handle));
   });
}
} // namespace Vulkan
} // namespace Trace
} // namespace Luma
#endif
