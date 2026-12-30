#include "Handlers/Vulkan/VulkanShaderHandlers.hpp"

#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Hooks/Vulkan/VulkanAddressExtension.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanSamplers.hpp"
#include "Resources/Vulkan/VulkanScaling.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Shaders/ShaderPatching.hpp"
#include "Shaders/ShaderSpirvInstructions.hpp"
#include "Shaders/Vulkan/VulkanShaderObjects.hpp"
#include "Utils/Hash.hpp"
#include "Utils/Vulkan/VulkanArena.hpp"
#if DEVELOPMENT
#include "Profile/HitchRecorder.hpp"
#include "Trace/Vulkan/VulkanRayTracing.hpp"
#include "Trace/Vulkan/VulkanStats.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace {
namespace Scaling = Resources::Scaling::Vulkan;
namespace Upgrades = Resources::Upgrade::Vulkan;
using Game::CommandEvents::Vulkan::NotifyShader;
using SamplerPatch = Resources::Samplers::Vulkan::Patch;

template <typename Call>
VkResult TimePipelines([[maybe_unused]] const void* caller, Call&& call)
{
#if DEVELOPMENT
   if (Profile::HitchRecorder::IsRecording())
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
void FollowPipelines(const DeviceDispatch& dispatch, uint32_t count, const Info* infos, const VkPipeline* pipelines, [[maybe_unused]] const Scaling::PipelineRequest* scaling = nullptr)
{
   // Some of them may have worked when the call failed
   for (uint32_t i = 0; i < count; i++)
   {
      if (pipelines[i] == VK_NULL_HANDLE)
         continue;
      // First: the variant is checked against the game's shader, which may be known only from here
      if (dispatch.objects)
      {
         if constexpr (std::is_same_v<Info, VkGraphicsPipelineCreateInfo>)
            Vk::AddPipeline(*dispatch.objects, pipelines[i], infos[i], scaling->IsEdited(i));
         else
            Vk::AddPipeline(*dispatch.objects, pipelines[i], infos[i]);
#if DEVELOPMENT
         if (const std::shared_ptr<const Vk::Pipeline> added = dispatch.objects->pipelines.Find(pipelines[i]))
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
         Variants::OnCreatePipeline(dispatch, pipelines[i], scaling->Get()[i]);
         if (dispatch.objects && Game::Registry::GetVulkanEvents().on_init_graphics_pipeline)
            Notify(&GameEvents::on_init_graphics_pipeline, dispatch.device, infos[i], Vk::GetShaderHashes(*dispatch.objects, infos[i]), pipelines[i]);
      }
      else
      {
         Variants::OnCreatePipeline(dispatch, pipelines[i], infos[i]);
         if (dispatch.objects && Game::Registry::GetVulkanEvents().on_init_compute_pipeline)
            Notify(&GameEvents::on_init_compute_pipeline, dispatch.device, infos[i], Vk::GetShaderHash(*dispatch.objects, infos[i].stage), pipelines[i]);
      }
   }
}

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
std::vector<VkGraphicsPipelineCreateInfo> EditPipelines(const DeviceDispatch& dispatch, std::span<const VkGraphicsPipelineCreateInfo> infos, Utils::Vulkan::Arena& arena)
{
   if (!dispatch.objects || !Game::Registry::GetVulkanEvents().on_create_graphics_pipeline)
      return {};
   std::vector<VkGraphicsPipelineCreateInfo> edited(infos.begin(), infos.end());
   for (VkGraphicsPipelineCreateInfo& info : edited)
      Notify(&GameEvents::on_create_graphics_pipeline, dispatch.device, info, Vk::GetShaderHashes(*dispatch.objects, info), arena);
   if (std::memcmp(edited.data(), infos.data(), infos.size_bytes()) == 0)
      edited.clear();
   return edited;
}

// `code` holds what changed. The motion vectors know the shader by the game's own code.
VkShaderModuleCreateInfo PatchModule(const DeviceDispatch& dispatch, const VkShaderModuleCreateInfo& info, std::vector<uint32_t>& code)
{
   const std::span<const uint32_t> game_code(info.pCode, info.codeSize / sizeof(uint32_t));
   if (dispatch.upgrades)
      code = Upgrades::PatchShader(*dispatch.upgrades, game_code);
   if (dispatch.motion_vectors)
   {
      if (std::vector<uint32_t> invariant = Effects::MotionVectors::Vulkan::PatchShader(dispatch, game_code, code.empty() ? game_code : code); !invariant.empty())
         code = std::move(invariant);
   }
   if (const Shaders::Patching::RayTracingPatcher patch = Shaders::Patching::GetOptions().patch_ray_tracing; patch && Shaders::Spirv::IsRayTracing(game_code))
   {
      const uint32_t hash = Utils::Hash::CRC32({reinterpret_cast<const uint8_t*>(game_code.data()), game_code.size_bytes()});
      if (std::optional<std::vector<uint32_t>> changed = patch(hash, code.empty() ? game_code : code))
         code = std::move(*changed);
   }
   VkShaderModuleCreateInfo patched = info;
   if (!code.empty())
   {
      patched.codeSize = code.size() * sizeof(uint32_t);
      patched.pCode = code.data();
   }
   return patched;
}

// The same for the code that stages have in place of a module. False when they stay.
bool PatchInlineCode(const DeviceDispatch& dispatch, std::span<VkPipelineShaderStageCreateInfo> stages, Utils::Vulkan::Arena& arena)
{
   const bool upgraded = dispatch.upgrades && Upgrades::PatchInlineCode(*dispatch.upgrades, stages, arena);
   return (dispatch.creation.replaces_address_extension && Hooks::Vulkan::RenameInlineCode(stages, arena)) || upgraded;
}
} // namespace

