#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

#include <intrin.h>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Log/Log.hpp"
#include "Utils/Vulkan/VulkanArena.hpp"
#if DEVELOPMENT
#include "Profile/HitchRecorder.hpp"
#include "Trace/Vulkan/VulkanRayTracing.hpp"
#endif

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
// The driver's part of the game's pipelines, which is where shaders compile
template <typename Call>
VkResult TimePipelines([[maybe_unused]] const Context& context, [[maybe_unused]] const void* caller, Call&& call)
{
#if DEVELOPMENT
   if (context.from_game && Profile::HitchRecorder::IsRecording())
   {
      const int64_t start = Profile::HitchRecorder::GetTicks();
      const VkResult result = call();
      Profile::HitchRecorder::RecordEvent("pipeline", caller, start, Profile::HitchRecorder::GetTicks());
      return result;
   }
#endif
   return call();
}

// `scaling`: what the graphics ones were created with
template <typename Info>
void FollowPipelines(const Context& context, uint32_t count, const Info* infos, const VkPipeline* pipelines, [[maybe_unused]] const Scaling::PipelineRequest* scaling = nullptr)
{
   // Some of them may have worked when the call failed
   for (uint32_t i = 0; context.from_game && i < count; i++)
   {
      if (pipelines[i] == VK_NULL_HANDLE)
         continue;
      // First: the variant is checked against the game's shader, which may be known only from here
      if (context.followed)
      {
         if constexpr (std::is_same_v<Info, VkGraphicsPipelineCreateInfo>)
            Vk::AddPipeline(*context->objects, pipelines[i], infos[i], scaling->IsEdited(i));
         else
            Vk::AddPipeline(*context->objects, pipelines[i], infos[i]);
#if DEVELOPMENT
         if (const std::shared_ptr<const Vk::Pipeline> added = context->objects->pipelines.Find(pipelines[i]))
         {
            if constexpr (std::is_same_v<Info, VkGraphicsPipelineCreateInfo>)
               Trace::Stats::Vulkan::RecordPipeline(*added, &infos[i]);
            else
               Trace::Stats::Vulkan::RecordPipeline(*added, nullptr);
         }
#endif
      }
      if constexpr (std::is_same_v<Info, VkGraphicsPipelineCreateInfo>)
      {
         Variants::OnCreatePipeline(*context.dispatch, pipelines[i], scaling->Get()[i]);
         if (context.followed && Game::Registry::GetVulkanEvents().on_init_graphics_pipeline)
            Notify(&GameEvents::on_init_graphics_pipeline, context->device, infos[i], Vk::GetShaderHashes(*context->objects, infos[i]), pipelines[i]);
      }
      else
      {
         Variants::OnCreatePipeline(*context.dispatch, pipelines[i], infos[i]);
         if (context.followed && Game::Registry::GetVulkanEvents().on_init_compute_pipeline)
            Notify(&GameEvents::on_init_compute_pipeline, context->device, infos[i], Vk::GetShaderHash(*context->objects, infos[i].stage), pipelines[i]);
      }
   }
}

// The code a pipeline has in place of modules
void NotifyShaders(VkDevice device, std::span<const VkPipelineShaderStageCreateInfo> stages)
{
   for (const VkPipelineShaderStageCreateInfo& stage : stages)
   {
      const VkShaderModuleCreateInfo* code = Vk::GetInlineCode(stage);
      if (const std::optional<ShaderStage> known = code ? Vk::GetStage(stage.stage) : std::nullopt)
         NotifyShader(device, *code, known);
   }
}

// The game's create infos as its module wants them, empty for the same
std::vector<VkGraphicsPipelineCreateInfo> EditPipelines(const Context& context, std::span<const VkGraphicsPipelineCreateInfo> infos, Utils::Vulkan::Arena& arena)
{
   if (!context.followed || !Game::Registry::GetVulkanEvents().on_create_graphics_pipeline)
      return {};
   std::vector<VkGraphicsPipelineCreateInfo> edited(infos.begin(), infos.end());
   for (VkGraphicsPipelineCreateInfo& info : edited)
      Notify(&GameEvents::on_create_graphics_pipeline, context->device, info, Vk::GetShaderHashes(*context->objects, info), arena);
   if (std::memcmp(edited.data(), infos.data(), infos.size_bytes()) == 0)
      edited.clear();
   return edited;
}

