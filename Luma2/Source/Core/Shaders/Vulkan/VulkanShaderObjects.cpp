#include "Shaders/Vulkan/VulkanShaderObjects.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <expected>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/Shaders.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Shaders/Vulkan/VulkanOtherShaders.hpp"
#include "Shaders/Vulkan/VulkanPipelineCopy.hpp"
#include "Shaders/Vulkan/VulkanPurple.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"

namespace Luma {
namespace Shaders {
namespace Variants {
namespace Vulkan {
namespace ShaderObjects {
namespace {
using Resources::LumaCBuffers::Vulkan::Model;
using Tracking::Vulkan::GetStage;
using Tracking::Vulkan::ToId;
using Handles = std::array<VkShaderEXT, STAGE_COUNT>;

constexpr std::array STAGES = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, VK_SHADER_STAGE_GEOMETRY_BIT,
   VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT};

// The heaps' mapping flag is newer than the headers
constexpr VkShaderCreateFlagsEXT DESCRIPTOR_HEAP_FLAG = 0x00000400;
// Luma's are bound one by one, and never by the GPU
constexpr VkShaderCreateFlagsEXT DROPPED_FLAGS = VK_SHADER_CREATE_LINK_STAGE_BIT_EXT | VK_SHADER_CREATE_INDIRECT_BINDABLE_BIT_EXT;

// One of Luma's in place of the game's
struct Version
{
   std::shared_ptr<const CompiledShader> compiled; // Null for the game's code
   bool has_luma_set = false; // Its layout has Luma's set
   VkShaderEXT handle = VK_NULL_HANDLE;
};

struct Choice
{
   std::shared_ptr<const CompiledShader> compiled; // Null for the game's
   Source source = Source::File;
   bool failed = false;
};

// One of the game's
struct GameShader
{
   VkShaderEXT handle = VK_NULL_HANDLE;
   uint32_t count = 0; // Of the ones with this handle
   ShaderStage stage = ShaderStage::Vertex;
   uint32_t hash = 0; // 0 for a binary
   bool linked = false;
   // What to make it again with
   std::unique_ptr<PipelineCopy> copy; // Of its stage. Null when it can't be.
   std::string error; // Why
   VkShaderCreateInfoEXT info = {}; // Without the code. Points into this.
   std::vector<VkDescriptorSetLayout> set_layouts; // The game's, kept for it
   std::vector<VkDescriptorSetLayout> luma_set_layouts;
   std::vector<VkPushConstantRange> push_ranges;
   Model model = Model::Sets;
   LumaLayoutResult luma; // To bind Luma's set with

   std::atomic<std::shared_ptr<const Choice>> choice = std::make_shared<const Choice>();
   std::mutex mutex; // Held while a version is made
   std::vector<Version> versions; // Until the game destroys its own: command buffers recorded with them may be submitted again
   bool destroyed = false;
};

// What is bound for a set of the game's shaders
struct Combination
{
   Key key; // Made for these
   std::shared_ptr<const Built> built; // Null when it couldn't be made: the game's run
   Handles handles = {};
};

// Of a command buffer being recorded: only its thread touches it
struct Bindings
{
   std::array<std::optional<VkShaderEXT>, STAGE_COUNT> game; // Null ones that were bound too
   std::array<std::shared_ptr<const Combination>, 2> replaced; // By bind point, null for the game's
};

VkPipelineBindPoint GetBindPoint(ShaderStage stage)
{
   return stage == ShaderStage::Compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
}
} // namespace

struct DeviceState
{
   VkDevice device = VK_NULL_HANDLE;
   Hooks::Vulkan::DeviceFunctions functions;
   std::shared_ptr<Store> store; // Null when no shader can be replaced
   std::shared_ptr<Resources::Upgrade::Vulkan::DeviceState> upgrades;
   // Luma's own by stage, for a driver that needs them (BindOthers), each made once the game has a shader object in its stage
   bool needs_others = false;
   std::mutex others_mutex;
   std::array<bool, STAGE_COUNT> others_made = {}; // Or failed
   std::array<std::atomic<VkShaderEXT>, STAGE_COUNT> others = {};

   // Shared while a job works with the device, which dies under the exclusive lock
   std::shared_mutex lifetime_mutex;
   bool destroyed = false;