VkResult CreateShaderModule(const DeviceDispatch& dispatch, VkDevice device, const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks* allocator, VkShaderModule* module)
{
   std::vector<uint32_t> code;
   const VkShaderModuleCreateInfo patched = PatchModule(dispatch, *info, code);
   const VkResult result = dispatch.functions.CreateShaderModule(device, &patched, allocator, module);
   if (result != VK_SUCCESS)
      return result;
   if (dispatch.objects)
      Vk::AddModule(*dispatch.objects, *module, *info);
   Variants::OnCreateModule(dispatch, *module, *info);
   NotifyShader(device, *info);
   return result;
}

bool PreDestroyShaderModule(const DeviceDispatch& dispatch, VkDevice, VkShaderModule module, const VkAllocationCallbacks* allocator)
{
   if (dispatch.objects && module != VK_NULL_HANDLE)
      Vk::RemoveModule(*dispatch.objects, module);
   return Variants::KeepModule(dispatch, module, allocator);
}

// DXVK creates pipelines again without their code, in 32 bit to save memory: all they name is the identifier it asked for earlier
void GetShaderModuleCreateInfoIdentifierEXT(const DeviceDispatch& dispatch, VkDevice device, const VkShaderModuleCreateInfo* info, VkShaderModuleIdentifierEXT* identifier)
{
   // That of the module Luma makes of it: the driver only has pipelines in its cache with the patched code
   std::vector<uint32_t> code;
   const VkShaderModuleCreateInfo patched = PatchModule(dispatch, *info, code);
   dispatch.functions.GetShaderModuleCreateInfoIdentifierEXT(device, &patched, identifier);
   const std::string_view name(reinterpret_cast<const char*>(identifier->identifier), identifier->identifierSize);
   if (dispatch.objects)
      Vk::AddIdentifier(*dispatch.objects, name, *info);
   Variants::OnIdentifyModule(dispatch, name, *info);
}

