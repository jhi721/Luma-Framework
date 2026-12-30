#include "Shaders/Vulkan/VulkanVariants.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <deque>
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

#include "Common/LookupCache.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanAddressExtension.hpp"
#include "Hooks/Vulkan/VulkanTable.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderInvariants.hpp"
#include "Shaders/ShaderPatching.hpp"
#include "Shaders/Shaders.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/Vulkan/VulkanPipelineCopy.hpp"
#include "Shaders/Vulkan/VulkanPurple.hpp"
#include "Shaders/Vulkan/VulkanShaderObjects.hpp"
#include "System/JobQueue.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"
#include "Utils/Hash.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"

namespace Luma {
namespace Shaders {
namespace Variants {
namespace Vulkan {
namespace {
namespace MotionVectors = Effects::MotionVectors::Vulkan;
using Resources::LumaCBuffers::Vulkan::DeviceSets;
using Resources::LumaCBuffers::Vulkan::Model;
using Resources::Upgrade::Vulkan::FormatPair;
using Resources::Upgrade::Vulkan::TargetFormats;
using Tracking::Vulkan::GetStage;
using Tracking::Vulkan::ToId;

enum class ObjectKind : uint8_t
{
   Module,
   PipelineLayout,
   RenderPass,
   Pipeline, // A library
   SetLayout, // Of a shader object
};

// x86: every handle is the same number type, so the kind tells them apart
using ObjectId = std::pair<ObjectKind, uint64_t>;

// One of the game's that copies name
struct KeptObject
{
   uint32_t users = 0;
   uint32_t destroys = 0; // The game's: a driver may give two objects created alike the same handle
   std::optional<VkAllocationCallbacks> allocator;
};

// Of the game's pipelines with one handle, which a driver may give to several created alike: they share it, and it goes with the last one's
// destruction
template <typename Object>
struct Shared
{
   std::shared_ptr<Object> object;
   uint32_t count = 0;
};

// By handle
template <typename Object>
using SharedTable = std::unordered_map<uint64_t, Shared<Object>>;

// The one that is kept: another with the handle, or `added`
template <typename Object>
std::shared_ptr<Object> AddShared(SharedTable<Object>& table, uint64_t handle, const std::shared_ptr<Object>& added)
{
   Shared<Object>& entry = table[handle];
   if (entry.count++ == 0)
      entry.object = added;
   return entry.object;
}

// Null while another has the handle
template <typename Object>
std::shared_ptr<Object> RemoveShared(SharedTable<Object>& table, uint64_t handle)
{
   const auto it = table.find(handle);
   if (it == table.end() || --it->second.count > 0)
      return nullptr;
   const std::shared_ptr<Object> removed = std::move(it->second.object);
   table.erase(it);
   return removed;
}

struct ModuleCode
{
   uint32_t hash = 0;
   uint32_t push_data_end = 0; // With descriptor heaps
};

// A shader the game asked an identifier for
struct IdentifiedCode
{
   ModuleCode code;
   StoredCode words;
};

struct GameModule
{
   ModuleCode code;
   uint32_t count = 0; // Modules with this handle
};

// Of a command buffer being recorded
struct CommandBindings
{
   std::array<std::optional<LumaBinding>, 2> luma; // Of the current pipelines, by bind point
   // The next call needs `luma` bound (sets and buffers), or if there is none the game's sets as they were before it. Changed by SetUnbound.
   std::array<bool, 2> unbound = {};
   // Descriptor heaps. The push data is the same for both bind points.
   bool followed = false; // From its start on: what comes next is known
   std::array<bool, 2> uses_push_data = {}; // The bound game pipeline reads the bytes Luma takes
   bool has_luma_push_data = false; // They hold Luma's
   std::optional<std::array<std::byte, DeviceSets::PUSH_DATA_SIZE>> push_data; // The game's in their place

   // Of either bind point
   std::optional<LumaBinding> GetHeapBinding() const
   {
      std::optional<LumaBinding> found;
      for (const std::optional<LumaBinding>& binding : luma)
      {
         if (binding && binding->model == Model::Heaps)
            found = binding;
      }
      return found;
   }
};

// One of the game's
struct GameLayout
{
   // By the model of the pipelines it can be used for, Sets and Buffers: only one without sets of its own has both
   std::array<LumaLayoutResult, 2> luma;
   std::shared_ptr<const MotionVectors::Layout> motion_vectors; // Null without them
   uint32_t count = 0; // Layouts with this handle
};

// The same pipeline as `base` (null for the game's), for other formats
struct Formatted
{
   const Built* base = nullptr;
   std::shared_ptr<const Built> built;
   const Formatted* last = nullptr; // The one made before
};

// What a pipeline is made with besides the game's own state
struct Output
{
   const TargetFormats* formats = nullptr; // Null for the game's
   bool unblended = false; // Its targets get what the shader writes
};

// What a pipeline's shaders are, by stage
struct GameShaders
{
   std::array<uint32_t, STAGE_COUNT> hashes = {};
   StageSet stages;
   uint32_t push_data_end = 0; // With descriptor heaps, what they read of it. UINT32_MAX when some of them aren't known.
};

// A pipeline library (VK_EXT_graphics_pipeline_library): some subsets of the state, for the pipelines linked from it. Never bound. The game must
// keep it until what is linked from it is gone, other libraries too: what it names lives as long.
struct Library
{
   std::shared_ptr<const PipelineCopy> copy; // Null when it can't be made again
   std::string copy_error;
   GameShaders shaders;
   std::vector<std::shared_ptr<const Library>> libraries; // What it's linked from itself
   const std::string* game_pass = nullptr;
   std::vector<ObjectId> kept;
};

// How the game linked a pipeline, to link one for other formats: only the subsets that name them are compiled again, and the shaders stay
// the very same, which passes that test for equal depth rely on
struct Link
{
   std::shared_ptr<const PipelineCopy> own; // Its create info, with the subsets that aren't a library's
   std::vector<VkPipeline> libraries;
   std::shared_ptr<const PipelineCopy> output; // Of the fragment output subset: `own`, or a library's
   size_t output_index = SIZE_MAX; // In `libraries`
};

struct GamePipeline
{
   std::shared_ptr<const PipelineCopy> copy; // Whole. Null when it can't be copied (Development and Test: a file added later then says why)
   std::string copy_error;
   std::optional<Link> link; // Of one linked from libraries, when it can be linked again
   GameShaders shaders;
   std::vector<ObjectId> kept;
   Model model = Model::Sets;
   LumaLayoutResult luma; // Without a layout for Heaps
   std::atomic<const std::shared_ptr<const Built>*> built = nullptr; // What binds take, of `made`. Null for the game's.
   std::atomic<bool> failed = false; // Its replaced shaders couldn't be built
   bool lost_logged = false; // MakeFormatted: tried again at each bind. With `mutex`.

   // Of a graphics one, to know the passes it draws in. Null and empty for one that couldn't be copied: it's taken to fit.
   const std::string* game_pass = nullptr;
   uint32_t subpass = 0;
   std::atomic<const Formatted*> formatted = nullptr; // The last one of `made_formatted`. Null until a pass needs one.

   std::mutex mutex; // Held while a variant is made
   Key current; // What `built` (or none) was chosen for
#if DEVELOPMENT
   // By what they are bound in place of (null for the game's). The errors too: it isn't tried again.
   std::vector<std::pair<const Built*, std::expected<std::shared_ptr<const Built>, std::string>>> unblended;
#endif
   // Every one made, until the game destroys its own: command buffers recorded with them may be submitted again. Binds read them without a lock, so
   // they stay where they are.
   std::deque<std::shared_ptr<const Built>> made;
   std::deque<Formatted> made_formatted; // Until this dies: GetStats reads them too
   bool destroyed = false;

   // With its targets and blending. Null when it couldn't be copied.
   const PipelineCopy* GetOutputCopy() const { return copy ? copy.get() : (link ? link->output.get() : nullptr); }
};

bool Same(const Key& a, const Key& b)
{
   return std::ranges::equal(a, b, [](const auto& first, const auto& second) { return HasSameCode(first.get(), second.get()); });
}
} // namespace

LumaLayout::~LumaLayout()
{
   Hooks::Scope::Guard scope;
   destroy(device, handle, nullptr);
}

bool HasSameCode(const CompiledShader* a, const CompiledShader* b)
{
   return a == b || (a && b && a->bytecode == b->bytecode);
}

bool IsEmpty(const Key& key)
{
   return std::ranges::none_of(key, [](const auto& compiled) { return compiled != nullptr; });
}

struct DeviceState
{
   VkDevice device = VK_NULL_HANDLE;
   Hooks::Vulkan::DeviceFunctions functions;
   std::shared_ptr<Store> store; // Null when no shader can be replaced
   std::shared_ptr<Resources::Upgrade::Vulkan::DeviceState> upgrades; // Null when nothing is upgraded
   std::shared_ptr<MotionVectors::State> motion_vectors; // Null when the game's module has none
   bool replaces_address_extension = false; // DeviceCreation's
   std::atomic<bool> unknown_logged = false; // Pipelines without shaders to name: there can be thousands
   std::atomic<bool> left_out_logged = false;

   // Shared while a job works with the device, which dies under the exclusive lock
   std::shared_mutex lifetime_mutex;
   bool destroyed = false;

   // Neither is held with another lock
   std::mutex objects_mutex;
   std::unordered_map<uint64_t, GameModule> modules;
   std::unordered_map<std::string, IdentifiedCode> identified; // By the identifiers that pipelines have in place of the code. Kept while the device lives.
   std::map<ObjectId, KeptObject> kept;
   SharedTable<const std::vector<UsedState>> render_passes; // By subpass
   std::unordered_map<uint64_t, GameLayout> layouts;
   SharedTable<const VkDescriptorSetLayoutCreateFlags> set_layouts; // Those with flags
   std::shared_mutex pipelines_mutex;
   SharedTable<Library> libraries; // With `pipelines_mutex`
   Hooks::Vulkan::Table<GamePipeline, 1024> pipelines;

   std::unique_ptr<DeviceSets> luma_sets; // Null when the device can't have them
   std::string luma_error; // Why
   bool has_textures = false; // Resources::Database::Vulkan has Luma's for this device
   bool follows_objects = false; // Tracking::Vulkan has the game's
   bool advanced_blending = false; // VK_EXT_blend_operation_advanced
   bool takes_inline_code = false; // Pipelines can be made with code in place of modules
   std::unordered_map<uint64_t, uint32_t> push_data_users; // Pipelines that read the push data Luma takes, counted by handle. With `pipelines_mutex`.
   std::shared_mutex bindings_mutex; // Of the map alone, an entry is its recording thread's. Never held with another lock.
   std::unordered_map<VkCommandBuffer, CommandBindings> bindings; // Those with something of Luma's
   std::atomic<size_t> binding_count = 0; // Of `bindings`: most calls look nothing up
   std::atomic<uint32_t> unbound_count = 0; // Of their `unbound`: nor do most draws
   std::atomic<bool> uses_push_data = false; // A pipeline that needs Luma's was made: every command buffer is followed