// The code of a game's module as it's made: the storage images' formats, then the motion vectors, which know the shader by the game's own code.
// `code` holds what changed.
VkShaderModuleCreateInfo PatchModule(const Context& context, const VkShaderModuleCreateInfo& info, std::vector<uint32_t>& code)
{
   if (!context.from_game)
      return info;
   const std::span<const uint32_t> game_code(info.pCode, info.codeSize / sizeof(uint32_t));
   if (context->upgrades)
      code = Upgrades::PatchShader(*context->upgrades, game_code);
   if (context->motion_vectors)
   {
      if (std::vector<uint32_t> invariant = Effects::MotionVectors::Vulkan::PatchShader(*context.dispatch, game_code, code.empty() ? game_code : code); !invariant.empty())
         code = std::move(invariant);
   }
   VkShaderModuleCreateInfo patched = info;
   if (!code.empty())
   {
      patched.codeSize = code.size() * sizeof(uint32_t);
      patched.pCode = code.data();
   }
   return patched;
}
} // namespace

VkResult VKAPI_CALL DetourCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks* allocator, VkShaderModule* module)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   std::vector<uint32_t> code;
   const VkShaderModuleCreateInfo patched = PatchModule(context, *info, code);
   const VkResult result = context->functions.CreateShaderModule(device, &patched, allocator, module);
   if (result != VK_SUCCESS || !context.from_game)
      return result;
   if (context.followed)
      Vk::AddModule(*context->objects, *module, *info);
   Variants::OnCreateModule(*context.dispatch, *module, *info);
   NotifyShader(device, *info);
   return result;
}

void VKAPI_CALL DetourDestroyShaderModule(VkDevice device, VkShaderModule module, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.followed && module != VK_NULL_HANDLE)
      Vk::RemoveModule(*context->objects, module);
   if (context.from_game && Variants::KeepModule(*context.dispatch, module, allocator))
      return;
   context->functions.DestroyShaderModule(device, module, allocator);
}

// A game can create pipelines again without their code: all they name is the identifier it asked for earlier
void VKAPI_CALL DetourGetShaderModuleCreateInfoIdentifierEXT(VkDevice device, const VkShaderModuleCreateInfo* info, VkShaderModuleIdentifierEXT* identifier)
{
   LUMA_CONTEXT(device)
   // That of the module Luma makes of it: the driver only has pipelines in its cache with the patched code
   std::vector<uint32_t> code;
   const VkShaderModuleCreateInfo patched = PatchModule(context, *info, code);
   context->functions.GetShaderModuleCreateInfoIdentifierEXT(device, &patched, identifier);
   if (!context.from_game)
      return;
   const std::string_view name(reinterpret_cast<const char*>(identifier->identifier), identifier->identifierSize);
   if (context.followed)
      Vk::AddIdentifier(*context->objects, name, *info);
   Variants::OnIdentifyModule(*context.dispatch, name, *info);
}

VkResult VKAPI_CALL DetourCreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos,
   const VkAllocationCallbacks* allocator, VkPipeline* pipelines)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   for (uint32_t i = 0; context.from_game && Game::Registry::GetVulkanEvents().on_create_shader && i < count; i++)
      NotifyShaders(device, Vk::GetStages(infos[i]));
   Utils::Vulkan::Arena arena;
   const std::vector<VkGraphicsPipelineCreateInfo> edited = EditPipelines(context, {infos, count}, arena);
   std::optional<Scaling::PipelineRequest> scaling(std::in_place, context.followed, count, edited.empty() ? infos : edited.data());
   const auto create = [&] {
      std::vector<VkGraphicsPipelineCreateInfo> patched =
         Effects::MotionVectors::Vulkan::PatchPipelines(context.from_game ? context->motion_vectors.get() : nullptr, {scaling->Get(), count}, arena);
      for (uint32_t i = 0; context.from_game && context->upgrades && i < count; i++)
      {
         const std::span<const VkPipelineShaderStageCreateInfo> game = Vk::GetStages(patched.empty() ? scaling->Get()[i] : patched[i]);
         std::vector<VkPipelineShaderStageCreateInfo> stages(game.begin(), game.end());
         if (!Upgrades::PatchInlineCode(*context->upgrades, stages, arena))
            continue;
         if (patched.empty())
            patched.assign(scaling->Get(), scaling->Get() + count);
         patched[i].pStages = arena.Copy(stages.data(), stages.size());
      }
      return context->functions.CreateGraphicsPipelines(device, cache, count, patched.empty() ? scaling->Get() : patched.data(), allocator, pipelines);
   };
   const auto destroy = [&] {
      for (uint32_t i = 0; i < count; i++)
         context->functions.DestroyPipeline(device, pipelines[i], allocator);
   };
   VkResult result = TimePipelines(context, _ReturnAddress(), create);
   if (result < VK_SUCCESS && scaling->IsEdited())
   {
      destroy();
      scaling->Refuse();
      result = create();
   }
   const bool refused = result < VK_SUCCESS && !edited.empty();
   if (refused)
   {
      static std::once_flag reported;
      std::call_once(reported, [] { Log::Warning("Vulkan: pipelines couldn't be created as the game's module changed them, the game's own are"); });
      destroy();
      scaling.emplace(false, count, infos);
      result = create();
   }
   FollowPipelines(context, count, refused || edited.empty() ? infos : edited.data(), pipelines, &*scaling);
   return result;
}