   std::shared_mutex shaders_mutex; // Never held with another lock
   std::unordered_map<uint64_t, std::shared_ptr<GameShader>> shaders;
   std::mutex combinations_mutex; // Before a shader's
   std::map<Handles, std::shared_ptr<const Combination>> combinations; // By the game's
   std::shared_mutex bindings_mutex; // Never held with another lock
   std::unordered_map<VkCommandBuffer, Bindings> bindings;
   std::atomic<size_t> binding_count = 0;
   std::atomic<bool> has_variants = false; // Any, ever: a bind looks nothing up before
};

namespace {
Bindings* FindBindings(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   if (!dispatch.shader_objects || dispatch.shader_objects->binding_count.load(std::memory_order_acquire) == 0)
      return nullptr;
   DeviceState& state = *dispatch.shader_objects;
   std::shared_lock lock(state.bindings_mutex);
   const auto it = state.bindings.find(command_buffer);
   return it != state.bindings.end() ? &it->second : nullptr;
}

std::shared_ptr<GameShader> FindShader(DeviceState& state, VkShaderEXT shader)
{
   std::shared_lock lock(state.shaders_mutex);
   const auto it = state.shaders.find(ToId(shader));
   return it != state.shaders.end() ? it->second : nullptr;
}

// `get_shader`: what to bind in a stage, nothing for one to leave as it is
template <typename GetShader>
void BindStages(const DeviceState& state, VkCommandBuffer command_buffer, GetShader&& get_shader)
{
   std::array<VkShaderStageFlagBits, STAGE_COUNT> stages;
   Handles shaders;
   uint32_t count = 0;
   for (const VkShaderStageFlagBits flag : STAGES)
   {
      if (const std::optional<VkShaderEXT> shader = get_shader(*GetStage(flag)))
      {
         stages[count] = flag;
         shaders[count++] = *shader;
      }
   }
   if (count == 0)
      return;
   Hooks::Scope::Guard scope;
   state.functions.CmdBindShadersEXT(command_buffer, count, stages.data(), shaders.data());
}

// Of the bind point: `replaced`, or the game's without
void BindAll(const DeviceState& state, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, const Bindings& bindings, const Combination* replaced)
{
   BindStages(state, command_buffer, [&](ShaderStage stage) -> std::optional<VkShaderEXT> {
      const std::optional<VkShaderEXT>& game = bindings.game[size_t(stage)];
      if (!game || GetBindPoint(stage) != bind_point)
         return std::nullopt;
      return replaced ? replaced->handles[size_t(stage)] : *game;
   });
}

// AMD's driver (Windows, 26.12.1) goes on drawing with a pipeline after vkCmdBindShadersEXT when the shaders are the ones it had bound before the pipeline,
// against the spec. Measured with TrackingTest.cpp's TestRestores, without Luma:
// - It works to bind other shaders before them, to draw the pass with shader objects, and when they were never bound before in the command buffer.
// - It doesn't to bind them twice, one by one, before the rendering, after null ones, or copies of them with other handles, nor does a pipeline with
//   dynamic states or another layout, or one in a secondary command buffer. After an empty secondary one the driver draws nothing or crashes.
// - Without other ones, tessellation, geometry and mesh shaders are lost too, linked or not. With tessellation the submit can even lose the device.
// - Other ones in one stage aren't always enough: not in the pixel stage of a linked vertex and pixel shader, nor in the pixel or the geometry stage of
//   linked ones with geometry. In each stage they are, for all of these.
// So it seems to compare their code. Luma's writes a value that no game's does, and is there in each stage the game has bound.
void BindOthers(const DeviceState& state, VkCommandBuffer command_buffer, const Bindings& bindings)
{
   BindStages(state, command_buffer, [&](ShaderStage stage) {
      const VkShaderEXT other = state.others[size_t(stage)];
      const bool is_bound = bindings.game[size_t(stage)].value_or(VK_NULL_HANDLE) != VK_NULL_HANDLE;
      return other != VK_NULL_HANDLE && is_bound ? std::optional(other) : std::nullopt;
   });
}

// The game has a shader object in the stage: the device has its feature on
void MakeOther(DeviceState& state, VkShaderStageFlagBits flag)
{
   if (!state.needs_others || flag == VK_SHADER_STAGE_COMPUTE_BIT)
      return;
   const std::optional<ShaderStage> stage = GetStage(flag);
   if (!stage)
   {
      static std::once_flag reported;
      std::call_once(reported, [&] { Log::Warning("Shaders: Luma has no shader object for the game's stage 0x{:X}: AMD's driver may lose its draws after Luma's passes", uint32_t(flag)); });
      return;
   }
   std::scoped_lock lock(state.others_mutex);
   if (std::exchange(state.others_made[size_t(*stage)], true))
      return;
   const std::span<const uint32_t> code = GetOtherShader(*stage);
   const VkShaderCreateInfoEXT info = {.sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT,
      .stage = flag,
      .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT,
      .codeSize = code.size_bytes(),
      .pCode = code.data(),
      .pName = "main"};
   VkShaderEXT handle = VK_NULL_HANDLE;
   Hooks::Scope::Guard scope;
   if (const VkResult result = state.functions.CreateShadersEXT(state.device, 1, &info, nullptr, &handle); result != VK_SUCCESS)
   {
      constexpr std::array<std::string_view, STAGE_COUNT> NAMES = {"vertex", "hull", "domain", "geometry", "pixel", "compute", "amplification", "mesh"};
      Log::Warning("Shaders: Luma's {} shader object couldn't be made ({}): AMD's driver may lose the game's draws with one after Luma's passes", NAMES[size_t(*stage)], int32_t(result));
   }
   else
      state.others[size_t(*stage)] = handle;
}

// With the shader's mutex held
std::expected<VkShaderEXT, std::string> MakeVersion(const DeviceState& state, GameShader& shader, const std::shared_ptr<const CompiledShader>& compiled, bool has_luma_set)
{
   const auto made = std::ranges::find_if(
      shader.versions, [&](const Version& version) { return version.has_luma_set == has_luma_set && HasSameCode(version.compiled.get(), compiled.get()); });
   if (made != shader.versions.end())
      return made->handle;
   if (!shader.copy || shader.destroyed)
      return std::unexpected(shader.error);
   if (!shader.copy->left_out.empty())
      return std::unexpected(shader.copy->left_out);
   VkPipelineShaderStageCreateInfo stage = shader.copy->stages.front();
   const VkShaderModuleCreateInfo* code = Tracking::Vulkan::GetInlineCode(stage);
   const std::span<const uint32_t> words =
      compiled ? Spirv::GetWords(compiled->bytecode) : std::span<const uint32_t>(code->pCode, code->codeSize / sizeof(uint32_t));
   const std::vector<uint32_t> patched = state.upgrades ? Resources::Upgrade::Vulkan::PatchShader(*state.upgrades, words) : std::vector<uint32_t>();
   Arena arena; // For the driver's call
   SetModule(stage, VK_NULL_HANDLE, !compiled || compiled->is_patch, {}, arena); // Takes the code out of its chain
   VkShaderCreateInfoEXT info = shader.info;
   info.pNext = stage.pNext;
   info.codeSize = patched.empty() ? words.size_bytes() : patched.size() * sizeof(uint32_t);
   info.pCode = patched.empty() ? words.data() : patched.data();
   info.pName = stage.pName;
   info.pSpecializationInfo = stage.pSpecializationInfo;
   if (has_luma_set)
   {
      info.setLayoutCount = uint32_t(shader.luma_set_layouts.size());
      info.pSetLayouts = shader.luma_set_layouts.data();
   }
   VkShaderEXT handle = VK_NULL_HANDLE;
   Hooks::Scope::Guard scope;
   if (const VkResult result = state.functions.CreateShadersEXT(state.device, 1, &info, nullptr, &handle); result != VK_SUCCESS)
      return std::unexpected(std::format("the driver refused it ({})", int32_t(result)));
   shader.versions.push_back({compiled, has_luma_set, handle});
   return handle;
}

void LogFailure(const GameShader& shader, const std::string& error)
{
   Log::Error("Shaders: a shader object couldn't be replaced, the game's runs: 0x{:08X}. {}", shader.hash, error);
#if DEVELOPMENT
   if (IsPurple(shader.hash))
      SetPurpleError(shader.hash, std::format("its shader object couldn't be made again: {}", error));
#endif
}

// Makes the shader follow the variants. False if the new one couldn't be made: the game's runs.
bool Apply(DeviceState& state, GameShader& shader)
{
   std::scoped_lock lock(shader.mutex);
   if (shader.destroyed || shader.hash == 0 || !state.store)
      return true;
   const std::shared_ptr<const Choice> current = shader.choice;
   Choice next;
   next.compiled = Choose(*state.store, shader.hash, shader.stage, next.source);
   if (HasSameCode(next.compiled.get(), current->compiled.get()))
      return true;
   if (next.compiled)
   {
      // What it shares with the other stages is only known at the bind, which checks it
      const bool reads_luma = next.compiled->luma_set;
      if (!reads_luma || !shader.luma_set_layouts.empty())
      {
         if (const std::expected<VkShaderEXT, std::string> made = MakeVersion(state, shader, next.compiled, reads_luma); !made)
         {
            LogFailure(shader, made.error());
            next.failed = true;
         }
      }
      state.has_variants = true; // Never back to false: other threads set it too
   }
   const bool worked = !next.failed;
   shader.choice = std::make_shared<const Choice>(std::move(next));
   return worked;
}

// With `combinations_mutex` held
std::shared_ptr<const Combination> Make(const DeviceDispatch& dispatch, DeviceState& state, const std::array<std::shared_ptr<GameShader>, STAGE_COUNT>& shaders, const Key& key,
   const std::array<Source, STAGE_COUNT>& sources)
{
   auto made = std::make_shared<Combination>(Combination{.key = key});
   const auto first = std::ranges::find_if(shaders, [](const auto& shader) { return shader != nullptr; });
   std::expected<std::vector<Texture>, std::string> textures = GetTextures(key);
   std::string error = textures ? GetRefusal(dispatch, key, *textures, (*first)->model, (*first)->luma.error) : textures.error();
   const bool reads_luma = ReadsLuma(key);
   for (size_t i = 0; i < STAGE_COUNT && error.empty(); i++)
   {
      if (!shaders[i])
         continue;
      made->handles[i] = shaders[i]->handle;
      if (!key[i] && !reads_luma && !shaders[i]->linked)
         continue;
      std::scoped_lock lock(shaders[i]->mutex);
      const std::expected<VkShaderEXT, std::string> version = MakeVersion(state, *shaders[i], key[i], reads_luma);
      if (version)
         made->handles[i] = *version;
      else
         error = std::format("0x{:08X} can't be made again: {}", shaders[i]->hash, version.error());
   }
   if (!error.empty())
   {
      for (size_t i = 0; i < STAGE_COUNT; i++)
      {
         if (key[i])
            LogFailure(*shaders[i], error);
      }
      return made;
   }
   Built built = {.compiled = key, .sources = sources, .reads_luma = reads_luma, .model = (*first)->model, .textures = std::move(*textures), .reads_samplers = ReadsSamplers(key)};
   if (reads_luma)
      built.luma_layout = (*first)->luma.layout->handle;
#if DEVELOPMENT
   for (size_t i = 0; i < STAGE_COUNT; i++)
      built.purple |= key[i] && IsPurple(shaders[i]->hash);
#endif
   made->built = std::make_shared<const Built>(std::move(built));
   return made;
}

// What to bind in place of the game's shaders, null for them
std::shared_ptr<const Combination> Find(const DeviceDispatch& dispatch, DeviceState& state, const Bindings& bindings, VkPipelineBindPoint bind_point)
{
   const bool runs_all = Settings::IsEnabled() && IsLoaded();
#if DEVELOPMENT
   const bool replaces = state.has_variants.load(std::memory_order_acquire); // Purple ones at least
#else
   const bool replaces = runs_all && state.has_variants.load(std::memory_order_acquire);
#endif
   if (!replaces)
      return nullptr;
   Handles handles = {};
   std::array<std::shared_ptr<GameShader>, STAGE_COUNT> shaders;
   Key key;
   std::array<Source, STAGE_COUNT> sources = {};
   for (size_t i = 0; i < STAGE_COUNT; i++)
   {
      if (GetBindPoint(ShaderStage(i)) != bind_point || !bindings.game[i] || *bindings.game[i] == VK_NULL_HANDLE)
         continue;
      handles[i] = *bindings.game[i];
      shaders[i] = FindShader(state, handles[i]);
      if (!shaders[i])
         return nullptr; // Made before Luma's hooks
      const std::shared_ptr<const Choice> choice = shaders[i]->choice;
      key[i] = choice->compiled;
      sources[i] = choice->source;
   }
   if (IsEmpty(key))
      return nullptr;
   std::shared_ptr<const Combination> found;
   {
      std::scoped_lock lock(state.combinations_mutex);
      std::shared_ptr<const Combination>& kept = state.combinations[handles];
      if (!kept || kept->key != key)
         kept = Make(dispatch, state, shaders, key, sources);
      found = kept;
   }
   return found->built && (runs_all || found->built->purple) ? found : nullptr;
}

void DestroyVersions(const DeviceDispatch& dispatch, const DeviceState& state, GameShader& shader)
{
   {
      std::scoped_lock lock(shader.mutex);
      shader.destroyed = true;
      Hooks::Scope::Guard scope;
      for (const Version& version : shader.versions)
         state.functions.DestroyShaderEXT(state.device, version.handle, nullptr);
      shader.versions.clear();
      shader.luma.layout.reset();
   }
   if (shader.copy)
      ReleaseSetLayouts(dispatch, shader.set_layouts);
}

// What the shader is made again with. Now: the game can destroy its set layouts right after this.
void Copy(const DeviceDispatch& dispatch, GameShader& shader, const VkShaderCreateInfoEXT& info)
{
   const VkShaderModuleCreateInfo code = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .pNext = info.pNext, .codeSize = info.codeSize, .pCode = static_cast<const uint32_t*>(info.pCode)};
   std::expected<std::unique_ptr<PipelineCopy>, std::string> copy = CopyPipeline(VkComputePipelineCreateInfo{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .pNext = &code,
         .stage = info.stage,
         .pName = info.pName,
         .pSpecializationInfo = info.pSpecializationInfo}});
   if (!copy)
   {
      shader.error = std::move(copy.error());
      return;
   }
   shader.copy = std::move(*copy);
   shader.set_layouts.assign(info.pSetLayouts, info.pSetLayouts + info.setLayoutCount);
   shader.push_ranges.assign(info.pPushConstantRanges, info.pPushConstantRanges + info.pushConstantRangeCount);
   KeepSetLayouts(dispatch, shader.set_layouts);
   shader.info = {.sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT,
      .flags = info.flags & ~DROPPED_FLAGS,
      .stage = info.stage,
      .nextStage = info.nextStage,
      .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT,
      .setLayoutCount = info.setLayoutCount,
      .pSetLayouts = shader.set_layouts.data(),
      .pushConstantRangeCount = info.pushConstantRangeCount,
      .pPushConstantRanges = shader.push_ranges.data()};
   if (info.flags & DESCRIPTOR_HEAP_FLAG)
   {
      shader.model = Model::Heaps;
      shader.luma.error = "the game's shader objects read descriptor heaps";
      return;
   }
   const VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = info.setLayoutCount,
      .pSetLayouts = shader.set_layouts.data(),
      .pushConstantRangeCount = info.pushConstantRangeCount,
      .pPushConstantRanges = shader.push_ranges.data()};
   // Only the set layouts tell which of the two they are for
   for (const Model model : {Model::Sets, Model::Buffers})
   {
      LumaLayoutResult luma = CreateLumaLayout(dispatch, layout, model);
      if (!luma.layout && !shader.luma.error.empty())
         break;
      shader.model = model;
      shader.luma = std::move(luma);
      if (shader.luma.layout)
      {
         shader.luma_set_layouts = GetLumaSets(dispatch)->GetSetLayouts(shader.set_layouts, model).value();
         break;
      }
   }
}

bool IsAmdDriver(const DeviceDispatch& dispatch)
{
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   if (!instance || !instance->get_instance_proc_addr)
      return false;
   VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
   VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
   for (const char* name : {"vkGetPhysicalDeviceProperties2", "vkGetPhysicalDeviceProperties2KHR"})
   {
      if (const auto get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(instance->get_instance_proc_addr(instance->instance, name)))
      {
         get_properties(dispatch.physical_device, &properties);
         break;
      }
   }
   return driver.driverID == VK_DRIVER_ID_AMD_PROPRIETARY;
}
} // namespace

void OnCreateDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !std::ranges::contains(dispatch->creation.extensions, VK_EXT_SHADER_OBJECT_EXTENSION_NAME))
      return;
   auto state = std::make_shared<DeviceState>();
   state->device = device;
   state->functions = dispatch->functions;
   state->needs_others = IsAmdDriver(*dispatch);
   if (dispatch->variants)
   {
      state->store = IsNeeded() ? GetStore(device) : nullptr;
      state->upgrades = Resources::Upgrade::Vulkan::HasUpgrades(*dispatch) ? dispatch->upgrades : nullptr;
   }
   dispatch->shader_objects = std::move(state);
}

void OnDestroyDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->shader_objects)
      return;
   DeviceState& state = *dispatch->shader_objects;
   std::scoped_lock lock(state.lifetime_mutex);
   state.destroyed = true;
   std::unordered_map<uint64_t, std::shared_ptr<GameShader>> shaders;
   {
      std::scoped_lock shaders_lock(state.shaders_mutex);
      shaders.swap(state.shaders);
   }
   for (const auto& [handle, shader] : shaders)
      DestroyVersions(*dispatch, state, *shader);
   {
      Hooks::Scope::Guard scope;
      for (std::atomic<VkShaderEXT>& other : state.others)
         state.functions.DestroyShaderEXT(state.device, other.exchange(VK_NULL_HANDLE), nullptr);
   }
   // The threads' cached dispatch can outlive the device, and would keep the store alive
   state.store.reset();
   state.upgrades.reset();
   std::scoped_lock combinations_lock(state.combinations_mutex);
   state.combinations.clear();
}

void OnCreate(const DeviceDispatch& dispatch, VkShaderEXT shader, const VkShaderCreateInfoEXT& info)
{
   if (dispatch.shader_objects)
      MakeOther(*dispatch.shader_objects, info.stage);
   const std::optional<ShaderStage> stage = GetStage(info.stage);
   if (!dispatch.shader_objects || !dispatch.shader_objects->store || !stage)
      return;
   DeviceState& state = *dispatch.shader_objects;
   auto added = std::make_shared<GameShader>();
   added->handle = shader;
   added->stage = *stage;
   added->linked = (info.flags & VK_SHADER_CREATE_LINK_STAGE_BIT_EXT) != 0;
   if (info.codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT)
   {
      added->hash = TrackCode(dispatch, {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = info.codeSize, .pCode = static_cast<const uint32_t*>(info.pCode)});
      // Any of them may be bound with a replaced one, which then needs a copy
      Copy(dispatch, *added, info);
   }
   else
   {
      added->error = "the game has only the driver's binary of it";
      if (static std::atomic<bool> logged = false; !logged.exchange(true))
         Log::Warning("Vulkan: the game creates shader objects from the driver's binaries, whose shaders Luma can't replace");
   }
   std::shared_ptr<GameShader> kept;
   {
      std::scoped_lock lock(state.shaders_mutex);
      std::shared_ptr<GameShader>& entry = state.shaders[ToId(shader)];
      if (!entry)
         entry = added;
      entry->count++;
      kept = entry;
   }
   // One created alike has the handle
   if (kept != added)
      DestroyVersions(dispatch, state, *added);
   // Once it's listed: a publication meanwhile isn't missed
   Apply(state, *kept);
}