   std::atomic<bool> has_built = false; // Any, ever: a bind looks nothing up before
   std::atomic<bool> updating = false; // A job makes variants
   std::atomic<uint32_t> pending = 0; // Pipelines it hasn't reached
   uint64_t applied_generation = 0; // Presenting thread
};

namespace {
void Destroy(DeviceState& state, const ObjectId& id, const std::optional<VkAllocationCallbacks>& allocator)
{
   Hooks::Scope::Guard scope;
   const VkAllocationCallbacks* callbacks = allocator ? &*allocator : nullptr;
   switch (id.first)
   {
   case ObjectKind::Module: state.functions.DestroyShaderModule(state.device, (VkShaderModule)id.second, callbacks); break;
   case ObjectKind::PipelineLayout: state.functions.DestroyPipelineLayout(state.device, (VkPipelineLayout)id.second, callbacks); break;
   case ObjectKind::RenderPass: state.functions.DestroyRenderPass(state.device, (VkRenderPass)id.second, callbacks); break;
   case ObjectKind::Pipeline: state.functions.DestroyPipeline(state.device, (VkPipeline)id.second, callbacks); break;
   case ObjectKind::SetLayout: state.functions.DestroyDescriptorSetLayout(state.device, (VkDescriptorSetLayout)id.second, callbacks); break;
   }
}

// With `objects_mutex` held
void ForgetModules(DeviceState& state, const ObjectId& id, uint32_t count)
{
   if (id.first != ObjectKind::Module)
      return;
   const auto it = state.modules.find(id.second);
   if (it == state.modules.end())
      return;
   it->second.count -= std::min(it->second.count, count);
   if (it->second.count == 0)
      state.modules.erase(it);
}

void KeepObject(DeviceState& state, std::vector<ObjectId>& kept, ObjectKind kind, uint64_t handle)
{
   if (handle == 0)
      return;
   const ObjectId id = {kind, handle};
   std::scoped_lock lock(state.objects_mutex);
   state.kept[id].users++;
   kept.push_back(id);
}

void ReleaseObjects(DeviceState& state, std::vector<ObjectId>& kept)
{
   for (const ObjectId& id : kept)
   {
      KeptObject last;
      {
         std::scoped_lock lock(state.objects_mutex);
         const auto it = state.kept.find(id);
         if (it == state.kept.end() || --it->second.users > 0)
            continue;
         last = it->second;
         state.kept.erase(it);
         ForgetModules(state, id, last.destroys);
      }
      for (uint32_t i = 0; i < last.destroys; i++)
         Destroy(state, id, last.allocator);
   }
   kept.clear();
}

void KeepObjects(DeviceState& state, std::vector<ObjectId>& kept, const PipelineCopy& copy)
{
   for (const VkPipelineShaderStageCreateInfo& stage : copy.stages)
      KeepObject(state, kept, ObjectKind::Module, ToId(stage.module));
   KeepObject(state, kept, ObjectKind::PipelineLayout, ToId(copy.compute ? copy.compute_info.layout : copy.graphics.layout));
   KeepObject(state, kept, ObjectKind::RenderPass, ToId(copy.graphics.renderPass));
}

bool DestroyLater(const DeviceDispatch& dispatch, const ObjectId& id, const VkAllocationCallbacks* allocator)
{
   if (!dispatch.variants || id.second == 0)
      return false;
   DeviceState& state = *dispatch.variants;
   std::scoped_lock lock(state.objects_mutex);
   const auto it = state.kept.find(id);
   if (it == state.kept.end())
   {
      ForgetModules(state, id, 1);
      return false;
   }
   it->second.destroys++;
   if (allocator)
      it->second.allocator = *allocator;
   return true;
}

Key Choose(const DeviceState& state, const GamePipeline& pipeline, std::array<Source, STAGE_COUNT>& sources)
{
   Key key;
   for (size_t i = 0; state.store && i < STAGE_COUNT; i++)
   {
      if (pipeline.shaders.stages.Has(ShaderStage(i)))
         key[i] = Vulkan::Choose(*state.store, pipeline.shaders.hashes[i], ShaderStage(i), sources[i]);
   }
   return key;
}

std::string DescribeStages(const GamePipeline& pipeline, const Key& key)
{
   std::string text;
   for (size_t i = 0; i < STAGE_COUNT; i++)
   {
      if (pipeline.shaders.stages.Has(ShaderStage(i)))
         text += std::format("{}0x{:08X}{}", text.empty() ? "" : ", ", pipeline.shaders.hashes[i], key[i] ? " (replaced)" : "");
   }
   return text;
}

// Why the replaced shaders can't be bound, empty if they can. `error` is the one of the layout with Luma's set.
std::string GetRefusal(const DeviceState& state, const Key& key, std::span<const Texture> textures, Model model, std::string_view error)
{
   const bool reads_luma = ReadsLuma(key);
   if (reads_luma && !error.empty())
      return std::format("Luma's cbuffers and textures can't be bound: {}", error);
   const bool reads_samplers = reads_luma && ReadsSamplers(key);
   for (const auto& compiled : key)
   {
      if (compiled && !compiled->unknown_resource.empty())
         return std::format("\"{}\", which it reads in Luma's descriptor set, isn't a resource of Luma's", compiled->unknown_resource);
   }
   if (!textures.empty() || reads_samplers)
   {
      if (const std::string refusal = state.luma_sets->GetTextureError(model); !refusal.empty())
         return std::format("it reads Luma's textures or static samplers: {}", refusal);
      if (model == Model::Heaps && !state.follows_objects)
         return "it reads Luma's textures or static samplers in the game's descriptor heaps, which aren't followed: the game's module has no draw callback or texture of its own";
   }
   if (!textures.empty() && !state.has_textures)
      return "it reads Luma's textures, and the game's module has no draw callback or texture of its own that would fill them";
   return {};
}
} // namespace

std::shared_ptr<const CompiledShader> Choose(Store& store, uint32_t hash, ShaderStage stage, Source& source)
{
   Choice forced = Choice::Auto;
#if DEVELOPMENT
   if (const Database::Shader* shader = Database::Find(hash))
   {
      forced = shader->forced_variant.load(std::memory_order_relaxed);
      if (std::shared_ptr<const CompiledShader> purple = GetPurple(*shader, stage))
         return purple;
   }
#endif
   if (forced == Choice::Original)
      return nullptr;
   for (const Variant& variant : GetVariants(store, hash))
   {
      if (!variant.compiled || (forced != Choice::Auto && GetChoice(variant.source) != forced))
         continue;
      // A module has the same hash in all the stages it has an entry point for
      const bool is_of_stage = !variant.compiled->stage || *variant.compiled->stage == stage;
#if DEVELOPMENT || TEST
      // Compiled before the game created the original: checked now that it's known
      if (const std::string errors = Invariants::CheckVariant(Api::Vulkan, hash, variant.file, *variant.compiled); !errors.empty())
      {
         Reject(store, hash, variant.source, errors);
         continue;
      }
#endif
      if (!is_of_stage)
         continue;
      source = variant.source;
      return variant.compiled;
   }
   return nullptr;
}

bool ReadsLuma(const Key& key)
{
   return std::ranges::any_of(key, [](const auto& compiled) { return compiled && compiled->luma_set; });
}

bool ReadsSamplers(const Key& key)
{
   return std::ranges::any_of(key, [](const auto& compiled) {
      const std::optional<Spirv::Module> module = compiled && compiled->luma_set ? Spirv::Reflect(compiled->bytecode) : std::nullopt;
      return module && std::ranges::any_of(module->descriptors, [](const Spirv::Descriptor& descriptor) {
         return descriptor.space == Resources::Bindings::VULKAN_SET && descriptor.kind == Spirv::Descriptor::Kind::Sampler;
      });
   });
}

std::string GetRefusal(const DeviceDispatch& dispatch, const Key& key, std::span<const Texture> textures, Model model, std::string_view error)
{
   return GetRefusal(*dispatch.variants, key, textures, model, error);
}

std::expected<std::vector<Texture>, std::string> GetTextures(const Key& key)
{
   std::vector<Texture> textures;
   for (const auto& compiled : key)
   {
      const auto is_texture = [](const Request& request) { return Resources::Database::IsTexture(Resources::Database::Get(request.entry).kind); };
      if (!compiled || std::ranges::none_of(compiled->requests, is_texture))
         continue;
      const std::optional<Spirv::Module> module = Spirv::Reflect(compiled->bytecode);
      for (const Request& request : compiled->requests)
      {
         if (!module || !is_texture(request))
            continue;
         const auto descriptor = std::ranges::find_if(module->descriptors,
            [&](const Spirv::Descriptor& descriptor) { return descriptor.space == Resources::Bindings::VULKAN_SET && descriptor.slot == request.slot; });
         if (descriptor == module->descriptors.end())
            continue;
         if (descriptor->kind != Spirv::Descriptor::Kind::SampledImage || descriptor->array || descriptor->multisampled || descriptor->dimension == Spirv::Descriptor::Dimension::Other)
            return std::unexpected(std::format("\"{}\" has to be a texture without samples", descriptor->name));
         const auto same = std::ranges::find(textures, request.slot, [](const Texture& texture) { return texture.descriptor.slot; });
         if (same == textures.end())
            textures.push_back({request.entry, *descriptor});
         // The stages share the bindings
         else if (same->entry != request.entry || same->descriptor.dimension != descriptor->dimension || same->descriptor.arrayed != descriptor->arrayed)
            return std::unexpected(std::format("\"{}\" and \"{}\" of two stages have the same register", descriptor->name, same->descriptor.name));
      }
   }
   return textures;
}

namespace {
// Whether a pipeline for the game's formats would draw in a pass with these if none of its images were upgraded
bool Fits(const GamePipeline& pipeline, const TargetFormats& formats)
{
   const PipelineCopy* copy = pipeline.GetOutputCopy();
   if (!copy)
      return true;
   if (copy->compute)
      return false;
   if (formats.game_pass)
      return pipeline.game_pass == formats.game_pass;
   if (copy->graphics.renderPass != VK_NULL_HANDLE)
      return false;
   const VkPipelineRenderingCreateInfo rendering = copy->rendering.value_or(VkPipelineRenderingCreateInfo());
   // Either can be without an attachment the other has
   const auto fits = [](VkFormat format, const FormatPair& pair) { return format == pair.game || format == VK_FORMAT_UNDEFINED || pair.game == VK_FORMAT_UNDEFINED; };
   if (rendering.colorAttachmentCount != formats.colors.size() || !fits(rendering.depthAttachmentFormat, formats.depth) || !fits(rendering.stencilAttachmentFormat, formats.stencil))
      return false;
   for (size_t i = 0; i < formats.colors.size(); i++)
   {
      if (!fits(rendering.pColorAttachmentFormats[i], formats.colors[i]))
         return false;
   }
   return true;
}

// A pipeline create info's targets. Points to `colors` and `rendering`.
void SetTargets(VkGraphicsPipelineCreateInfo& info, const TargetFormats* formats, VkPipelineRenderingCreateInfo& rendering, std::vector<VkFormat>& colors)
{
   if (formats && formats->game_pass)
   {
      info.renderPass = formats->pass;
      return;
   }
   if (formats)
   {
      const auto replace = [](VkFormat format, const FormatPair& pair) { return format != VK_FORMAT_UNDEFINED && pair.real != VK_FORMAT_UNDEFINED ? pair.real : format; };
      colors.assign(rendering.pColorAttachmentFormats, rendering.pColorAttachmentFormats + rendering.colorAttachmentCount);
      for (size_t i = 0; i < colors.size(); i++)
         colors[i] = replace(colors[i], formats->colors[i]);
      rendering.pColorAttachmentFormats = colors.data();
      rendering.depthAttachmentFormat = replace(rendering.depthAttachmentFormat, formats->depth);
      rendering.stencilAttachmentFormat = replace(rendering.stencilAttachmentFormat, formats->stencil);
   }
   rendering.pNext = info.pNext;
   info.pNext = &rendering;
}

// A copy's create info. Points into itself and the copy.
struct GraphicsInfo
{
   VkGraphicsPipelineCreateInfo info;
   VkPipelineRenderingCreateInfo rendering;
   std::vector<VkFormat> colors;
   VkPipelineColorBlendStateCreateInfo blend = {};
   std::vector<VkPipelineColorBlendAttachmentState> blend_targets;