VkResult VKAPI_CALL DetourCreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo* infos,
   const VkAllocationCallbacks* allocator, VkPipeline* pipelines)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   for (uint32_t i = 0; context.from_game && Game::Registry::GetVulkanEvents().on_create_shader && i < count; i++)
      NotifyShaders(device, {&infos[i].stage, 1});
   Utils::Vulkan::Arena arena;
   std::vector<VkComputePipelineCreateInfo> patched;
   for (uint32_t i = 0; context.from_game && context->upgrades && i < count; i++)
   {
      VkPipelineShaderStageCreateInfo stage = infos[i].stage;
      if (!Upgrades::PatchInlineCode(*context->upgrades, {&stage, 1}, arena))
         continue;
      if (patched.empty())
         patched.assign(infos, infos + count);
      patched[i].stage = stage;
   }
   const VkResult result = TimePipelines(context, _ReturnAddress(),
      [&] { return context->functions.CreateComputePipelines(device, cache, count, patched.empty() ? infos : patched.data(), allocator, pipelines); });
   FollowPipelines(context, count, infos, pipelines);
   return result;
}

void VKAPI_CALL DetourDestroyPipeline(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.from_game && pipeline != VK_NULL_HANDLE)
   {
      Notify(&GameEvents::on_destroy_pipeline, device, pipeline);
      if (context.followed)
         Vk::RemovePipeline(*context->objects, pipeline);
      Effects::MotionVectors::Vulkan::OnDestroyPipeline(*context.dispatch, pipeline);
      Variants::OnDestroyPipeline(*context.dispatch, pipeline);
      if (Variants::KeepPipeline(*context.dispatch, pipeline, allocator))
         return;
   }
   context->functions.DestroyPipeline(device, pipeline, allocator);
}

VkResult VKAPI_CALL DetourCreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo* info, const VkAllocationCallbacks* allocator, VkDescriptorSetLayout* layout)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   SamplerPatch patch(context.dispatch, context.followed);
   const VkDescriptorSetLayoutCreateInfo* created = patch.GetSetLayout(*info);
   const VkResult result = context->functions.CreateDescriptorSetLayout(device, created, allocator, layout);
   if (result != VK_SUCCESS || !context.from_game)
      return result;
   LUMA_FOLLOW(LUMA_TRACE(Trace::Stats::Vulkan::RecordSetLayout(*info);) Vk::AddSetLayout(*context.dispatch, *layout, *info, *created))
   Variants::OnCreateSetLayout(*context.dispatch, *layout, *info);
   return result;
}

void VKAPI_CALL DetourDestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout layout, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.from_game && layout != VK_NULL_HANDLE)
   {
      if (context.followed)
         context->objects->set_layouts.Remove(layout);
      Variants::OnDestroySetLayout(*context.dispatch, layout);
      if (Variants::KeepSetLayout(*context.dispatch, layout, allocator))
         return;
   }
   context->functions.DestroyDescriptorSetLayout(device, layout, allocator);
}

VkResult VKAPI_CALL DetourCreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo* info, const VkAllocationCallbacks* allocator, VkPipelineLayout* layout)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   const VkResult result = context->functions.CreatePipelineLayout(device, info, allocator, layout);
   if (result != VK_SUCCESS || !context.from_game)
      return result;
   LUMA_FOLLOW(LUMA_TRACE(Trace::Stats::Vulkan::RecordPipelineLayout(*info);) Vk::AddPipelineLayout(*context->objects, *layout, *info))
   Variants::OnCreatePipelineLayout(*context.dispatch, *layout, *info);
   return result;
}