VkResult CreateGraphicsPipelines(const DeviceDispatch& dispatch, VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos,
   const VkAllocationCallbacks* allocator, VkPipeline* pipelines, const void* caller)
{
   for (uint32_t i = 0; Game::Registry::GetVulkanEvents().on_create_shader && i < count; i++)
      NotifyShaders(device, Vk::GetStages(infos[i]));
   Utils::Vulkan::Arena arena;
   const std::vector<VkGraphicsPipelineCreateInfo> edited = EditPipelines(dispatch, {infos, count}, arena);
   std::optional<Scaling::PipelineRequest> scaling(std::in_place, dispatch.objects != nullptr, count, edited.empty() ? infos : edited.data());
   const auto create = [&] {
      std::vector<VkGraphicsPipelineCreateInfo> patched =
         Effects::MotionVectors::Vulkan::PatchPipelines(dispatch.motion_vectors.get(), {scaling->Get(), count}, arena);
      for (uint32_t i = 0; (dispatch.upgrades || dispatch.creation.replaces_address_extension) && i < count; i++)
      {
         const std::span<const VkPipelineShaderStageCreateInfo> game = Vk::GetStages(patched.empty() ? scaling->Get()[i] : patched[i]);
         std::vector<VkPipelineShaderStageCreateInfo> stages(game.begin(), game.end());
         if (!PatchInlineCode(dispatch, stages, arena))
            continue;
         if (patched.empty())
            patched.assign(scaling->Get(), scaling->Get() + count);
         patched[i].pStages = arena.Copy(stages.data(), stages.size());
      }
      return dispatch.functions.CreateGraphicsPipelines(device, cache, count, patched.empty() ? scaling->Get() : patched.data(), allocator, pipelines);
   };
   const auto destroy = [&] {
      for (uint32_t i = 0; i < count; i++)
         dispatch.functions.DestroyPipeline(device, pipelines[i], allocator);
   };
   VkResult result = TimePipelines(caller, create);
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
   FollowPipelines(dispatch, count, refused || edited.empty() ? infos : edited.data(), pipelines, &*scaling);
   return result;
}

VkResult CreateComputePipelines(const DeviceDispatch& dispatch, VkDevice device, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo* infos,
   const VkAllocationCallbacks* allocator, VkPipeline* pipelines, const void* caller)
{
   for (uint32_t i = 0; Game::Registry::GetVulkanEvents().on_create_shader && i < count; i++)
      NotifyShaders(device, {&infos[i].stage, 1});
   Utils::Vulkan::Arena arena;
   std::vector<VkComputePipelineCreateInfo> patched;
   for (uint32_t i = 0; (dispatch.upgrades || dispatch.creation.replaces_address_extension) && i < count; i++)
   {
      VkPipelineShaderStageCreateInfo stage = infos[i].stage;
      if (!PatchInlineCode(dispatch, {&stage, 1}, arena))
         continue;
      if (patched.empty())
         patched.assign(infos, infos + count);
      patched[i].stage = stage;
   }
   const VkResult result = TimePipelines(caller,
      [&] { return dispatch.functions.CreateComputePipelines(device, cache, count, patched.empty() ? infos : patched.data(), allocator, pipelines); });
   FollowPipelines(dispatch, count, infos, pipelines);
   return result;
}

bool PreDestroyPipeline(const DeviceDispatch& dispatch, VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* allocator)
{
   if (pipeline == VK_NULL_HANDLE)
      return false;
   Notify(&GameEvents::on_destroy_pipeline, device, pipeline);
   if (dispatch.objects)
      Vk::RemovePipeline(*dispatch.objects, pipeline);
   Effects::MotionVectors::Vulkan::OnDestroyPipeline(dispatch, pipeline);
   Variants::OnDestroyPipeline(dispatch, pipeline);
   return Variants::KeepPipeline(dispatch, pipeline, allocator);
}

VkResult CreateDescriptorSetLayout(const DeviceDispatch& dispatch, VkDevice device, const VkDescriptorSetLayoutCreateInfo* info, const VkAllocationCallbacks* allocator, VkDescriptorSetLayout* layout)
{
   SamplerPatch patch(dispatch);
   const VkDescriptorSetLayoutCreateInfo* created = patch.GetSetLayout(*info);
   const VkResult result = dispatch.functions.CreateDescriptorSetLayout(device, created, allocator, layout);
   if (result != VK_SUCCESS)
      return result;
   if (dispatch.objects)
   {
#if DEVELOPMENT
      Trace::Stats::Vulkan::RecordSetLayout(*info);
#endif
      Vk::AddSetLayout(dispatch, *layout, *info, *created);
   }
   Variants::OnCreateSetLayout(dispatch, *layout, *info);
   return result;
}

bool PreDestroyDescriptorSetLayout(const DeviceDispatch& dispatch, VkDevice, VkDescriptorSetLayout layout, const VkAllocationCallbacks* allocator)
{
   if (layout == VK_NULL_HANDLE)
      return false;
   if (dispatch.objects)
      dispatch.objects->set_layouts.Remove(layout);
   Variants::OnDestroySetLayout(dispatch, layout);
   return Variants::KeepSetLayout(dispatch, layout, allocator);
}