   GraphicsInfo(const PipelineCopy& copy, std::span<const VkPipelineShaderStageCreateInfo> stages, const Output& output)
       : info(copy.graphics), rendering(copy.rendering.value_or(VkPipelineRenderingCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO}))
   {
      info.stageCount = uint32_t(stages.size());
      info.pStages = stages.data();
      if (output.formats || copy.rendering)
         SetTargets(info, output.formats, rendering, colors);
      if (!output.unblended || !info.pColorBlendState)
         return;
      blend = *info.pColorBlendState;
      blend.logicOpEnable = VK_FALSE;
      if (blend.pAttachments)
         blend_targets.assign(blend.pAttachments, blend.pAttachments + blend.attachmentCount);
      for (VkPipelineColorBlendAttachmentState& target : blend_targets)
         target.blendEnable = VK_FALSE;
      blend.pAttachments = blend_targets.empty() ? nullptr : blend_targets.data();
      info.pColorBlendState = &blend;
   }

   GraphicsInfo(const GraphicsInfo&) = delete;
   GraphicsInfo& operator=(const GraphicsInfo&) = delete;
};

struct Created
{
   VkPipeline handle = VK_NULL_HANDLE;
   VkPipeline library = VK_NULL_HANDLE; // Of Luma's that it's linked from
};

// Draws nothing, for a pipeline that couldn't be made for the formats of its pass: the game's own would draw to images of other formats,
// which can take the device down
std::expected<Created, std::string> CreateEmpty(const DeviceState& state, const GamePipeline& pipeline, const TargetFormats& formats)
{
   // void main() {}
   constexpr std::array CODE = std::to_array<uint32_t>({0x07230203, 0x00010000, 0, 5, 0, (2 << 16) | 17, 1, (3 << 16) | 14, 0, 1, (5 << 16) | 15, 0, 1, 0x6E69616D, 0, (2 << 16) | 19, 2,
      (3 << 16) | 33, 3, 2, (5 << 16) | 54, 2, 1, 0, 3, (2 << 16) | 248, 4, (1 << 16) | 253, (1 << 16) | 56});
   Hooks::Scope::Guard scope;
   const VkShaderModuleCreateInfo module_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = CODE.size() * sizeof(uint32_t), .pCode = CODE.data()};
   const VkPipelineLayoutCreateInfo layout_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
   VkShaderModule module = VK_NULL_HANDLE;
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkPipeline created = VK_NULL_HANDLE;
   VkResult result = state.functions.CreateShaderModule(state.device, &module_info, nullptr, &module);
   if (result == VK_SUCCESS)
      result = state.functions.CreatePipelineLayout(state.device, &layout_info, nullptr, &layout);
   if (result == VK_SUCCESS)
   {
      const VkPipelineShaderStageCreateInfo stage = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = module, .pName = "main"};
      const VkPipelineVertexInputStateCreateInfo vertex_input = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      const VkPipelineInputAssemblyStateCreateInfo assembly = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
      const VkPipelineRasterizationStateCreateInfo rasterization = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .rasterizerDiscardEnable = VK_TRUE, .lineWidth = 1.f};
      VkGraphicsPipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
         .stageCount = 1,
         .pStages = &stage,
         .pVertexInputState = &vertex_input,
         .pInputAssemblyState = &assembly,
         .pRasterizationState = &rasterization,
         .layout = layout,
         .subpass = formats.game_pass ? pipeline.subpass : 0,
         .basePipelineIndex = -1};
      std::vector<VkFormat> game;
      for (const FormatPair& color : formats.colors)
         game.push_back(color.game);
      VkPipelineRenderingCreateInfo rendering = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
         .colorAttachmentCount = uint32_t(game.size()),
         .pColorAttachmentFormats = game.data(),
         .depthAttachmentFormat = formats.depth.game,
         .stencilAttachmentFormat = formats.stencil.game};
      if (pipeline.copy && pipeline.copy->rendering)
         rendering = *pipeline.copy->rendering;
      std::vector<VkFormat> colors;
      SetTargets(info, &formats, rendering, colors);
      result = state.functions.CreateGraphicsPipelines(state.device, VK_NULL_HANDLE, 1, &info, nullptr, &created);
   }
   state.functions.DestroyPipelineLayout(state.device, layout, nullptr);
   state.functions.DestroyShaderModule(state.device, module, nullptr);
   if (result != VK_SUCCESS)
      return std::unexpected(std::format("the driver refused it ({})", int32_t(result)));
   return Created{.handle = created};
}

std::expected<Created, std::string> Create(const DeviceState& state, const GamePipeline& pipeline, const Key& key, std::span<const Texture> textures,
   const Output& output)
{
   if (!pipeline.copy)
      return std::unexpected(pipeline.copy_error);
   if (std::string refusal = GetRefusal(state, key, textures, pipeline.model, pipeline.luma.error); !refusal.empty())
      return std::unexpected(std::move(refusal));
   const bool reads_luma = ReadsLuma(key);
   const bool maps_luma = reads_luma && pipeline.model == Model::Heaps;
   Arena arena; // For the driver's call
   const PipelineCopy& copy = *pipeline.copy;
   if (!IsEmpty(key) && !copy.left_out.empty())
      return std::unexpected(copy.left_out);
   Hooks::Scope::Guard scope;
   LoadedStages loaded(copy);
   if (!loaded.error.empty())
      return std::unexpected(std::move(loaded.error));
   std::vector<VkPipelineShaderStageCreateInfo>& stages = loaded.stages;
   std::vector<VkShaderModule> modules;
   VkResult result = VK_SUCCESS;
   for (VkPipelineShaderStageCreateInfo& stage : stages)
   {
      const std::optional<ShaderStage> index = GetStage(stage.stage);
      const CompiledShader* compiled = index ? key[size_t(*index)].get() : nullptr;
      if (!compiled)
         continue;
      const std::span<const uint32_t> code = Spirv::GetWords(compiled->bytecode);
      const std::vector<uint32_t> patched = state.upgrades ? Resources::Upgrade::Vulkan::PatchShader(*state.upgrades, code) : std::vector<uint32_t>();
      const VkShaderModuleCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
         .codeSize = patched.empty() ? code.size_bytes() : patched.size() * sizeof(uint32_t),
         .pCode = patched.empty() ? code.data() : patched.data()};
      VkShaderModule module = VK_NULL_HANDLE;
      result = state.functions.CreateShaderModule(state.device, &info, nullptr, &module);
      if (result != VK_SUCCESS)
         break;
      modules.push_back(module);
      if (!SetModule(stage, module, compiled->is_patch, maps_luma && compiled->luma_set ? state.luma_sets->GetMappings() : std::span<const VkDescriptorSetAndBindingMappingEXT>(), arena))
      {
         for (const VkShaderModule made : modules)
            state.functions.DestroyShaderModule(state.device, made, nullptr);
         return std::unexpected("Luma's cbuffers can't be bound: the game uses their descriptor set");
      }
   }
   VkPipeline created = VK_NULL_HANDLE;
   // Without the game's cache: it may be using it on another thread
   if (result == VK_SUCCESS && copy.compute)
   {
      VkComputePipelineCreateInfo info = copy.compute_info;
      info.stage = stages.front();
      if (reads_luma && !maps_luma)
         info.layout = pipeline.luma.layout->handle;
      result = state.functions.CreateComputePipelines(state.device, VK_NULL_HANDLE, 1, &info, nullptr, &created);
   }
   else if (result == VK_SUCCESS)
   {
      GraphicsInfo graphics(copy, stages, output);
      if (reads_luma && !maps_luma)
         graphics.info.layout = pipeline.luma.layout->handle;
      result = state.functions.CreateGraphicsPipelines(state.device, VK_NULL_HANDLE, 1, &graphics.info, nullptr, &created);
   }
   for (const VkShaderModule module : modules)
      state.functions.DestroyShaderModule(state.device, module, nullptr);
   if (result != VK_SUCCESS)
      return std::unexpected(std::format("the driver refused it ({})", int32_t(result)));
   return Created{.handle = created};
}

