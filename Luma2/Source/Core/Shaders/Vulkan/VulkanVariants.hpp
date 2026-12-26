#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Resources/Vulkan/VulkanLumaCBuffers.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Shaders/ShaderStages.hpp"
#include "Shaders/ShaderVariants.hpp"

// The replaced shaders of Vulkan. A shader is part of its pipeline: each game pipeline with a replaced one gets a second pipeline, made from
// a copy of its create info, which is bound in its place. So are the formats it draws to: it gets others for the passes with upgraded images.
// One linked from pipeline libraries is made from the copies of theirs. What a copy names (modules, layout, render pass, libraries) outlives the
// game's destruction of it.
namespace Luma {
namespace Tracking {
namespace Vulkan {
struct SetLayout;
} // namespace Vulkan
} // namespace Tracking

namespace Shaders {
namespace Variants {
namespace Vulkan {
using Hooks::Vulkan::DeviceDispatch;

struct DeviceState;
// By number
using GameSets = std::vector<std::shared_ptr<const Tracking::Vulkan::SetLayout>>;

struct Texture
{
   uint32_t entry = 0; // Resources::Database
   Spirv::Descriptor descriptor;
};

// The replaced shaders of a pipeline, null for the game's stage
using Key = std::array<std::shared_ptr<const CompiledShader>, STAGE_COUNT>;

// A pipeline in place of the game's
struct Built
{
   VkPipeline handle = VK_NULL_HANDLE; // Null for shader objects (ShaderObjects)
   VkPipeline library = VK_NULL_HANDLE; // Luma's it's linked from, which NVIDIA's driver goes on using
   Key compiled;
   std::array<Source, STAGE_COUNT> sources = {};
   bool reads_luma = false; // One of the shaders reads Luma's set
   Resources::LumaCBuffers::Vulkan::Model model = Resources::LumaCBuffers::Vulkan::Model::Sets;
   VkPipelineLayout luma_layout = VK_NULL_HANDLE; // The game's with that set, none with descriptor heaps
   std::shared_ptr<const GameSets> game_sets; // The game's in it, null when nothing follows them
   std::vector<Texture> textures; // Luma's, that the shaders request by their names (Resources::Database::Vulkan::BindForCall)
   bool reads_samplers = false; // Luma's static ones
   const Resources::Upgrade::Vulkan::TargetFormats* formats = nullptr; // What it draws to, null for the game's formats
   bool unblended = false; // The trace's (GetUnblended)
   bool purple = false; // The trace's action, which runs while Luma's shaders are off too
};

// Luma's cbuffers, to bind for the pipeline of a replaced shader
struct LumaBinding
{
   VkPipelineBindPoint bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS;
   VkPipelineLayout layout = VK_NULL_HANDLE;
   Resources::LumaCBuffers::Vulkan::Model model = Resources::LumaCBuffers::Vulkan::Model::Sets;
   VkPipeline game = VK_NULL_HANDLE; // The pipeline the replaced one is in place of
   Resources::LumaCBuffers::Vulkan::Set set;
};

struct Stats
{
   uint32_t pipelines = 0; // The game's that can get a variant
   uint32_t ready = 0; // With one for the published shaders
   uint32_t pending = 0; // Not reached yet by the job that builds them
   uint32_t failed = 0; // Whose variant the driver refused: the game's run
   uint32_t format_variants = 0; // Made for the passes with upgraded images
};

// After the device's shader store is made, before the game gets the device
void OnCreateDevice(VkDevice device);
// While the device lives
void OnDestroyDevice(VkDevice device);

// ---- The game's calls, any thread ----

void OnCreateModule(const DeviceDispatch& dispatch, VkShaderModule module, const VkShaderModuleCreateInfo& info);
// Pipelines can name the shader by it in place of the code
void OnIdentifyModule(const DeviceDispatch& dispatch, std::string_view identifier, const VkShaderModuleCreateInfo& info);
void OnCreateSetLayout(const DeviceDispatch& dispatch, VkDescriptorSetLayout layout, const VkDescriptorSetLayoutCreateInfo& info);
void OnDestroySetLayout(const DeviceDispatch& dispatch, VkDescriptorSetLayout layout);
void OnCreatePipelineLayout(const DeviceDispatch& dispatch, VkPipelineLayout layout, const VkPipelineLayoutCreateInfo& info);
// VkRenderPassCreateInfo or its second version
template <typename Info>
void OnCreateRenderPass(const DeviceDispatch& dispatch, VkRenderPass render_pass, const Info& info);
// After the game's pipeline was made. Makes its variant now if there is one: no frame shows the game's shader.
void OnCreatePipeline(const DeviceDispatch& dispatch, VkPipeline pipeline, const VkGraphicsPipelineCreateInfo& info);
void OnCreatePipeline(const DeviceDispatch& dispatch, VkPipeline pipeline, const VkComputePipelineCreateInfo& info);
void OnDestroyPipeline(const DeviceDispatch& dispatch, VkPipeline pipeline);
// True when a copy still needs the object: it's destroyed with the last one, not now
bool KeepModule(const DeviceDispatch& dispatch, VkShaderModule module, const VkAllocationCallbacks* allocator);
bool KeepPipelineLayout(const DeviceDispatch& dispatch, VkPipelineLayout layout, const VkAllocationCallbacks* allocator);
// A library, which pipelines linked from it may be linked from again
bool KeepPipeline(const DeviceDispatch& dispatch, VkPipeline pipeline, const VkAllocationCallbacks* allocator);
bool KeepSetLayout(const DeviceDispatch& dispatch, VkDescriptorSetLayout layout, const VkAllocationCallbacks* allocator);
bool KeepRenderPass(const DeviceDispatch& dispatch, VkRenderPass render_pass, const VkAllocationCallbacks* allocator);
// Null when the device can't have them. Valid while the device lives.
const Resources::LumaCBuffers::Vulkan::DeviceSets* GetLumaSets(const DeviceDispatch& dispatch);
// What to bind instead of the game's `pipeline`, in a pass that draws to `formats` (null: the game's). Null for the game's own.
// `original`: with the game's shaders, though some are replaced.
std::shared_ptr<const Built> FindVariant(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline,
   const Resources::Upgrade::Vulkan::TargetFormats* formats, bool original = false);

#if DEVELOPMENT
// For the trace: `bound`, which is what is bound in the place of the game's graphics `pipeline` (null for the game's itself), without blending.
// `bound` when it doesn't blend, null for the game's. Made the first time, on the calling thread. The error says why it can't be.
std::expected<std::shared_ptr<const Built>, std::string> GetUnblended(const DeviceDispatch& dispatch, VkPipeline pipeline, const std::shared_ptr<const Built>& bound);
#endif

struct Rebound
{
   std::optional<LumaBinding> luma; // The variant's, if it reads Luma's cbuffers
   std::optional<LumaBinding> lost; // Of the other bind point: its pipeline is to be bound again, and won't be a replaced one
};

// After `variant` was bound for `pipeline`, or the game's itself (null)
Rebound OnBindPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline,
   const std::shared_ptr<const Built>& variant);
// After the game bound sets, which may have unbound Luma's. They may be for its next pipeline, with a layout that isn't compatible: Luma's set would
// unbind them, so it waits for the next call.
void OnBindSets(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
// Ahead of each of the game's draws or dispatches, whose sets are all bound: Luma's, unless it still is, and the game's as its pipeline needs them
void BindLuma(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, bool compute);
void Bind(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const LumaBinding& binding);
// After the game wrote its push data, which may be where Luma's cbuffers are: they are put back
void OnPushData(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t offset, std::span<const std::byte> data);
// Ahead of a call of ray tracing pipelines, which are never replaced and may read all the push data: the game's is put back. Returns what to bind after
// the call.
std::optional<LumaBinding> RestorePushData(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
// Nothing is bound on it
void OnBeginCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
void OnEndCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);

// Any thread
Stats GetStats(const DeviceDispatch& dispatch);
// Presenting thread: queues the pipelines of what was published or forced since the last call
void UpdateVariants(const DeviceDispatch& dispatch);

// ---- What the shader objects' variants share (VulkanShaderObjects). Those with a dispatch need its `variants`. ----

// The game's pipeline layout with Luma's set added. Released while the device lives.
struct LumaLayout
{
   VkDevice device = VK_NULL_HANDLE;
   PFN_vkDestroyPipelineLayout destroy = nullptr;
   VkPipelineLayout handle = VK_NULL_HANDLE;
   std::shared_ptr<const GameSets> game_sets; // As Built's

   ~LumaLayout();
};

struct LumaLayoutResult
{
   std::shared_ptr<const LumaLayout> layout; // Null when it can't be made
   std::string error; // Why
};

// The variant to run: the forced one (trace), else the highest-priority one that compiled. Null for the game's.
std::shared_ptr<const CompiledShader> Choose(Store& store, uint32_t hash, ShaderStage stage, Source& source);
bool HasSameCode(const CompiledShader* a, const CompiledShader* b);
bool IsEmpty(const Key& key);
bool ReadsLuma(const Key& key);
bool ReadsSamplers(const Key& key);
// Luma's textures the shaders read. The error is one that can't be bound.
std::expected<std::vector<Texture>, std::string> GetTextures(const Key& key);
// Why the replaced shaders can't be bound, empty if they can. `error` is the one of the layout with Luma's set.
std::string GetRefusal(const DeviceDispatch& dispatch, const Key& key, std::span<const Texture> textures, Resources::LumaCBuffers::Vulkan::Model model, std::string_view error);
LumaLayoutResult CreateLumaLayout(const DeviceDispatch& dispatch, const VkPipelineLayoutCreateInfo& info, Resources::LumaCBuffers::Vulkan::Model model);
// They outlive the game's destruction of them
void KeepSetLayouts(const DeviceDispatch& dispatch, std::span<const VkDescriptorSetLayout> layouts);
void ReleaseSetLayouts(const DeviceDispatch& dispatch, std::span<const VkDescriptorSetLayout> layouts);
// Runs the game's bytecode patches. Returns the code's hash.
uint32_t TrackCode(const DeviceDispatch& dispatch, const VkShaderModuleCreateInfo& info);
} // namespace Vulkan
} // namespace Variants
} // namespace Shaders
} // namespace Luma