void OnDestroy(const DeviceDispatch& dispatch, VkShaderEXT shader)
{
   if (!dispatch.shader_objects)
      return;
   DeviceState& state = *dispatch.shader_objects;
   std::shared_ptr<GameShader> removed;
   {
      std::scoped_lock lock(state.shaders_mutex);
      const auto it = state.shaders.find(ToId(shader));
      if (it == state.shaders.end() || --it->second->count > 0)
         return;
      removed = std::move(it->second);
      state.shaders.erase(it);
   }
   {
      std::scoped_lock lock(state.combinations_mutex);
      std::erase_if(state.combinations, [&](const auto& entry) { return std::ranges::contains(entry.first, shader); });
   }
   DestroyVersions(dispatch, state, *removed);
}

void Bind(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkShaderStageFlagBits> stages, const VkShaderEXT* shaders)
{
   dispatch.functions.CmdBindShadersEXT(command_buffer, uint32_t(stages.size()), stages.data(), shaders);
   if (!dispatch.shader_objects)
      return;
   DeviceState& state = *dispatch.shader_objects;
   Bindings* bindings = FindBindings(dispatch, command_buffer);
   if (!bindings)
   {
      std::scoped_lock lock(state.bindings_mutex);
      bindings = &state.bindings[command_buffer];
      state.binding_count = state.bindings.size();
   }
   std::array<bool, 2> changed = {};
   for (size_t i = 0; i < stages.size(); i++)
   {
      const std::optional<ShaderStage> stage = GetStage(stages[i]);
      if (!stage)
         continue;
      bindings->game[size_t(*stage)] = shaders ? shaders[i] : VK_NULL_HANDLE;
      changed[GetBindPoint(*stage)] = true;
   }
   for (const VkPipelineBindPoint bind_point : {VK_PIPELINE_BIND_POINT_GRAPHICS, VK_PIPELINE_BIND_POINT_COMPUTE})
   {
      if (!changed[bind_point])
         continue;
      const std::shared_ptr<const Combination> last = std::exchange(bindings->replaced[bind_point], Find(dispatch, state, *bindings, bind_point));
      // The game may have changed one stage of them
      if (last || bindings->replaced[bind_point])
         BindAll(state, command_buffer, bind_point, *bindings, bindings->replaced[bind_point].get());
   }
}

void OnBindPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point)
{
   Bindings* bindings = bind_point <= VK_PIPELINE_BIND_POINT_COMPUTE ? FindBindings(dispatch, command_buffer) : nullptr;
   if (!bindings)
      return;
   for (size_t i = 0; i < STAGE_COUNT; i++)
   {
      if (GetBindPoint(ShaderStage(i)) == bind_point)
         bindings->game[i].reset();
   }
   bindings->replaced[bind_point].reset();
}

void Forget(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   if (!dispatch.shader_objects || dispatch.shader_objects->binding_count.load(std::memory_order_acquire) == 0)
      return;
   std::scoped_lock lock(dispatch.shader_objects->bindings_mutex);
   dispatch.shader_objects->bindings.erase(command_buffer);
   dispatch.shader_objects->binding_count = dispatch.shader_objects->bindings.size();
}

std::shared_ptr<const Built> GetVariant(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point)
{
   const Bindings* bindings = FindBindings(dispatch, command_buffer);
   return bindings && bindings->replaced[bind_point] ? bindings->replaced[bind_point]->built : nullptr;
}

std::shared_ptr<const Built> Rebind(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, bool original)
{
   Bindings* bindings = FindBindings(dispatch, command_buffer);
   if (!bindings)
      return nullptr;
   bindings->replaced[bind_point] = original ? nullptr : Find(dispatch, *dispatch.shader_objects, *bindings, bind_point);
   Restore(dispatch, command_buffer, bind_point);
   return GetVariant(dispatch, command_buffer, bind_point);
}