// The game's pipeline with another output, linked from the same libraries but the one that has it
std::expected<Created, std::string> CreateLinked(const DeviceState& state, const Link& link, const Output& output)
{
   VkGraphicsPipelineLibraryCreateInfoEXT subsets; // Of the call being made
   const auto add_subsets = [&subsets](VkGraphicsPipelineCreateInfo& info, VkGraphicsPipelineLibraryFlagsEXT flags) {
      if (!flags)
         return;
      subsets = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, .pNext = info.pNext, .flags = flags};
      info.pNext = &subsets;
   };
   Hooks::Scope::Guard scope;
   std::vector<VkPipeline> libraries = link.libraries;
   VkPipeline output_library = VK_NULL_HANDLE;
   if (link.output_index < libraries.size())
   {
      const LoadedStages loaded(*link.output);
      if (!loaded.error.empty())
         return std::unexpected(loaded.error);
      GraphicsInfo library(*link.output, loaded.stages, output);
      add_subsets(library.info, link.output->subsets);
      if (const VkResult result = state.functions.CreateGraphicsPipelines(state.device, VK_NULL_HANDLE, 1, &library.info, nullptr, &output_library); result != VK_SUCCESS)
         return std::unexpected(std::format("the driver refused its library ({})", int32_t(result)));
      libraries[link.output_index] = output_library;
   }
   const LoadedStages loaded_own(*link.own);
   if (!loaded_own.error.empty())
   {
      state.functions.DestroyPipeline(state.device, output_library, nullptr);
      return std::unexpected(loaded_own.error);
   }
   GraphicsInfo own(*link.own, loaded_own.stages, output_library != VK_NULL_HANDLE ? Output() : output);
   add_subsets(own.info, link.own->subsets);
   const VkPipelineLibraryCreateInfoKHR linked = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .pNext = own.info.pNext, .libraryCount = uint32_t(libraries.size()), .pLibraries = libraries.data()};
   own.info.pNext = &linked;
   VkPipeline created = VK_NULL_HANDLE;
   const VkResult result = state.functions.CreateGraphicsPipelines(state.device, VK_NULL_HANDLE, 1, &own.info, nullptr, &created);
   if (result != VK_SUCCESS)
   {
      state.functions.DestroyPipeline(state.device, output_library, nullptr);
      return std::unexpected(std::format("the driver refused to link it ({})", int32_t(result)));
   }
   return Created{.handle = created, .library = output_library};
}

// The shortest way to the pipeline with the variants of `key` and another output
std::expected<Created, std::string> CreateOutput(DeviceState& state, const GamePipeline& pipeline, const Key& key, std::span<const Texture> textures,
   const Output& output)
{
   const PipelineCopy* source = pipeline.copy.get();
   std::expected<Created, std::string> created = std::unexpected(std::string());
   // Every subset but the vertex input names the render pass: with one there's nothing to link again
   if (IsEmpty(key) && pipeline.link && !(output.formats && output.formats->game_pass))
   {
      created = CreateLinked(state, *pipeline.link, output);
      source = pipeline.link->output.get();
   }
   if (!created)
   {
      created = Create(state, pipeline, key, textures, output);
      source = pipeline.copy.get();
   }
   if (created && output.formats && !source->left_out.empty() && !state.left_out_logged.exchange(true))
      Log::Warning("Upgrades: pipelines for upgraded images are made without what Luma doesn't know, and may draw a bit differently: {}. {}", DescribeStages(pipeline, key), source->left_out);
   return created;
}

// `base` (null for the game's) for other formats, null if it wasn't made yet
const std::shared_ptr<const Built>* FindFormatted(const GamePipeline& pipeline, const Built* base, const TargetFormats& formats)
{
   for (const Formatted* entry = pipeline.formatted.load(std::memory_order_acquire); entry; entry = entry->last)
   {
      if (entry->base == base && entry->built->formats == &formats)
         return &entry->built;
   }
   return nullptr;
}

// The same, made if it wasn't yet. Null when the driver refuses even one that draws nothing. With the pipeline's mutex held.
std::shared_ptr<const Built> MakeFormatted(DeviceState& state, GamePipeline& pipeline, const std::shared_ptr<const Built>& base, const TargetFormats& formats)
{
   if (const std::shared_ptr<const Built>* const made = FindFormatted(pipeline, base.get(), formats))
      return *made;
   if (pipeline.destroyed)
      return base;
   Built next = base ? *base : Built();
   next.formats = &formats;
   std::expected<Created, std::string> created = CreateOutput(state, pipeline, next.compiled, next.textures, {&formats});
   if (!created && base)
   {
      if (!pipeline.lost_logged)
         Log::Error("Upgrades: a pipeline with replaced shaders couldn't be made for upgraded images, the game's run: {}. {}", DescribeStages(pipeline, next.compiled), created.error());
      next = Built{.formats = &formats};
      created = CreateOutput(state, pipeline, {}, {}, {&formats});
   }
   if (!created)
   {
      if (!pipeline.lost_logged && (pipeline.shaders.stages.Any() || !state.unknown_logged.exchange(true)))
         Log::Error("Upgrades: a pipeline couldn't be made for upgraded images, what it draws is lost: {}. {}", DescribeStages(pipeline, next.compiled), created.error());
      created = CreateEmpty(state, pipeline, formats);
      next = Built{.formats = &formats};
      if (!created)
      {
         if (!std::exchange(pipeline.lost_logged, true))
            Log::Error("Upgrades: nor could one that draws nothing: the game is told there's no memory left. {}", created.error());
         return nullptr;
      }
   }
   next.handle = created->handle;
   next.library = created->library;
   const std::shared_ptr<const Built>& built = pipeline.made.emplace_back(std::make_shared<const Built>(std::move(next)));
   pipeline.formatted = &pipeline.made_formatted.emplace_back(base.get(), built, pipeline.formatted);
   return built;
}

// Ahead of the draws: for the passes seen so far. With the pipeline's mutex held.
void MakeKnownFormats(DeviceState& state, GamePipeline& pipeline, const std::shared_ptr<const Built>& base)
{
   // One that couldn't be copied fits anything: only a pass it's bound in tells
   if (!state.upgrades || (!pipeline.copy && !pipeline.link) || (pipeline.copy && pipeline.copy->compute) || pipeline.destroyed)
      return;
   for (const TargetFormats* formats : Resources::Upgrade::Vulkan::GetKnownFormats(*state.upgrades))
   {
      if (Fits(pipeline, *formats))
         MakeFormatted(state, pipeline, base, *formats);
   }
}

// Makes the pipeline follow the variants. False if the new one couldn't be made: the game's runs.
bool Apply(DeviceState& state, GamePipeline& pipeline)
{
   std::scoped_lock lock(pipeline.mutex);
   if (pipeline.destroyed)
      return true;
   Built next;
   next.compiled = Choose(state, pipeline, next.sources);
   if (Same(next.compiled, pipeline.current))
      return true;
   pipeline.current = next.compiled;
   const std::shared_ptr<const Built>* built = nullptr; // Null for the game's
   bool worked = true;
   const auto fits = [&](const std::shared_ptr<const Built>& made) { return !made->formats && !made->unblended && Same(made->compiled, next.compiled); };
   if (const auto made = std::ranges::find_if(pipeline.made, fits); made != pipeline.made.end())
      built = &*made;
   else if (!IsEmpty(next.compiled))
   {
      std::expected<std::vector<Texture>, std::string> textures = GetTextures(next.compiled);
      const std::expected<Created, std::string> created =
         textures ? Create(state, pipeline, next.compiled, *textures, {}) : std::unexpected(textures.error());
      if (created)
      {
         next.handle = created->handle;
#if DEVELOPMENT
         for (size_t i = 0; i < STAGE_COUNT; i++)
            next.purple |= next.compiled[i] && IsPurple(pipeline.shaders.hashes[i]);
#endif
         next.reads_luma = ReadsLuma(next.compiled);
         next.reads_samplers = ReadsSamplers(next.compiled);
         next.model = pipeline.model;
         if (next.reads_luma && pipeline.luma.layout)
         {
            next.luma_layout = pipeline.luma.layout->handle;
            next.game_sets = pipeline.luma.layout->game_sets;
         }
         if (next.reads_luma && next.model == Model::Heaps)
            state.uses_push_data = true;
         next.textures = std::move(*textures);
         built = &pipeline.made.emplace_back(std::make_shared<const Built>(std::move(next)));
      }
      else
      {
         Log::Error("Shaders: a pipeline with replaced shaders couldn't be made, the game's runs: {}. {}", DescribeStages(pipeline, next.compiled), created.error());
#if DEVELOPMENT
         for (size_t i = 0; i < STAGE_COUNT; i++)
         {
            if (const uint32_t hash = pipeline.shaders.hashes[i]; next.compiled[i] && IsPurple(hash))
               SetPurpleError(hash, std::format("one of its pipelines couldn't be made again: {}", created.error()));
         }
#endif
         worked = false;
      }
   }
   MakeKnownFormats(state, pipeline, built ? *built : nullptr);
   pipeline.built = built;
   pipeline.failed = !worked;
   // Never back to false: other threads set it too
   if (built)
      state.has_built = true;
   return worked;
}

void DestroyVariants(DeviceState& state, GamePipeline& pipeline)
{
   {
      std::scoped_lock lock(pipeline.mutex);
      pipeline.destroyed = true;
      pipeline.built = nullptr;
      pipeline.formatted = nullptr;
#if DEVELOPMENT
      pipeline.unblended.clear();
#endif
      Hooks::Scope::Guard scope;
      for (const std::shared_ptr<const Built>& built : pipeline.made)
      {
         state.functions.DestroyPipeline(state.device, built->handle, nullptr);
         state.functions.DestroyPipeline(state.device, built->library, nullptr);
      }
      pipeline.made.clear();
      pipeline.luma.layout.reset();
   }
   ReleaseObjects(state, pipeline.kept);
}

// Where the push data Luma takes begins, UINT32_MAX when it takes none
uint32_t GetLumaPushData(const DeviceState& state)
{
   return state.luma_sets ? state.luma_sets->GetPushDataOffset() : UINT32_MAX;
}

// The sync patches run here, before a pipeline is made with the shader
ModuleCode ReadCode(const DeviceState& state, Spirv::Code& code)
{
   const bool patches = state.store && Patching::PatchesSpirv();
   const bool has_push_data = GetLumaPushData(state) != UINT32_MAX;
   const Spirv::Module* const module = (patches || has_push_data) && code.GetModule() ? &*code.GetModule() : nullptr;
   if (patches && module && module->stage)
      Patching::TrackShader(*state.store, Database::Track(nullptr, *module->stage, code));
   return {.hash = code.GetHash(), .push_data_end = has_push_data && module ? module->push_constants_end : 0};
}

ModuleCode ReadCode(const DeviceState& state, const VkShaderModuleCreateInfo& info)
{
   Spirv::Code code = Tracking::Vulkan::GetCode(info);
   return ReadCode(state, code);
}