void VKAPI_CALL DetourDestroyPipelineLayout(VkDevice device, VkPipelineLayout layout, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.followed && layout != VK_NULL_HANDLE)
      context->objects->pipeline_layouts.Remove(layout);
   if (context.from_game && Variants::KeepPipelineLayout(*context.dispatch, layout, allocator))
      return;
   context->functions.DestroyPipelineLayout(device, layout, allocator);
}

VkResult VKAPI_CALL DetourCreateShadersEXT(VkDevice device, uint32_t count, const VkShaderCreateInfoEXT* infos, const VkAllocationCallbacks* allocator, VkShaderEXT* shaders)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   // As the modules
   std::vector<VkShaderCreateInfoEXT> patched(infos, infos + count);
   std::vector<std::vector<uint32_t>> codes(count);
   for (uint32_t i = 0; context.from_game && context->upgrades && i < count; i++)
   {
      if (patched[i].codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT)
         codes[i] = Upgrades::PatchShader(*context->upgrades, {static_cast<const uint32_t*>(patched[i].pCode), patched[i].codeSize / sizeof(uint32_t)});
      if (codes[i].empty())
         continue;
      patched[i].codeSize = codes[i].size() * sizeof(uint32_t);
      patched[i].pCode = codes[i].data();
   }
   const VkResult result = context->functions.CreateShadersEXT(device, count, patched.data(), allocator, shaders);
   // Some of them may have worked when the call failed
   for (uint32_t i = 0; context.from_game && i < count; i++)
   {
      if (shaders[i] == VK_NULL_HANDLE)
         continue;
      if (context.followed)
         Vk::AddShaderObject(*context->objects, shaders[i], infos[i]);
      Variants::ShaderObjects::OnCreate(*context.dispatch, shaders[i], infos[i]);
      if (!CommandEvent<&DeviceFunctions::CreateShadersEXT>::IsNeeded())
         continue;
      const bool is_spirv = infos[i].codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT;
      if (const std::optional<ShaderStage> stage = is_spirv ? Vk::GetStage(infos[i].stage) : std::nullopt)
         NotifyShader(device, {.codeSize = infos[i].codeSize, .pCode = static_cast<const uint32_t*>(infos[i].pCode)}, stage);
      const uint32_t hash = is_spirv ? Utils::Hash::CRC32({static_cast<const uint8_t*>(infos[i].pCode), infos[i].codeSize}) : 0;
      Notify(&GameEvents::on_init_shader_object, device, infos[i], hash, shaders[i]);
   }
   return result;
}

void VKAPI_CALL DetourDestroyShaderEXT(VkDevice device, VkShaderEXT shader, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.from_game && shader != VK_NULL_HANDLE)
   {
      Notify(&GameEvents::on_destroy_shader_object, device, shader);
      if (context.followed)
         Vk::RemoveShaderObject(*context->objects, shader);
      Variants::ShaderObjects::OnDestroy(*context.dispatch, shader);
   }
   context->functions.DestroyShaderEXT(device, shader, allocator);
}

VkResult VKAPI_CALL DetourCreateRayTracingPipelinesKHR(VkDevice device, VkDeferredOperationKHR operation, VkPipelineCache cache, uint32_t count,
   const VkRayTracingPipelineCreateInfoKHR* infos, const VkAllocationCallbacks* allocator, VkPipeline* pipelines)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   const VkResult result = context->functions.CreateRayTracingPipelinesKHR(device, operation, cache, count, infos, allocator, pipelines);
   LUMA_FOLLOW(LUMA_TRACE(if (result >= 0) Trace::Vulkan::AddRayTracingPipelines(*context->objects, result == VK_OPERATION_DEFERRED_KHR ? operation : VK_NULL_HANDLE, {infos, count}, pipelines)))
   return result;
}

VkResult VKAPI_CALL DetourGetDeferredOperationResultKHR(VkDevice device, VkDeferredOperationKHR operation)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   const VkResult result = context->functions.GetDeferredOperationResultKHR(device, operation);
   LUMA_FOLLOW(LUMA_TRACE(if (result != VK_NOT_READY) Trace::Vulkan::FinishRayTracingPipelines(*context->objects, operation)))
   return result;
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