void Restore(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point)
{
   if (const Bindings* bindings = FindBindings(dispatch, command_buffer))
      BindAll(*dispatch.shader_objects, command_buffer, bind_point, *bindings, bindings->replaced[bind_point].get());
}

void RestoreOverPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point)
{
   const Bindings* bindings = FindBindings(dispatch, command_buffer);
   if (!bindings)
      return;
   const DeviceState& state = *dispatch.shader_objects;
   if (state.needs_others && bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS)
      BindOthers(state, command_buffer, *bindings);
   BindAll(state, command_buffer, bind_point, *bindings, bindings->replaced[bind_point].get());
}

void BindGame(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point)
{
   if (const Bindings* bindings = FindBindings(dispatch, command_buffer))
      BindAll(*dispatch.shader_objects, command_buffer, bind_point, *bindings, nullptr);
}

void AddStats(const DeviceDispatch& dispatch, Stats& stats)
{
   if (!dispatch.shader_objects)
      return;
   std::shared_lock lock(dispatch.shader_objects->shaders_mutex);
   for (const auto& [handle, shader] : dispatch.shader_objects->shaders)
   {
      const std::shared_ptr<const Choice> choice = shader->choice;
      stats.pipelines += shader->copy != nullptr;
      stats.ready += choice->compiled && !choice->failed;
      stats.failed += choice->failed;
   }
}

uint32_t Update(DeviceState& state)
{
   std::vector<std::shared_ptr<GameShader>> shaders;
   {
      std::shared_lock lock(state.shaders_mutex);
      for (const auto& [handle, shader] : state.shaders)
         shaders.push_back(shader);
   }
   uint32_t failed = 0;
   for (const std::shared_ptr<GameShader>& shader : shaders)
   {
      std::shared_lock lock(state.lifetime_mutex);
      if (state.destroyed)
         break;
      failed += !Apply(state, *shader);
   }
   return failed;
}
} // namespace ShaderObjects
} // namespace Vulkan
} // namespace Variants
} // namespace Shaders
} // namespace Luma