GameShaders FindShaders(DeviceState& state, std::span<const VkPipelineShaderStageCreateInfo> stages)
{
   GameShaders found;
   for (const VkPipelineShaderStageCreateInfo& stage : stages)
   {
      const std::optional<ShaderStage> index = GetStage(stage.stage);
      if (!index)
         continue;
      std::optional<ModuleCode> code;
      if (stage.module != VK_NULL_HANDLE)
      {
         std::scoped_lock lock(state.objects_mutex);
         if (const auto it = state.modules.find(ToId(stage.module)); it != state.modules.end())
            code = it->second.code;
      }
      if (const auto* info = Utils::Vulkan::FindInChain<VkShaderModuleCreateInfo>(code ? nullptr : stage.pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO))
         code = ReadCode(state, *info);
      if (const std::string_view identifier = Tracking::Vulkan::GetIdentifier(stage); !identifier.empty())
      {
         std::scoped_lock lock(state.objects_mutex);
         if (const auto it = state.identified.find(std::string(identifier)); it != state.identified.end())
            code = it->second.code;
      }
      if (!code)
      {
         found.push_data_end = UINT32_MAX;
         continue;
      }
      found.push_data_end = std::max(found.push_data_end, GetPushDataEnd(stage, code->push_data_end));
      found.hashes[size_t(*index)] = code->hash;
      found.stages.Set(*index);
   }
   return found;
}

// If the pipeline reads the push data Luma takes
void AddPushDataUser(DeviceState& state, VkPipeline handle, uint32_t push_data_end)
{
   if (push_data_end <= GetLumaPushData(state))
      return;
   std::scoped_lock lock(state.pipelines_mutex);
   state.push_data_users[ToId(handle)]++;
}

// If a variant or other formats may be needed: only then a pipeline is followed
bool IsReplaceable(const DeviceState& state, const GameShaders& shaders, bool graphics)
{
#if DEVELOPMENT || TEST
   // Files can be added while the game runs
   bool replaceable = shaders.stages.Any();
#else
   bool replaceable = Patching::PatchesSpirv();
   for (size_t i = 0; i < STAGE_COUNT; i++)
      replaceable |= shaders.stages.Has(ShaderStage(i)) && HasReplacementFile(shaders.hashes[i]);
#endif
   // Its pass may have upgraded images or get motion vectors
   return replaceable || (graphics && (state.upgrades || state.motion_vectors));
}

// `pipeline` has what its create info says, but not what's made for it
void Track(DeviceState& state, VkPipeline handle, std::shared_ptr<GamePipeline> pipeline, VkPipelineLayout layout)
{
   if (state.motion_vectors)
   {
      std::shared_ptr<const MotionVectors::Layout> found;
      {
         std::scoped_lock lock(state.objects_mutex);
         if (const auto it = state.layouts.find(ToId(layout)); it != state.layouts.end())
            found = it->second.motion_vectors;
      }
      MotionVectors::OnCreatePipeline(state.motion_vectors.get(), handle, pipeline->copy, pipeline->copy_error, std::move(found), pipeline->shaders.hashes);
   }
   if (pipeline->copy)
   {
      KeepObjects(state, pipeline->kept, *pipeline->copy);
      pipeline->model = pipeline->copy->uses_descriptor_heaps ? Model::Heaps : pipeline->copy->uses_descriptor_buffers ? Model::Buffers
                                                                                                                       : Model::Sets;
   }
   if (pipeline->model == Model::Heaps)
      pipeline->luma.error = !state.luma_sets ? state.luma_error : state.luma_sets->GetMappings().empty() ? "the device has no push data for them"
         : pipeline->shaders.push_data_end > GetLumaPushData(state)                                       ? "the pipeline uses all the push data"
                                                                                                          : "";
   else
   {
      std::scoped_lock lock(state.objects_mutex);
      if (const auto it = state.layouts.find(ToId(layout)); it != state.layouts.end())
         pipeline->luma = it->second.luma[size_t(pipeline->model)];
      else
         pipeline->luma.error = "the pipeline has no layout Luma knows";
   }
   state.pipelines.AddAlike(handle, pipeline);
   std::shared_ptr<GamePipeline> tracked = state.pipelines.Find(handle);
   // One created alike has the handle: its variants may be in use
   if (tracked != pipeline)
   {
      ReleaseObjects(state, pipeline->kept);
      pipeline = std::move(tracked);
   }
   if (state.upgrades && pipeline->shaders.stages.Has(ShaderStage::Pixel))
      Resources::Upgrade::Vulkan::AddSeedPipeline(*state.upgrades, handle, pipeline->shaders.hashes[size_t(ShaderStage::Pixel)], pipeline->subpass, pipeline->game_pass);
   // Once it's listed: a publication meanwhile isn't missed
   Apply(state, *pipeline);
   if (state.upgrades)
   {
      std::scoped_lock lock(pipeline->mutex);
      const std::shared_ptr<const Built>* const built = pipeline->built;
      MakeKnownFormats(state, *pipeline, built ? *built : nullptr);
   }
}

std::atomic<uint64_t> binding_changes = 0; // Of which command buffers the devices' `bindings` have

// With `bindings_mutex` held, after a command buffer was added or removed
void OnBindingsChange(DeviceState& state)
{
   state.binding_count = state.bindings.size();
   binding_changes.fetch_add(1, std::memory_order_release);
}

// Null for one without. Only the thread that records a command buffer touches its bindings: most calls need no lock.
CommandBindings* FindBindings(DeviceState& state, VkCommandBuffer command_buffer)
{
   struct Cached
   {
      const DeviceState* state = nullptr;
      VkCommandBuffer command_buffer = VK_NULL_HANDLE;
      uint64_t changes = 0;
      CommandBindings* bindings = nullptr;
   };

   thread_local Cached cached;
   const uint64_t changes = binding_changes.load(std::memory_order_acquire);
   if (cached.state != &state || cached.command_buffer != command_buffer || cached.changes != changes)
   {
      std::shared_lock lock(state.bindings_mutex);
      const auto it = state.bindings.find(command_buffer);
      cached = {&state, command_buffer, changes, it != state.bindings.end() ? &it->second : nullptr};
   }
   return cached.bindings;
}

// Whether the push data `built` needs for Luma's cbuffers can be set, if it needs it
bool CanPushLuma(DeviceState& state, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, const Built& built)
{
   if (!built.reads_luma || built.model != Model::Heaps)
      return true;
   const CommandBindings* const bindings = FindBindings(state, command_buffer);
   // One begun before the pipeline was made: the next one has it
   if (!bindings || !bindings->followed)
      return false;
   if (!bindings->uses_push_data[bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS])
      return true;
   if (static std::atomic<bool> logged = false; !logged.exchange(true))
      Log::Warning("Shaders: graphics and compute pipelines bound at once use the push data both for the game and for Luma's cbuffers: the game's shaders run");
   return false;
}

// Empty when the game never showed it
StoredCode FindIdentified(DeviceState& state, std::string_view identifier)
{
   std::scoped_lock lock(state.objects_mutex);
   const auto it = state.identified.find(std::string(identifier));
   return it != state.identified.end() ? it->second.words : StoredCode();
}

// The code it has in place of modules, or of their identifiers, is patched as the game's pipeline's was. The modules already are.
void SetCopy(DeviceState& state, auto& target, std::expected<std::unique_ptr<PipelineCopy>, std::string> copy)
{
   if (copy)
   {
      if (state.takes_inline_code)
         AddCode(**copy, [&state](std::string_view identifier) { return FindIdentified(state, identifier); });
      MotionVectors::PatchCopy(state.motion_vectors.get(), **copy);
      if (state.upgrades)
         Resources::Upgrade::Vulkan::PatchInlineCode(*state.upgrades, (*copy)->stages, (*copy)->code_arena);
      if (state.replaces_address_extension)
         Hooks::Vulkan::RenameInlineCode((*copy)->stages, (*copy)->code_arena);
      StoreCode(**copy);
      target.copy = std::move(*copy);
   }
   else
      target.copy_error = std::move(copy.error());
}

UsedState FindUsedState(DeviceState& state, const VkGraphicsPipelineCreateInfo& info)
{
   UsedState used;
   if (info.renderPass != VK_NULL_HANDLE)
   {
      std::scoped_lock lock(state.objects_mutex);
      if (const auto it = state.render_passes.find(ToId(info.renderPass)); it != state.render_passes.end() && info.subpass < it->second.object->size())
         used = (*it->second.object)[info.subpass];
   }
   used.advanced_blending = state.advanced_blending;
   return used;
}

const std::string* FindGamePass(const DeviceState& state, const PipelineCopy& copy)
{
   return state.upgrades ? Resources::Upgrade::Vulkan::FindGamePass(*state.upgrades, copy.graphics.renderPass) : nullptr;
}

// What a library, or a pipeline linked from some, is made of
struct Parts
{
   std::vector<std::shared_ptr<const PipelineCopy>> copies;
   GameShaders shaders;
   const std::string* game_pass = nullptr;
   uint32_t subpass = 0;
   std::string error; // Why one isn't there
};

void AddParts(Parts& parts, const Library& library)
{
   if (library.copy)
   {
      parts.copies.push_back(library.copy);
      if (library.copy->graphics.renderPass != VK_NULL_HANDLE)
         parts.subpass = library.copy->graphics.subpass;
   }
   else
      parts.error = library.copy_error;
   parts.game_pass = parts.game_pass ? parts.game_pass : library.game_pass;
   for (size_t i = 0; i < STAGE_COUNT; i++)
   {
      if (library.shaders.stages.Has(ShaderStage(i)))
         parts.shaders.hashes[i] = library.shaders.hashes[i];
   }
   parts.shaders.stages |= library.shaders.stages;
   parts.shaders.push_data_end = library.copy ? std::max(parts.shaders.push_data_end, library.shaders.push_data_end) : UINT32_MAX;
   for (const std::shared_ptr<const Library>& nested : library.libraries)
      AddParts(parts, *nested);
}

std::shared_ptr<Library> MakeLibrary(DeviceState& state, const VkGraphicsPipelineCreateInfo& info)
{
   auto library = std::make_shared<Library>();
   std::expected<std::unique_ptr<PipelineCopy>, std::string> copy = CopyPipeline(info, FindUsedState(state, info));
   if (copy)
   {
      // The game's, before the copy's are patched
      library->shaders = FindShaders(state, (*copy)->stages);
      library->game_pass = FindGamePass(state, **copy);
   }
   SetCopy(state, *library, std::move(copy));
   std::shared_lock lock(state.pipelines_mutex);
   for (const VkPipeline handle : GetLibraries(info))
   {
      const auto it = state.libraries.find(ToId(handle));
      library->libraries.push_back(it != state.libraries.end() ? it->second.object : std::make_shared<Library>(Library{.copy_error = "it's linked from a library Luma didn't see"}));
   }
   return library;
}

void TrackLibrary(DeviceState& state, VkPipeline handle, const VkGraphicsPipelineCreateInfo& info)
{
   const std::shared_ptr<Library> library = MakeLibrary(state, info);
   // The game can destroy them now, and link from the library later
   if (library->copy)
      KeepObjects(state, library->kept, *library->copy);
   bool added = false;
   {
      std::scoped_lock lock(state.pipelines_mutex);
      added = AddShared(state.libraries, ToId(handle), library) == library;
   }
   if (!added)
      ReleaseObjects(state, library->kept);
}