void PostCreatePipelineLayout(const DeviceDispatch& dispatch, VkDevice, const VkPipelineLayoutCreateInfo* info, const VkAllocationCallbacks*, VkPipelineLayout* layout)
{
   if (dispatch.objects)
   {
#if DEVELOPMENT
      Trace::Stats::Vulkan::RecordPipelineLayout(*info);
#endif
      Vk::AddPipelineLayout(*dispatch.objects, *layout, *info);
   }
   Variants::OnCreatePipelineLayout(dispatch, *layout, *info);
}

bool PreDestroyPipelineLayout(const DeviceDispatch& dispatch, VkDevice, VkPipelineLayout layout, const VkAllocationCallbacks* allocator)
{
   if (dispatch.objects && layout != VK_NULL_HANDLE)
      dispatch.objects->pipeline_layouts.Remove(layout);
   return Variants::KeepPipelineLayout(dispatch, layout, allocator);
}

VkResult CreateShadersEXT(const DeviceDispatch& dispatch, VkDevice device, uint32_t count, const VkShaderCreateInfoEXT* infos, const VkAllocationCallbacks* allocator, VkShaderEXT* shaders)
{
   std::vector<VkShaderCreateInfoEXT> patched(infos, infos + count);
   std::vector<std::vector<uint32_t>> codes(count);
   for (uint32_t i = 0; dispatch.upgrades && i < count; i++)
   {
      if (patched[i].codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT)
         codes[i] = Upgrades::PatchShader(*dispatch.upgrades, {static_cast<const uint32_t*>(patched[i].pCode), patched[i].codeSize / sizeof(uint32_t)});
      if (codes[i].empty())
         continue;
      patched[i].codeSize = codes[i].size() * sizeof(uint32_t);
      patched[i].pCode = codes[i].data();
   }
   const VkResult result = dispatch.functions.CreateShadersEXT(device, count, patched.data(), allocator, shaders);
   for (uint32_t i = 0; i < count; i++)
   {
      if (shaders[i] == VK_NULL_HANDLE)
         continue;
      if (dispatch.objects)
         Vk::AddShaderObject(*dispatch.objects, shaders[i], infos[i]);
      Variants::ShaderObjects::OnCreate(dispatch, shaders[i], infos[i]);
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

void PreDestroyShaderEXT(const DeviceDispatch& dispatch, VkDevice device, VkShaderEXT shader, const VkAllocationCallbacks*)
{
   if (shader == VK_NULL_HANDLE)
      return;
   Notify(&GameEvents::on_destroy_shader_object, device, shader);
   if (dispatch.objects)
      Vk::RemoveShaderObject(*dispatch.objects, shader);
   Variants::ShaderObjects::OnDestroy(dispatch, shader);
}

VkResult CreateRayTracingPipelinesKHR(const DeviceDispatch& dispatch, VkDevice device, VkDeferredOperationKHR operation, VkPipelineCache cache, uint32_t count,
   const VkRayTracingPipelineCreateInfoKHR* infos, const VkAllocationCallbacks* allocator, VkPipeline* pipelines)
{
   // Changed infos would have to live as long as a deferred operation
   for (uint32_t i = 0; dispatch.creation.replaces_address_extension && i < count; i++)
      Hooks::Vulkan::ReportInlineCode({infos[i].pStages, infos[i].stageCount});
   const VkResult result = dispatch.functions.CreateRayTracingPipelinesKHR(device, operation, cache, count, infos, allocator, pipelines);
#if DEVELOPMENT
   if (dispatch.objects && result >= 0)
      Trace::Vulkan::AddRayTracingPipelines(*dispatch.objects, result == VK_OPERATION_DEFERRED_KHR ? operation : VK_NULL_HANDLE, {infos, count}, pipelines);
#endif
   return result;
}

VkResult GetDeferredOperationResultKHR(const DeviceDispatch& dispatch, VkDevice device, VkDeferredOperationKHR operation)
{
   const VkResult result = dispatch.functions.GetDeferredOperationResultKHR(device, operation);
#if DEVELOPMENT
   if (dispatch.objects && result != VK_NOT_READY)
      Trace::Vulkan::FinishRayTracingPipelines(*dispatch.objects, operation);
#endif
   return result;
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