void TrackLinked(DeviceState& state, VkPipeline handle, const VkGraphicsPipelineCreateInfo& info)
{
   const std::shared_ptr<Library> own = MakeLibrary(state, info);
   Parts parts;
   AddParts(parts, *own);
   AddPushDataUser(state, handle, parts.shaders.push_data_end);
   if (!IsReplaceable(state, parts.shaders, true))
      return;
   auto pipeline = std::make_shared<GamePipeline>();
   pipeline->shaders = parts.shaders;
   pipeline->game_pass = parts.game_pass;
   pipeline->subpass = parts.subpass;
   if (parts.error.empty())
      pipeline->copy = MergePipeline(std::move(parts.copies));
   else
      pipeline->copy_error = std::move(parts.error);
   if (state.upgrades && own->copy)
   {
      const auto has_output = [](const std::shared_ptr<const PipelineCopy>& copy) { return copy && (copy->subsets & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT); };
      const std::span<const VkPipeline> libraries = GetLibraries(info);
      Link link = {.own = own->copy, .libraries = {libraries.begin(), libraries.end()}};
      if (has_output(own->copy))
         link.output = own->copy;
      for (size_t i = 0; i < own->libraries.size() && !link.output; i++)
      {
         // One with libraries of its own would have to be linked again too
         if (!has_output(own->libraries[i]->copy) || !own->libraries[i]->libraries.empty())
            continue;
         link.output = own->libraries[i]->copy;
         link.output_index = i;
      }
      if (link.output)
      {
         for (const VkPipeline library : link.libraries)
            KeepObject(state, pipeline->kept, ObjectKind::Pipeline, ToId(library));
         for (const std::shared_ptr<const PipelineCopy>& copy : {link.own, link.output})
            KeepObjects(state, pipeline->kept, *copy);
         pipeline->link = std::move(link);
      }
   }
   Track(state, handle, pipeline, pipeline->copy ? pipeline->copy->graphics.layout : info.layout);
}
} // namespace

void OnCreateDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   std::shared_ptr<Store> store = IsNeeded() ? GetStore(device) : nullptr;
   if (!dispatch || (!store && !Resources::Upgrade::Vulkan::HasUpgrades(*dispatch) && !dispatch->motion_vectors))
      return;
   auto state = std::make_shared<DeviceState>();
   state->device = device;
   state->functions = dispatch->functions;
   state->replaces_address_extension = dispatch->creation.replaces_address_extension;
   const auto has_extension = [&](const char* name) { return std::ranges::contains(dispatch->creation.extensions, name); };
   state->advanced_blending = has_extension(VK_EXT_BLEND_OPERATION_ADVANCED_EXTENSION_NAME);
   state->takes_inline_code = has_extension(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) || has_extension(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
   if (Resources::Upgrade::Vulkan::HasUpgrades(*dispatch))
      state->upgrades = dispatch->upgrades;
   state->motion_vectors = dispatch->motion_vectors;
   if (!store)
   {
      dispatch->variants = std::move(state);
      return;
   }
   state->applied_generation = GetGeneration(*store);
   store->patching.support = dispatch->creation.shaders;
   state->store = std::move(store);
   state->has_textures = dispatch->textures != nullptr;
   state->follows_objects = dispatch->objects != nullptr;
   if (std::expected<std::unique_ptr<DeviceSets>, std::string> sets = DeviceSets::Create(*dispatch))
      state->luma_sets = std::move(*sets);
   else
   {
      state->luma_error = std::format("the device can't have them, {}", sets.error());
      Log::Warning("Shaders: Luma's cbuffers can't be bound on this Vulkan device, {}", sets.error());
   }
   dispatch->variants = std::move(state);
}

void OnDestroyDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->variants)
      return;
   DeviceState& state = *dispatch->variants;
   std::scoped_lock lock(state.lifetime_mutex);
   state.destroyed = true;
   const std::vector<std::shared_ptr<GamePipeline>> pipelines = state.pipelines.GetAll(); // They die after the table's locks
   for (const std::shared_ptr<GamePipeline>& pipeline : pipelines)
      DestroyVariants(state, *pipeline);
   state.pipelines.RemoveIf([](const GamePipeline&) { return true; });
   // The threads' cached dispatch can outlive the device, and would keep the store alive
   state.store.reset();
   state.upgrades.reset();
   state.motion_vectors.reset();
   SharedTable<Library> libraries;
   {
      std::scoped_lock pipelines_lock(state.pipelines_mutex);
      libraries = std::move(state.libraries);
      state.libraries.clear();
   }
   for (const auto& [handle, library] : libraries)
      ReleaseObjects(state, library.object->kept);
   {
      std::scoped_lock objects_lock(state.objects_mutex);
      state.layouts.clear();
   }
   {
      // The threads' cached ones go with them: another device can have this one's address
      std::scoped_lock bindings_lock(state.bindings_mutex);
      state.bindings.clear();
      state.unbound_count = 0;
      OnBindingsChange(state);
   }
   state.luma_sets.reset();
}

void OnCreateModule(const DeviceDispatch& dispatch, VkShaderModule module, Spirv::Code& code)
{
   if (!dispatch.variants)
      return;
   const ModuleCode read = ReadCode(*dispatch.variants, code);
   std::scoped_lock lock(dispatch.variants->objects_mutex);
   GameModule& added = dispatch.variants->modules[ToId(module)];
   added.code = read;
   added.count++;
}

void OnIdentifyModule(const DeviceDispatch& dispatch, std::string_view identifier, Spirv::Code& code)
{
   if (!dispatch.variants)
      return;
   IdentifiedCode added = {.code = ReadCode(*dispatch.variants, code)};
   if (dispatch.variants->takes_inline_code)
      added.words = KeepCode(added.code.hash, code.GetBytecode());
   std::scoped_lock lock(dispatch.variants->objects_mutex);
   dispatch.variants->identified.try_emplace(std::string(identifier), std::move(added));
}

void OnCreateSetLayout(const DeviceDispatch& dispatch, VkDescriptorSetLayout layout, const VkDescriptorSetLayoutCreateInfo& info)
{
   if (!dispatch.variants || info.flags == 0)
      return;
   std::scoped_lock lock(dispatch.variants->objects_mutex);
   AddShared(dispatch.variants->set_layouts, ToId(layout), std::make_shared<const VkDescriptorSetLayoutCreateFlags>(info.flags));
}

void OnDestroySetLayout(const DeviceDispatch& dispatch, VkDescriptorSetLayout layout)
{
   if (!dispatch.variants)
      return;
   std::scoped_lock lock(dispatch.variants->objects_mutex);
   RemoveShared(dispatch.variants->set_layouts, ToId(layout));
}

namespace {
// Of any of the layout's sets: no layout mixes descriptor buffers with sets
VkDescriptorSetLayoutCreateFlags GetSetFlags(DeviceState& state, const VkPipelineLayoutCreateInfo& info)
{
   VkDescriptorSetLayoutCreateFlags flags = 0;
   std::scoped_lock lock(state.objects_mutex);
   for (const VkDescriptorSetLayout set : std::span(info.pSetLayouts, info.setLayoutCount))
   {
      if (const auto it = state.set_layouts.find(ToId(set)); it != state.set_layouts.end())
         flags |= *it->second.object;
   }
   return flags;
}

} // namespace

LumaLayoutResult CreateLumaLayout(const DeviceDispatch& dispatch, const VkPipelineLayoutCreateInfo& info, Model model)
{
   DeviceState& state = *dispatch.variants;
   if (!state.luma_sets)
      return {.error = state.luma_error};
   const std::span sets(info.pSetLayouts, info.setLayoutCount);
   const bool has_sets = std::ranges::any_of(sets, [](VkDescriptorSetLayout set) { return set != VK_NULL_HANDLE; });
   const VkDescriptorSetLayoutCreateFlags flags = GetSetFlags(state, info);
   if (has_sets && (model == Model::Buffers) != ((flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT) != 0))
      return {.error = "the pipeline's layout is of another kind"};
   if (model == Model::Buffers && (flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR))
      return {.error = "the game pushes descriptors next to its descriptor buffers, and only one set can be pushed"};
   const std::expected<VkPipelineLayout, std::string> created = state.luma_sets->CreateLayout(info, model);
   if (!created)
      return {.error = created.error()};
   std::shared_ptr<GameSets> game_sets;
   if (dispatch.objects)
   {
      game_sets = std::make_shared<GameSets>();
      for (const VkDescriptorSetLayout set : sets)
         game_sets->push_back(dispatch.objects->set_layouts.Find(set));
   }
   return {.layout = std::make_shared<const LumaLayout>(state.device, state.functions.DestroyPipelineLayout, *created, std::move(game_sets))};
}

void KeepSetLayouts(const DeviceDispatch& dispatch, std::span<const VkDescriptorSetLayout> layouts)
{
   std::vector<ObjectId> kept;
   for (const VkDescriptorSetLayout layout : layouts)
      KeepObject(*dispatch.variants, kept, ObjectKind::SetLayout, ToId(layout));
}

void ReleaseSetLayouts(const DeviceDispatch& dispatch, std::span<const VkDescriptorSetLayout> layouts)
{
   std::vector<ObjectId> kept;
   for (const VkDescriptorSetLayout layout : layouts)
   {
      if (layout != VK_NULL_HANDLE)
         kept.push_back({ObjectKind::SetLayout, ToId(layout)});
   }
   ReleaseObjects(*dispatch.variants, kept);
}

bool KeepSetLayout(const DeviceDispatch& dispatch, VkDescriptorSetLayout layout, const VkAllocationCallbacks* allocator)
{
   return DestroyLater(dispatch, {ObjectKind::SetLayout, ToId(layout)}, allocator);
}

uint32_t TrackCode(const DeviceDispatch& dispatch, const VkShaderModuleCreateInfo& info)
{
   return ReadCode(*dispatch.variants, info).hash;
}

void OnCreatePipelineLayout(const DeviceDispatch& dispatch, VkPipelineLayout layout, const VkPipelineLayoutCreateInfo& info)
{
   if (!dispatch.variants)
      return;
   DeviceState& state = *dispatch.variants;
   // Now: the game can destroy its set layouts right after this
   GameLayout added = {.luma = {CreateLumaLayout(dispatch, info, Model::Sets), CreateLumaLayout(dispatch, info, Model::Buffers)}};
   if (state.motion_vectors)
      added.motion_vectors = MotionVectors::CreateLayout(state.motion_vectors.get(), info, GetSetFlags(state, info));
   GameLayout replaced; // Released after the lock
   std::scoped_lock lock(state.objects_mutex);
   GameLayout& kept = state.layouts[ToId(layout)];
   added.count = kept.count + 1;
   replaced = std::exchange(kept, std::move(added));
}

template <typename Info>
void OnCreateRenderPass(const DeviceDispatch& dispatch, VkRenderPass render_pass, const Info& info)
{
   if (!dispatch.variants)
      return;
   std::vector<UsedState> subpasses;
   for (const auto& subpass : std::span(info.pSubpasses, info.subpassCount))
      subpasses.push_back({.outputs = {
                              .depth_stencil = subpass.pDepthStencilAttachment && subpass.pDepthStencilAttachment->attachment != VK_ATTACHMENT_UNUSED,
                              .colors = std::ranges::any_of(std::span(subpass.pColorAttachments, subpass.colorAttachmentCount), [](const auto& color) { return color.attachment != VK_ATTACHMENT_UNUSED; }),
                           }});
   std::scoped_lock lock(dispatch.variants->objects_mutex);
   AddShared(dispatch.variants->render_passes, ToId(render_pass), std::make_shared<const std::vector<UsedState>>(std::move(subpasses)));
}

template void OnCreateRenderPass(const DeviceDispatch& dispatch, VkRenderPass render_pass, const VkRenderPassCreateInfo& info);
template void OnCreateRenderPass(const DeviceDispatch& dispatch, VkRenderPass render_pass, const VkRenderPassCreateInfo2& info);

void OnCreatePipeline(const DeviceDispatch& dispatch, VkPipeline pipeline, const VkGraphicsPipelineCreateInfo& info)
{
   if (!dispatch.variants)
      return;
   DeviceState& state = *dispatch.variants;
   if (IsLibrary(info))
      return TrackLibrary(state, pipeline, info);
   // Its own pointers may be garbage
   if (!GetLibraries(info).empty())
      return TrackLinked(state, pipeline, info);
   auto added = std::make_shared<GamePipeline>();
   added->shaders = FindShaders(state, {info.pStages, info.stageCount});
   AddPushDataUser(state, pipeline, added->shaders.push_data_end);
   if (!IsReplaceable(state, added->shaders, true))
      return;
   added->subpass = info.subpass;
   SetCopy(state, *added, CopyPipeline(info, FindUsedState(state, info)));
   if (added->copy)
      added->game_pass = FindGamePass(state, *added->copy);
   Track(state, pipeline, added, info.layout);
}

void OnCreatePipeline(const DeviceDispatch& dispatch, VkPipeline pipeline, const VkComputePipelineCreateInfo& info)
{
   if (!dispatch.variants)
      return;
   DeviceState& state = *dispatch.variants;
   auto added = std::make_shared<GamePipeline>();
   added->shaders = FindShaders(state, {&info.stage, 1});
   AddPushDataUser(state, pipeline, added->shaders.push_data_end);
   if (!IsReplaceable(state, added->shaders, false))
      return;
   SetCopy(state, *added, CopyPipeline(info));
   Track(state, pipeline, added, info.layout);
}

void OnDestroyPipeline(const DeviceDispatch& dispatch, VkPipeline pipeline)
{
   if (!dispatch.variants)
      return;
   DeviceState& state = *dispatch.variants;
   std::shared_ptr<Library> library;
   {
      std::scoped_lock lock(state.pipelines_mutex);
      if (const auto it = state.push_data_users.find(ToId(pipeline)); it != state.push_data_users.end() && --it->second == 0)
         state.push_data_users.erase(it);
      library = RemoveShared(state.libraries, ToId(pipeline));
   }
   if (library)
      ReleaseObjects(state, library->kept);
   // Once for each that had the handle, as they were added
   if (state.upgrades)
      Resources::Upgrade::Vulkan::RemoveSeedPipeline(*state.upgrades, pipeline);
   if (const std::shared_ptr<GamePipeline> removed = state.pipelines.Remove(pipeline))
      DestroyVariants(state, *removed);
}

bool KeepPipeline(const DeviceDispatch& dispatch, VkPipeline pipeline, const VkAllocationCallbacks* allocator)
{
   return DestroyLater(dispatch, {ObjectKind::Pipeline, ToId(pipeline)}, allocator);
}

bool KeepModule(const DeviceDispatch& dispatch, VkShaderModule module, const VkAllocationCallbacks* allocator)
{
   return DestroyLater(dispatch, {ObjectKind::Module, ToId(module)}, allocator);
}

bool KeepPipelineLayout(const DeviceDispatch& dispatch, VkPipelineLayout layout, const VkAllocationCallbacks* allocator)
{
   if (dispatch.variants)
   {
      GameLayout released; // After the lock. The pipelines that use it have their own.
      std::scoped_lock lock(dispatch.variants->objects_mutex);
      if (const auto it = dispatch.variants->layouts.find(ToId(layout)); it != dispatch.variants->layouts.end() && --it->second.count == 0)
      {
         released = std::move(it->second);
         dispatch.variants->layouts.erase(it);
      }
   }
   return DestroyLater(dispatch, {ObjectKind::PipelineLayout, ToId(layout)}, allocator);
}

bool KeepRenderPass(const DeviceDispatch& dispatch, VkRenderPass render_pass, const VkAllocationCallbacks* allocator)
{
   if (dispatch.variants)
   {
      std::scoped_lock lock(dispatch.variants->objects_mutex);
      RemoveShared(dispatch.variants->render_passes, ToId(render_pass));
   }
   return DestroyLater(dispatch, {ObjectKind::RenderPass, ToId(render_pass)}, allocator);
}

const DeviceSets* GetLumaSets(const DeviceDispatch& dispatch)
{
   return dispatch.variants ? dispatch.variants->luma_sets.get() : nullptr;
}

namespace {
// What a command buffer keeps: threads that bind the same variant don't write to one count
const std::shared_ptr<const Built>& ShareInThread(const std::shared_ptr<const Built>& built)
{
   thread_local OwnReferences<const Built, 1024> references;
   const std::shared_ptr<const Built>* const held = references.Find(built.get());
   return held ? *held : references.Keep(built);
}
} // namespace

std::shared_ptr<const Built> FindVariant(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline,
   const TargetFormats* formats, bool original)
{
   if (!dispatch.variants)
      return nullptr;
   DeviceState& state = *dispatch.variants;
   const bool runs_all = Settings::IsEnabled() && IsLoaded();
#if DEVELOPMENT
   const bool replaces = !original && state.has_built.load(std::memory_order_acquire); // Purple ones at least
#else
   const bool replaces = !original && runs_all && state.has_built.load(std::memory_order_acquire);
#endif
   if (!replaces && !formats)
      return nullptr;
   // The game may not destroy the pipeline meanwhile: what it has lives as long
   GamePipeline* const found = state.pipelines.Get(pipeline);
   if (!found)
      return nullptr;
   const std::shared_ptr<const Built>* base = replaces ? found->built.load(std::memory_order_acquire) : nullptr;
   if (base && ((!runs_all && !(*base)->purple) || !CanPushLuma(state, command_buffer, bind_point, **base)))
      base = nullptr;
   // Bound ahead of its own pass
   if (!formats || !Fits(*found, *formats))
      return base ? ShareInThread(*base) : nullptr;
   if (const std::shared_ptr<const Built>* const made = FindFormatted(*found, base ? base->get() : nullptr, *formats))
      return ShareInThread(*made);
   if (!Resources::Upgrade::Vulkan::IsRefused(dispatch, command_buffer))
   {
      std::scoped_lock lock(found->mutex);
      if (std::shared_ptr<const Built> made = MakeFormatted(state, *found, base ? *base : nullptr, *formats))
         return made;
      Resources::Upgrade::Vulkan::Refuse(dispatch, command_buffer);
   }
   return base ? *base : nullptr; // For other images than the pass's, but its draws are left out and its commands never run
}

namespace {
void SetUnbound(DeviceState& state, CommandBindings& bindings, size_t bind_point, bool unbound)
{
   if (std::exchange(bindings.unbound[bind_point], unbound) != unbound)
      state.unbound_count += unbound ? 1 : -1;
}

// With `bindings_mutex` held
void ForgetBindings(DeviceState& state, VkCommandBuffer command_buffer)
{
   const auto it = state.bindings.find(command_buffer);
   if (it == state.bindings.end())
      return;
   for (size_t bind_point = 0; bind_point < it->second.unbound.size(); bind_point++)
      SetUnbound(state, it->second, bind_point, false);
   state.bindings.erase(it);
   OnBindingsChange(state);
}

// The game's in place of Luma's
void PushData(const DeviceState& state, VkCommandBuffer command_buffer, std::span<const std::byte> data)
{
   const VkPushDataInfoEXT info = {.sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT, .offset = state.luma_sets->GetPushDataOffset(), .data = {data.data(), data.size()}};
   state.functions.CmdPushDataEXT(command_buffer, &info);
}
} // namespace

#if DEVELOPMENT
std::expected<std::shared_ptr<const Built>, std::string> GetUnblended(const DeviceDispatch& dispatch, VkPipeline pipeline, const std::shared_ptr<const Built>& bound)
{
   const std::shared_ptr<GamePipeline> found = dispatch.variants ? dispatch.variants->pipelines.Find(pipeline) : nullptr;
   if (!found)
      return std::unexpected("Luma doesn't know what its pipeline was made with");
   DeviceState& state = *dispatch.variants;
   std::scoped_lock lock(found->mutex);
   const auto made = std::ranges::find(found->unblended, bound.get(), [](const auto& entry) { return entry.first; });
   if (made != found->unblended.end())
      return made->second;
   const PipelineCopy* copy = found->GetOutputCopy();
   if (!copy || found->destroyed)
      return std::unexpected(std::format("its pipeline can't be made again: {}", found->copy_error));
   const VkPipelineColorBlendStateCreateInfo* blend = copy->graphics.pColorBlendState;
   const std::span targets(blend ? blend->pAttachments : nullptr, blend && blend->pAttachments ? blend->attachmentCount : 0);
   if (!blend || (!blend->logicOpEnable && std::ranges::none_of(targets, [](const VkPipelineColorBlendAttachmentState& target) { return target.blendEnable != VK_FALSE; })))
      return bound;
   Built next = bound ? *bound : Built();
   std::expected<Created, std::string> created = CreateOutput(state, *found, next.compiled, next.textures, {next.formats, true});
   if (!created)
      return found->unblended.emplace_back(bound.get(), std::unexpected(std::format("its pipeline can't be made without blending: {}", created.error()))).second;
   next.handle = created->handle;
   next.library = created->library;
   next.unblended = true;
   return found->unblended.emplace_back(bound.get(), found->made.emplace_back(std::make_shared<const Built>(std::move(next)))).second;
}
#endif

Rebound OnBindPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline,
   const std::shared_ptr<const Built>& variant)
{
   if (!dispatch.variants || bind_point > VK_PIPELINE_BIND_POINT_COMPUTE)
      return {};
   DeviceState& state = *dispatch.variants;
   if (variant && variant->reads_luma)
   {
      const LumaBinding binding = {
         .bind_point = bind_point, .layout = variant->luma_layout, .model = variant->model, .game = pipeline, .set = state.luma_sets->Get()};
      CommandBindings* bindings = FindBindings(state, command_buffer);
      if (!bindings)
      {
         std::scoped_lock lock(state.bindings_mutex);
         bindings = &state.bindings[command_buffer];
         OnBindingsChange(state);
      }
      bindings->luma[bind_point] = binding;
      bindings->uses_push_data[bind_point] = false;
      bindings->has_luma_push_data |= binding.model == Model::Heaps;
      SetUnbound(state, *bindings, bind_point, binding.model != Model::Heaps);
      if (binding.model == Model::Heaps)
         Bind(dispatch, command_buffer, binding);
      return {.luma = binding};
   }
   CommandBindings* const bindings = state.binding_count.load(std::memory_order_acquire) != 0 ? FindBindings(state, command_buffer) : nullptr;
   if (!bindings)
      return {};
   bool uses_push_data = false;
   if (state.uses_push_data.load(std::memory_order_relaxed))
   {
      std::shared_lock lock(state.pipelines_mutex);
      uses_push_data = state.push_data_users.contains(ToId(pipeline));
   }
   Rebound rebound;
   const std::optional<LumaBinding> last = std::exchange(bindings->luma[bind_point], std::nullopt);
   SetUnbound(state, *bindings, bind_point, bindings->unbound[bind_point] || (last && last->model != Model::Heaps));
   bindings->uses_push_data[bind_point] = uses_push_data;
   // The other bytes are never Luma's, and a pipeline that doesn't read these ones can leave them
   if (uses_push_data && bindings->has_luma_push_data)
   {
      bindings->has_luma_push_data = false;
      if (std::optional<LumaBinding>& other = bindings->luma[bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS]; other && other->model == Model::Heaps)
         rebound.lost = std::exchange(other, std::nullopt);
      if (bindings->push_data)
         PushData(state, command_buffer, *bindings->push_data);
   }
   return rebound;
}

void OnBindSets(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   if (!dispatch.variants || dispatch.variants->binding_count.load(std::memory_order_acquire) == 0)
      return;
   CommandBindings* const bindings = FindBindings(*dispatch.variants, command_buffer);
   if (!bindings)
      return;
   for (size_t bind_point = 0; bind_point < bindings->luma.size(); bind_point++)
   {
      // The game left the heaps for sets: pushing data for them would unbind those
      if (const std::optional<LumaBinding>& luma = bindings->luma[bind_point]; luma && luma->model != Model::Heaps)
         SetUnbound(*dispatch.variants, *bindings, bind_point, true);
   }
}

void BindLuma(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, bool compute)
{
   if (!dispatch.variants || dispatch.variants->unbound_count.load(std::memory_order_relaxed) == 0)
      return;
   CommandBindings* const bindings = FindBindings(*dispatch.variants, command_buffer);
   if (!bindings || !bindings->unbound[compute])
      return;
   SetUnbound(*dispatch.variants, *bindings, compute, false);
   const std::optional<LumaBinding>& luma = bindings->luma[compute];
   if (Tracking::Vulkan::CommandBuffer* const recorded = dispatch.objects ? Tracking::Vulkan::FindCommandBuffer(dispatch, command_buffer) : nullptr)
   {
      const VkPipelineBindPoint bind_point = compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
      Tracking::Vulkan::BindSets(dispatch, *recorded, bind_point, luma ? recorded->state.variants[bind_point].get() : nullptr);
   }
   if (luma)
      Bind(dispatch, command_buffer, *luma);
}

std::optional<LumaBinding> RestorePushData(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   if (!dispatch.variants || !dispatch.variants->uses_push_data.load(std::memory_order_relaxed))
      return {};
   DeviceState& state = *dispatch.variants;
   CommandBindings* const bindings = FindBindings(state, command_buffer);
   if (!bindings || !bindings->has_luma_push_data || !bindings->push_data)
      return {};
   const std::optional<LumaBinding> bound = bindings->GetHeapBinding();
   bindings->has_luma_push_data = bound.has_value();
   PushData(state, command_buffer, *bindings->push_data);
   return bound;
}

void Bind(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const LumaBinding& binding)
{
   dispatch.variants->luma_sets->Bind(command_buffer, binding.bind_point, binding.layout, binding.model, binding.set);
}

void OnPushData(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t offset, std::span<const std::byte> data)
{
   if (!dispatch.variants || !dispatch.variants->uses_push_data.load(std::memory_order_relaxed))
      return;
   DeviceState& state = *dispatch.variants;
   const uint32_t luma_offset = state.luma_sets->GetPushDataOffset();
   const uint32_t first = std::max(offset, luma_offset);
   const uint32_t end = std::min(offset + uint32_t(data.size()), luma_offset + DeviceSets::PUSH_DATA_SIZE);
   if (first >= end)
      return;
   CommandBindings* const bindings = FindBindings(state, command_buffer);
   if (!bindings)
      return;
   if (!bindings->push_data)
      bindings->push_data.emplace();
   std::ranges::copy(data.subspan(first - offset, end - first), bindings->push_data->begin() + (first - luma_offset));
   const std::optional<LumaBinding> bound = bindings->GetHeapBinding();
   // The game's next pipeline may read those it didn't write, which are still Luma's
   bindings->has_luma_push_data = bound || (bindings->has_luma_push_data && end - first < DeviceSets::PUSH_DATA_SIZE);
   // Its pipeline doesn't read what the game wrote there
   if (bound)
      Bind(dispatch, command_buffer, *bound);
}

void OnBeginCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   ShaderObjects::Forget(dispatch, command_buffer);
   if (!dispatch.variants || !dispatch.variants->uses_push_data.load(std::memory_order_relaxed))
      return OnEndCommandBuffer(dispatch, command_buffer);
   std::scoped_lock lock(dispatch.variants->bindings_mutex);
   ForgetBindings(*dispatch.variants, command_buffer);
   dispatch.variants->bindings[command_buffer] = {.followed = true};
   OnBindingsChange(*dispatch.variants);
}

void OnEndCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   ShaderObjects::Forget(dispatch, command_buffer);
   if (!dispatch.variants || dispatch.variants->binding_count.load(std::memory_order_acquire) == 0)
      return;
   std::scoped_lock lock(dispatch.variants->bindings_mutex);
   ForgetBindings(*dispatch.variants, command_buffer);
}

Stats GetStats(const DeviceDispatch& dispatch)
{
   Stats stats;
   if (!dispatch.variants)
      return stats;
   for (const std::shared_ptr<GamePipeline>& pipeline : dispatch.variants->pipelines.GetAll())
   {
      stats.pipelines += pipeline->copy != nullptr;
      stats.ready += pipeline->built.load() != nullptr;
      stats.failed += pipeline->failed;
      for (const Formatted* entry = pipeline->formatted.load(std::memory_order_acquire); entry; entry = entry->last)
         stats.format_variants++;
   }
   stats.pending = dispatch.variants->pending;
   ShaderObjects::AddStats(dispatch, stats);
   return stats;
}

void UpdateVariants(const DeviceDispatch& dispatch)
{
   const std::shared_ptr<DeviceState>& state = dispatch.variants;
   if (!state || !state->store || state->updating.load(std::memory_order_acquire))
      return;
   const uint64_t generation = GetGeneration(*state->store);
   if (generation == state->applied_generation)
      return;
   state->applied_generation = generation;
   state->updating = true;
   auto failed = std::make_shared<uint32_t>(0);
   System::Jobs::Queue(
      "Building pipelines",
      [state, failed, objects = dispatch.shader_objects] {
         const std::vector<std::shared_ptr<GamePipeline>> pipelines = state->pipelines.GetAll();
         state->pending = uint32_t(pipelines.size());
         for (const std::shared_ptr<GamePipeline>& pipeline : pipelines)
         {
            std::shared_lock lock(state->lifetime_mutex);
            if (state->destroyed)
               break;
            *failed += !Apply(*state, *pipeline);
            state->pending--;
         }
         if (objects)
            *failed += ShaderObjects::Update(*objects);
      },
      [state, failed] {
         state->updating = false;
         return System::Jobs::Outcome{*failed != 0, *failed ? std::format("{} pipelines couldn't be built with the replaced shaders, see the log", *failed) : std::string()};
      });
}

namespace {
// The dynamic states stay as they are: they may be for the game's next pipeline
void BindOriginal(const DeviceDispatch& dispatch, Tracking::Vulkan::CommandBuffer& command_buffer, VkPipelineBindPoint bind_point)
{
   Tracking::Vulkan::CommandBuffer::State& state = command_buffer.state;
   if (!state.pipelines[bind_point])
      return;
   const bool graphics = bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;
   const VkPipeline pipeline = state.pipelines[bind_point]->handle;
   const std::shared_ptr<const Built> variant = FindVariant(dispatch, command_buffer.handle, bind_point, pipeline,
      graphics ? Resources::Upgrade::Vulkan::GetTargetFormats(dispatch, command_buffer.handle) : nullptr, true);
   if (pipeline == VK_NULL_HANDLE)
      ShaderObjects::Rebind(dispatch, command_buffer.handle, bind_point, true);
   else
      dispatch.functions.CmdBindPipeline(command_buffer.handle, bind_point, variant ? variant->handle : pipeline);
   if (graphics)
      Resources::Upgrade::Vulkan::OnBindPipeline(dispatch, command_buffer.handle, pipeline, variant ? variant->formats : nullptr);
   const Rebound rebound = OnBindPipeline(dispatch, command_buffer.handle, bind_point, pipeline, variant);
   state.variants[bind_point] = variant;
   state.uses_original[bind_point] = true;
   state.luma_sets[bind_point] = {};
   state.texture_sets[bind_point].bound = false;
   if (rebound.lost)
      BindOriginal(dispatch, command_buffer, rebound.lost->bind_point);
}
} // namespace
} // namespace Vulkan

void UseOriginal(VkCommandBuffer_T* command_buffer, ShaderStage stage)
{
   const Hooks::Vulkan::DeviceDispatch* dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
   Tracking::Vulkan::CommandBuffer* recorded = dispatch && dispatch->objects ? Tracking::Vulkan::FindCommandBuffer(*dispatch, command_buffer) : nullptr;
   const VkPipelineBindPoint bind_point = stage == ShaderStage::Compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
   const Vulkan::Built* variant = recorded ? recorded->state.variants[bind_point].get() : nullptr;
   // One that is only for other formats has the game's already
   if (variant && !Vulkan::IsEmpty(variant->compiled))
      Vulkan::BindOriginal(*dispatch, *recorded, bind_point);
}
} // namespace Variants
} // namespace Shaders
} // namespace Luma
