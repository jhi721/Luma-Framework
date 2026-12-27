#include <algorithm>
#include <cstring>
#include <format>
#include <iterator>
#include <set>
#include <span>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsState.hpp"
#include "Log/Log.hpp"
#include "Shaders/ShaderMotionVectorsSpirv.hpp"
#include "Shaders/ShaderOutputClampSpirv.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Shaders/ShaderSpirvInstructions.hpp"
#include "System/JobQueue.hpp"
#include "Utils/Hash.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"

namespace Luma {
namespace Effects {
namespace MotionVectors {
namespace Vulkan {
namespace {
namespace Spirv = Shaders::Spirv;
using Hooks::Vulkan::DeviceFunctions;
using Shaders::Patching::MotionVectorBindings;
using Utils::Vulkan::FindInChain;

// What a module's entry points are, as far as the motion vectors go
struct Stages
{
   bool vertex = false;
   bool pixel = false;
   bool writes_depth = false;
   bool reads_draw_index = false;
};

Stages FindStages(std::span<const uint32_t> code)
{
   constexpr uint32_t VERTEX = 0, PIXEL = 4, OP_EXECUTION_MODE = 16, DEPTH_REPLACING = 12, DRAW_INDEX = 4426;
   Stages stages;
   if (code.size() <= Spirv::HEADER_WORDS || code[0] != Spirv::MAGIC)
      return stages;
   for (size_t at = Spirv::HEADER_WORDS; at < code.size();)
   {
      const std::optional<Spirv::Instruction> instruction = Spirv::ReadInstruction(code, at);
      if (!instruction || instruction->op == Spirv::OP_FUNCTION)
         break;
      stages.reads_draw_index |= instruction->op == Spirv::OP_DECORATE && instruction->operands.size() > 2 && instruction->operands[1] == Spirv::BUILT_IN && instruction->operands[2] == DRAW_INDEX;
      if (instruction->op == Spirv::OP_ENTRY_POINT && !instruction->operands.empty())
      {
         stages.vertex |= instruction->operands[0] == VERTEX;
         stages.pixel |= instruction->operands[0] == PIXEL;
      }
      stages.writes_depth |= instruction->op == OP_EXECUTION_MODE && instruction->operands.size() > 1 && instruction->operands[1] == DEPTH_REPLACING;
      at = instruction->GetEnd();
   }
   return stages;
}

std::vector<uint32_t> Patch(State& state, std::span<const uint32_t> game_code, std::span<const uint32_t> code)
{
   const Stages stages = FindStages(game_code);
   if (!stages.vertex && !stages.pixel)
      return {};
   const std::span<const uint8_t> bytecode(reinterpret_cast<const uint8_t*>(game_code.data()), game_code.size_bytes());
   const uint32_t hash = Utils::Hash::CRC32(bytecode);
   const Shaders::StoredCode kept = Shaders::KeepCode(hash, bytecode);
   {
      std::scoped_lock lock(state.shaders_mutex);
      state.shaders.try_emplace(hash, kept);
      if (stages.vertex && stages.reads_draw_index)
         state.draw_index_readers.insert(hash);
      if (stages.writes_depth)
         state.depth_writers.insert(hash);
   }
   return stages.vertex ? Shaders::Patching::MakeSpirvPositionInvariant(code).value_or(std::vector<uint32_t>()) : std::vector<uint32_t>();
}

// The stage with the patched code, in place of what the game gave it. False when it stays.
bool PatchStage(State& state, VkPipelineShaderStageCreateInfo& stage, Utils::Vulkan::Arena& arena)
{
   if (stage.stage != VK_SHADER_STAGE_VERTEX_BIT && stage.stage != VK_SHADER_STAGE_FRAGMENT_BIT)
      return false;
   const VkShaderModuleCreateInfo* inline_code = Vk::GetInlineCode(stage);
   if (!inline_code)
      return false;
   const std::span<const uint32_t> game_code(inline_code->pCode, inline_code->codeSize / sizeof(uint32_t));
   const std::vector<uint32_t> code = Patch(state, game_code, game_code);
   if (code.empty())
      return false;
   // The structures ahead of it would have to be copied, whatever they are
   if (stage.pNext != inline_code)
   {
      Refuse(state, "vertex shader", "its code comes after another extension of its stage: it may not draw to the same depth twice");
      return false;
   }
   VkShaderModuleCreateInfo patched = *inline_code;
   patched.codeSize = code.size() * sizeof(uint32_t);
   patched.pCode = arena.Copy(code.data(), code.size());
   stage.pNext = arena.Copy(&patched, 1);
   return true;
}

// The dynamic states of a game's pipeline that shape its triangles stay, the ones of what the motion vectors have none of go
enum class DynamicUse : uint8_t
{
   Kept,
   Dropped,
   Unknown,
};

DynamicUse GetUse(VkDynamicState state)
{
   switch (state)
   {
   case VK_DYNAMIC_STATE_CULL_MODE:
   case VK_DYNAMIC_STATE_FRONT_FACE:
   case VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY:
   case VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE:
   case VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE:
   case VK_DYNAMIC_STATE_DEPTH_BIAS:
   case VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE:
   case VK_DYNAMIC_STATE_LINE_WIDTH:
   case VK_DYNAMIC_STATE_POLYGON_MODE_EXT:
   case VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT:
   case VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT:
   case VK_DYNAMIC_STATE_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE_EXT:
   case VK_DYNAMIC_STATE_PROVOKING_VERTEX_MODE_EXT:
   case VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE: return DynamicUse::Kept;
   case VK_DYNAMIC_STATE_VIEWPORT:
   case VK_DYNAMIC_STATE_SCISSOR:
   case VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT:
   case VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT:
   case VK_DYNAMIC_STATE_BLEND_CONSTANTS:
   case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE:
   case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE:
   case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP:
   case VK_DYNAMIC_STATE_DEPTH_BOUNDS:
   case VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE:
   case VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK:
   case VK_DYNAMIC_STATE_STENCIL_WRITE_MASK:
   case VK_DYNAMIC_STATE_STENCIL_REFERENCE:
   case VK_DYNAMIC_STATE_STENCIL_OP:
   case VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE:
   case VK_DYNAMIC_STATE_LOGIC_OP_EXT:
   case VK_DYNAMIC_STATE_LOGIC_OP_ENABLE_EXT:
   case VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT:
   case VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT:
   case VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT:
   case VK_DYNAMIC_STATE_RASTERIZATION_SAMPLES_EXT:
   case VK_DYNAMIC_STATE_SAMPLE_MASK_EXT:
   case VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT:
   case VK_DYNAMIC_STATE_ALPHA_TO_ONE_ENABLE_EXT:
   case VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_ENABLE_EXT: // The depth isn't multisampled (FindDepth)
   case VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT:
   case VK_DYNAMIC_STATE_PATCH_CONTROL_POINTS_EXT:
   case VK_DYNAMIC_STATE_TESSELLATION_DOMAIN_ORIGIN_EXT:
   case VK_DYNAMIC_STATE_LINE_RASTERIZATION_MODE_EXT:
   case VK_DYNAMIC_STATE_LINE_STIPPLE_ENABLE_EXT: return DynamicUse::Dropped;
   default: return DynamicUse::Unknown;
   }
}

std::string FindRefusal(const Pipeline& pipeline, bool targets_only)
{
   const PipelineCopy& copy = *pipeline.copy;
   const VkGraphicsPipelineCreateInfo& info = copy.graphics;
   if (copy.uses_descriptor_buffers)
      return "it reads its descriptors from descriptor buffers";
   if (copy.uses_descriptor_heaps)
      return "it reads its descriptors from descriptor heaps";
   VkShaderStageFlags stages = 0;
   for (const VkPipelineShaderStageCreateInfo& stage : copy.stages)
      stages |= stage.stage;
   if (stages & (VK_SHADER_STAGE_MESH_BIT_EXT | VK_SHADER_STAGE_TASK_BIT_EXT))
      return "it has a mesh shader";
   if (stages & (VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT))
      return "it has tessellation shaders";
   if (stages & VK_SHADER_STAGE_GEOMETRY_BIT)
      return "it has a geometry shader";
   if (!(stages & VK_SHADER_STAGE_VERTEX_BIT) || pipeline.vertex_shader_hash == 0)
      return "it has no vertex shader Luma knows";
   if (targets_only && pipeline.writes_depth)
      return "its pixel shader writes the depth";
   if (!copy.left_out.empty())
      return copy.left_out;
   for (uint32_t i = 0; info.pDynamicState && i < info.pDynamicState->dynamicStateCount; i++)
   {
      if (const VkDynamicState dynamic = info.pDynamicState->pDynamicStates[i]; GetUse(dynamic) == DynamicUse::Unknown)
         return dynamic == VK_DYNAMIC_STATE_VERTEX_INPUT_EXT ? "its vertex input is dynamic" : std::format("it has the dynamic state {}", uint32_t(dynamic));
   }
   if (!info.pVertexInputState || !info.pInputAssemblyState || !info.pRasterizationState)
      return "its state isn't known";
   if (copy.rendering && copy.rendering->viewMask != 0)
      return "it draws several views";
   if (FindInChain<VkPipelineRasterizationStateStreamCreateInfoEXT>(info.pRasterizationState->pNext, VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT))
      return "it uses transform feedback";
   for (auto* chain = info.pViewportState ? static_cast<const VkBaseInStructure*>(info.pViewportState->pNext) : nullptr; chain; chain = chain->pNext)
   {
      if (chain->sType != VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT)
         return std::format("an extension of its viewports (VkStructureType {})", uint32_t(chain->sType));
   }
   if (info.pViewportState && (info.pViewportState->viewportCount > 1 || info.pViewportState->scissorCount > 1))
      return "it draws to several viewports";
   if (!pipeline.layout)
      return "its layout isn't known";
   return pipeline.layout->error;
}

std::vector<VkPushConstantRange> SplitPushes(std::span<const VkPushConstantRange> ranges)
{
   std::set<uint32_t> bounds;
   for (const VkPushConstantRange& range : ranges)
   {
      bounds.insert(range.offset);
      bounds.insert(range.offset + range.size);
   }
   std::vector<VkPushConstantRange> split;
   for (auto it = bounds.begin(); it != bounds.end() && std::next(it) != bounds.end(); ++it)
   {
      VkPushConstantRange part = {.offset = *it, .size = *std::next(it) - *it};
      for (const VkPushConstantRange& range : ranges)
      {
         if (range.offset <= part.offset && part.offset < range.offset + range.size)
            part.stageFlags |= range.stageFlags;
      }
      if (part.stageFlags != 0)
         split.push_back(part);
   }
   return split;
}

// Adds the sets that the code declares
Spirv::Module AddSets(Reads& reads, std::span<const uint32_t> code, ShaderStage stage)
{
   Spirv::Module module = Spirv::Reflect({reinterpret_cast<const uint8_t*>(code.data()), code.size_bytes()}, stage).value_or(Spirv::Module());
   for (const Spirv::Descriptor& descriptor : module.descriptors)
   {
      if (descriptor.space != Spirv::PUSH_CONSTANT_SPACE && !std::ranges::contains(reads.sets, descriptor.space))
         reads.sets.push_back(descriptor.space);
   }
   return module;
}

Reads GetReads(const Shaders::Patching::SpirvMotionVectors& patched, std::span<const uint32_t> code)
{
   Reads reads = {.pushed_floats = patched.pushed_floats, .push_constants = patched.push_constants, .vertex_index = patched.vertex_index, .instance_index = patched.instance_index};
   const Spirv::Module module = AddSets(reads, code, ShaderStage::Vertex);
   for (const auto& buffer : patched.buffers)
   {
      Reads::Buffer& added = reads.buffers.emplace_back(Reads::Buffer{buffer.set, buffer.binding, buffer.storage, buffer.previous_binding});
      for (const Shaders::Compiler::ConstantBuffer& block : module.constant_buffers)
      {
         if (!buffer.storage && block.space == buffer.set && block.slot == buffer.binding)
            added.size = block.size;
      }
      if (!std::ranges::contains(reads.sets, buffer.set))
         reads.sets.push_back(buffer.set);
   }
   for (const auto& address : patched.addresses)
      reads.addresses.push_back({address.push_offset, address.size});
   return reads;
}

// Empty when it isn't known
std::vector<uint32_t> FindCode(State& state, uint32_t hash)
{
   Shaders::StoredCode code;
   {
      std::scoped_lock lock(state.shaders_mutex);
      if (const auto it = state.shaders.find(hash); it != state.shaders.end())
         code = it->second;
   }
   const Shaders::StoredCode::View view = code.Read();
   const std::span<const uint32_t> words = Spirv::GetWords(view);
   return {words.begin(), words.end()};
}

// Of the pixel shader that is patched, empty when it isn't known
std::vector<uint32_t> FindPixelCode(State& state, const Pipeline& pipeline, const VersionKey& key)
{
   if (!key.pixel)
      return FindCode(state, pipeline.pixel_shader_hash);
   const std::span<const uint32_t> words = Spirv::GetWords(key.pixel->bytecode);
   return {words.begin(), words.end()};
}

// The pixel stage without the game's chain. A bytecode patch has the game's entry point, a file doesn't.
VkPipelineShaderStageCreateInfo MakePixelStage(const VkPipelineShaderStageCreateInfo& game, const VersionKey& key)
{
   VkPipelineShaderStageCreateInfo stage = game;
   stage.flags = 0;
   stage.pNext = nullptr;
   if (key.pixel && !key.pixel->is_patch)
      stage.pName = "main";
   return stage;
}

VkShaderModule CreateModule(const State& state, std::span<const uint32_t> code, Owned& owned)
{
   const VkShaderModuleCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code.size_bytes(), .pCode = code.data()};
   VkShaderModule created = VK_NULL_HANDLE;
   if (state.owner->functions.CreateShaderModule(state.device, &info, nullptr, &created) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   owned = Owned(state.owner, &DeviceFunctions::DestroyShaderModule, created);
   return created;
}

// The game's own, which it may rely on for the bounds checks of its buffers
std::optional<VkPipelineRobustnessCreateInfoEXT> GetRobustness(const VkGraphicsPipelineCreateInfo& game, const VkPipelineShaderStageCreateInfo& vertex_stage)
{
   const auto* robustness = FindInChain<VkPipelineRobustnessCreateInfoEXT>(vertex_stage.pNext, VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT);
   if (!robustness)
      robustness = FindInChain<VkPipelineRobustnessCreateInfoEXT>(game.pNext, VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT);
   if (!robustness)
      return std::nullopt;
   VkPipelineRobustnessCreateInfoEXT robust = *robustness;
   robust.pNext = nullptr;
   return robust;
}

enum class TargetBlend : uint8_t
{
   None,
   Max, // The strongest of its draws
   Alpha, // By the alpha that the pixel shader writes
};

// The state that the second draws share
struct SecondState
{
   std::span<const VkPipelineShaderStageCreateInfo> stages;
   const VkPipelineVertexInputStateCreateInfo* vertex_input = nullptr;
   std::span<const VkDynamicState> dynamic; // Of the game's
   std::optional<VkCompareOp> compare; // None: no depth test
   VkFormat color = VK_FORMAT_UNDEFINED, depth = VK_FORMAT_UNDEFINED;
   TargetBlend blend = TargetBlend::None;
};

std::expected<VkPipeline, std::string> CreateSecondPipeline(State& state, const Pipeline& pipeline, const SecondState& second)
{
   const VkGraphicsPipelineCreateInfo& game = pipeline.copy->graphics;
   std::vector<VkDynamicState> dynamic(second.dynamic.begin(), second.dynamic.end());
   dynamic.insert(dynamic.end(), {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR});
   const VkPipelineDynamicStateCreateInfo dynamic_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = uint32_t(dynamic.size()), .pDynamicStates = dynamic.data()};
   const VkPipelineViewportStateCreateInfo viewport = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .pNext = game.pViewportState ? game.pViewportState->pNext : nullptr,
      .viewportCount = 1,
      .scissorCount = 1};
   const VkPipelineMultisampleStateCreateInfo multisample = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   const VkPipelineDepthStencilStateCreateInfo depth_stencil = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = second.compare.has_value(), .depthCompareOp = second.compare.value_or(VK_COMPARE_OP_ALWAYS)};
   const bool by_alpha = second.blend == TargetBlend::Alpha;
   const VkPipelineColorBlendAttachmentState target = {.blendEnable = second.blend != TargetBlend::None,
      .srcColorBlendFactor = by_alpha ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_ONE,
      .dstColorBlendFactor = by_alpha ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE,
      .colorBlendOp = by_alpha ? VK_BLEND_OP_ADD : VK_BLEND_OP_MAX,
      .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
      .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
      .alphaBlendOp = VK_BLEND_OP_MAX,
      .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT};
   const VkPipelineColorBlendStateCreateInfo blend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &target};
   const std::optional<VkPipelineRobustnessCreateInfoEXT> robust = GetRobustness(game, *std::ranges::find(pipeline.copy->stages, VK_SHADER_STAGE_VERTEX_BIT, &VkPipelineShaderStageCreateInfo::stage));
   const VkGraphicsPipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .pNext = robust ? &*robust : nullptr,
      .stageCount = uint32_t(second.stages.size()),
      .pStages = second.stages.data(),
      .pVertexInputState = second.vertex_input,
      .pInputAssemblyState = game.pInputAssemblyState,
      .pViewportState = &viewport,
      .pRasterizationState = game.pRasterizationState,
      .pMultisampleState = &multisample,
      .pDepthStencilState = &depth_stencil,
      .pColorBlendState = &blend,
      .pDynamicState = &dynamic_info,
      .layout = pipeline.layout->handle,
      .renderPass = GetRenderPass(state, second.color, second.depth, true)};
   if (info.renderPass == VK_NULL_HANDLE)
      return std::unexpected("the driver refused the pass for it");
   VkPipeline created = VK_NULL_HANDLE;
   const VkResult result = state.owner->functions.CreateGraphicsPipelines(state.device, VK_NULL_HANDLE, 1, &info, nullptr, &created);
   if (result != VK_SUCCESS)
      return std::unexpected(std::format("vkCreateGraphicsPipelines failed ({})", int32_t(result)));
   return created;
}

// Empty for a pixel shader that can't have it
std::vector<uint32_t> PatchMask(const Config& config, PixelPatch patch, std::span<const uint32_t> code, std::string* error)
{
   using Shaders::Patching::ReactiveMask;
   ReactiveMask mask = ReactiveMask::Alpha;
   switch (patch)
   {
   case PixelPatch::MaskAlpha: break;
   case PixelPatch::MaskAdditive: mask = ReactiveMask::Additive; break;
   case PixelPatch::MaskAdditiveOne: mask = ReactiveMask::AdditiveOne; break;
   case PixelPatch::MaskPremultiplied: mask = ReactiveMask::Premultiplied; break;
   default:
      *error = "the game has no patch for it";
      return config.patch_pixel_shader ? config.patch_pixel_shader(patch, code, error) : std::vector<uint32_t>();
   }
   *error = "its pixel shader has no float4 color";
   return Shaders::Patching::WriteSpirvReactiveMask(code, mask).value_or(std::vector<uint32_t>());
}

// The game's draw with its pixel shader writing the masks. It tests against the depth that the pass left, and writes none.
std::expected<Velocity, std::string> MakeMask(State& state, const Pipeline& pipeline, const VersionKey& key)
{
   if (pipeline.writes_depth && state.config->mask_targets_only)
      return std::unexpected("its pixel shader writes the depth");
   const VkGraphicsPipelineCreateInfo& game = pipeline.copy->graphics;
   Velocity made = {.dynamic = pipeline.dynamic};
   std::array<Owned, 2> modules;
   std::vector<VkPipelineShaderStageCreateInfo> stages;
   Hooks::Scope::Guard scope;
   for (const VkPipelineShaderStageCreateInfo& game_stage : pipeline.copy->stages)
   {
      const bool pixel = game_stage.stage == VK_SHADER_STAGE_FRAGMENT_BIT;
      const std::vector<uint32_t> code = pixel ? FindPixelCode(state, pipeline, key) : FindCode(state, pipeline.vertex_shader_hash);
      if (code.empty())
         return std::unexpected("its code isn't known");
      AddSets(made.reads, code, pixel ? ShaderStage::Pixel : ShaderStage::Vertex);
      std::string error;
      // The positions as the game's draw had them, for its depth test
      const std::vector<uint32_t> patched = pixel ? PatchMask(*state.config, key.patch, code, &error) : Shaders::Patching::MakeSpirvPositionInvariant(code).value_or(code);
      if (patched.empty())
         return std::unexpected(std::move(error));
      VkPipelineShaderStageCreateInfo stage = pixel ? MakePixelStage(game_stage, key) : game_stage;
      stage.flags = 0;
      stage.pNext = nullptr;
      stage.module = CreateModule(state, patched, modules[pixel]);
      if (stage.module == VK_NULL_HANDLE)
         return std::unexpected("the driver refused its patched code");
      stages.push_back(stage);
   }
   if (stages.size() != modules.size())
      return std::unexpected("it has no pixel shader");
   const std::expected<VkPipeline, std::string> created = CreateSecondPipeline(state, pipeline,
      {.stages = stages,
         .vertex_input = game.pVertexInputState,
         .dynamic = made.dynamic,
         .compare = key.compare,
         .color = MASK_FORMAT,
         .depth = key.depth,
         .blend = TargetBlend::Max});
   if (!created)
      return std::unexpected(created.error());
   made.handle = *created;
   made.owned = Owned(state.owner, &DeviceFunctions::DestroyPipeline, *created);
   return made;
}

// The motion vectors need the game's pixel shader: for the alpha they are blended by, for what it discards where no depth tells it, or for the depth
// it writes
bool NeedsPixelShader(const Pipeline& pipeline, const VersionKey& key)
{
   return key.patch == PixelPatch::Blended || (key.patch == PixelPatch::MotionVectors && (key.compare != VK_COMPARE_OP_EQUAL || pipeline.writes_depth));
}

std::expected<Velocity, std::string> MakeVelocity(State& state, const Pipeline& pipeline, const VersionKey& key)
{
   const bool previous_vertices = key.previous_vertices, needs_pixel = NeedsPixelShader(pipeline, key);
   const VkGraphicsPipelineCreateInfo& game = pipeline.copy->graphics;
   const VkPipelineShaderStageCreateInfo& game_stage = *std::ranges::find(pipeline.copy->stages, VK_SHADER_STAGE_VERTEX_BIT, &VkPipelineShaderStageCreateInfo::stage);
   const std::vector<uint32_t> code = FindCode(state, pipeline.vertex_shader_hash);
   if (code.empty())
      return std::unexpected("its code isn't known");
   const std::expected<Shaders::Patching::SpirvMotionVectors, std::string> patched = Shaders::Patching::AddSpirvMotionVectors(code,
      {.entry_point = game_stage.pName, .set = pipeline.layout->set, .previous_vertices = previous_vertices, .max_locations = state.limits.vertex_attributes, .keep_outputs = needs_pixel, .max_output_locations = state.limits.varyings});
   {
      std::scoped_lock lock(state.shaders_mutex);
      state.records[{pipeline.vertex_shader_hash, previous_vertices}] = {.refusal = patched ? std::string() : patched.error(), .texel_buffers = patched && patched->texel_buffers};
   }
   if (!patched)
      return std::unexpected(patched.error());

   Hooks::Scope::Guard scope;
   std::array<Owned, 2> modules;
   VkPipelineShaderStageCreateInfo stages[2] = {game_stage, {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .pName = "main"}};
   stages[0].flags = 0;
   stages[0].pNext = nullptr;
   stages[0].module = CreateModule(state, patched->code, modules[0]);
   std::vector<uint32_t> pixel_code;
   Velocity made = {.reads = GetReads(*patched, code), .dynamic = pipeline.dynamic};
   if (needs_pixel)
   {
      const auto game_pixel = std::ranges::find(pipeline.copy->stages, VK_SHADER_STAGE_FRAGMENT_BIT, &VkPipelineShaderStageCreateInfo::stage);
      const std::vector<uint32_t> game_code = FindPixelCode(state, pipeline, key);
      if (game_pixel == pipeline.copy->stages.end() || game_code.empty())
         return std::unexpected("it has no pixel shader Luma knows");
      std::optional<std::vector<uint32_t>> written = Shaders::Patching::WriteSpirvBlendedMotionVector(game_code, patched->position_location);
      if (!written)
         return std::unexpected("its pixel shader has no float4 color, or reads what the vertex shader doesn't write");
      pixel_code = std::move(*written);
      stages[1] = MakePixelStage(*game_pixel, key);
      AddSets(made.reads, game_code, ShaderStage::Pixel);
   }
   else
      pixel_code = Shaders::Patching::MakeSpirvMotionVectorPixelShader();
   stages[1].module = CreateModule(state, pixel_code, modules[1]);
   if (stages[0].module == VK_NULL_HANDLE || stages[1].module == VK_NULL_HANDLE)
      return std::unexpected("the driver refused its patched code");

   VkPipelineVertexInputStateCreateInfo vertex_input = *game.pVertexInputState;
   std::vector<VkVertexInputBindingDescription> bindings(vertex_input.pVertexBindingDescriptions, vertex_input.pVertexBindingDescriptions + vertex_input.vertexBindingDescriptionCount);
   // Those it doesn't read may have no room next to the previous ones
   std::vector<VkVertexInputAttributeDescription> attributes;
   for (const VkVertexInputAttributeDescription& attribute : std::span(vertex_input.pVertexAttributeDescriptions, vertex_input.vertexAttributeDescriptionCount))
   {
      if (attribute.location < 64 && (patched->locations >> attribute.location & 1))
         attributes.push_back(attribute);
   }
   if (previous_vertices)
   {
      for (size_t i = 0, count = attributes.size(); i < count; i++)
      {
         VkVertexInputAttributeDescription previous = attributes[i];
         previous.location += patched->previous_location;
         previous.binding += pipeline.previous_binding;
         attributes.push_back(previous);
      }
      for (const VkVertexInputBindingDescription& binding : pipeline.bindings)
         bindings.push_back({binding.binding + pipeline.previous_binding, binding.stride, binding.inputRate});
   }
   vertex_input.vertexBindingDescriptionCount = uint32_t(bindings.size());
   vertex_input.pVertexBindingDescriptions = bindings.data();
   vertex_input.vertexAttributeDescriptionCount = uint32_t(attributes.size());
   vertex_input.pVertexAttributeDescriptions = attributes.data();

   const std::expected<VkPipeline, std::string> created = CreateSecondPipeline(state, pipeline,
      {.stages = stages,
         .vertex_input = &vertex_input,
         .dynamic = made.dynamic,
         .compare = key.compare,
         .color = MOTION_VECTOR_FORMAT,
         .depth = key.depth,
         .blend = key.patch == PixelPatch::Blended ? TargetBlend::Alpha : TargetBlend::None});
   if (!created)
      return std::unexpected(created.error());
   made.handle = *created;
   made.owned = Owned(state.owner, &DeviceFunctions::DestroyPipeline, *created);
   return made;
}
} // namespace

namespace {
// Counts a refusal. True the first time.
bool Count(State& state, std::string_view reason)
{
   std::scoped_lock lock(state.shaders_mutex);
   const auto it = state.refusals.find(reason);
   if (it != state.refusals.end())
   {
      it->second++;
      return false;
   }
   state.refusals.emplace(reason, 1);
   return true;
}
} // namespace

void Refuse(State& state, std::string_view what, std::string_view reason)
{
   if (Count(state, reason))
      Log::Warning("Motion vectors: a {} gets none, {}", what, reason);
}

void Tell(State& state, std::string_view reason)
{
   if (Count(state, reason))
      Log::Warning("Motion vectors: {}", reason);
}

std::vector<uint32_t> PatchShader(const DeviceDispatch& dispatch, std::span<const uint32_t> game_code, std::span<const uint32_t> code)
{
   return dispatch.motion_vectors ? Patch(*dispatch.motion_vectors, game_code, code) : std::vector<uint32_t>();
}

std::vector<VkGraphicsPipelineCreateInfo> PatchPipelines(State* state, std::span<const VkGraphicsPipelineCreateInfo> infos, Utils::Vulkan::Arena& arena)
{
   std::vector<VkGraphicsPipelineCreateInfo> patched;
   for (size_t i = 0; state && i < infos.size(); i++)
   {
      const std::span<const VkPipelineShaderStageCreateInfo> game = Vk::GetStages(infos[i]);
      std::vector<VkPipelineShaderStageCreateInfo> stages(game.begin(), game.end());
      bool changed = false;
      for (VkPipelineShaderStageCreateInfo& stage : stages)
         changed |= PatchStage(*state, stage, arena);
      if (!changed)
         continue;
      if (patched.empty())
         patched.assign(infos.begin(), infos.end());
      patched[i].pStages = arena.Copy(stages.data(), stages.size());
   }
   return patched;
}

void PatchCopy(State* state, PipelineCopy& copy)
{
   if (!state)
      return;
   for (VkPipelineShaderStageCreateInfo& stage : copy.stages)
      PatchStage(*state, stage, copy.code_arena);
}

std::shared_ptr<const Layout> CreateLayout(State* state, const VkPipelineLayoutCreateInfo& info, VkDescriptorSetLayoutCreateFlags flags)
{
   if (!state)
      return nullptr;
   auto layout = std::make_shared<Layout>();
   layout->set = info.setLayoutCount;
   std::vector<VkDescriptorSetLayout> sets(info.pSetLayouts, info.pSetLayouts + info.setLayoutCount);
   for (const VkDescriptorSetLayout set : sets)
      layout->sets.push_back(state->objects->set_layouts.Find(set));
   if (flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT)
      layout->error = "it reads its descriptors from descriptor buffers";
   else if (info.setLayoutCount >= state->limits.sets)
      layout->error = std::format("it uses {} descriptor sets and the device has no more", info.setLayoutCount);
   if (!layout->error.empty())
      return layout;
   // With dynamic offsets, the game's and Luma's
   size_t uniform_buffers = 1 + Shaders::Patching::MotionVectorBindings::DYNAMIC_UNIFORM_BUFFERS, storage_buffers = 1;
   layout->dynamic = !std::ranges::contains(layout->sets, nullptr);
   if (layout->dynamic)
   {
      for (const std::shared_ptr<const Vk::SetLayout>& set : layout->sets)
      {
         uniform_buffers += set->dynamic_count - set->dynamic_storage_count;
         storage_buffers += set->dynamic_storage_count;
      }
      layout->dynamic = uniform_buffers <= state->limits.dynamic_uniform_buffers && storage_buffers <= state->limits.dynamic_storage_buffers;
   }
   sets.push_back(state->set_layouts[layout->dynamic]);
   VkPipelineLayoutCreateInfo extended = info;
   extended.setLayoutCount = uint32_t(sets.size());
   extended.pSetLayouts = sets.data();
   Hooks::Scope::Guard scope;
   VkPipelineLayout created = VK_NULL_HANDLE;
   if (const VkResult result = state->owner->functions.CreatePipelineLayout(state->device, &extended, nullptr, &created); result != VK_SUCCESS)
   {
      layout->error = std::format("the driver refused its layout with Luma's set ({})", int32_t(result));
      return layout;
   }
   layout->handle = created;
   layout->owned = Owned(state->owner, &DeviceFunctions::DestroyPipelineLayout, created);
   layout->pushes = SplitPushes({info.pPushConstantRanges, info.pushConstantRangeCount});
   return layout;
}

void OnCreatePipeline(State* state, VkPipeline handle, std::shared_ptr<const PipelineCopy> copy, std::string_view error, std::shared_ptr<const Layout> layout,
   const std::array<uint32_t, Shaders::STAGE_COUNT>& hashes)
{
   if (!state || (copy && copy->compute))
      return;
   auto pipeline = std::make_shared<Pipeline>();
   pipeline->copy = std::move(copy);
   pipeline->layout = std::move(layout);
   pipeline->vertex_shader_hash = hashes[size_t(ShaderStage::Vertex)];
   pipeline->pixel_shader_hash = hashes[size_t(ShaderStage::Pixel)];
   if (!pipeline->copy)
      pipeline->refusal = error;
   else
   {
      {
         std::scoped_lock lock(state->shaders_mutex);
         pipeline->writes_depth = state->depth_writers.contains(pipeline->pixel_shader_hash);
         pipeline->reads_draw_index = state->draw_index_readers.contains(pipeline->vertex_shader_hash);
      }
      pipeline->refusal = FindRefusal(*pipeline, state->config->targets_only);
   }
   if (pipeline->refusal.empty())
   {
      const VkPipelineVertexInputStateCreateInfo& input = *pipeline->copy->graphics.pVertexInputState;
      pipeline->bindings.assign(input.pVertexBindingDescriptions, input.pVertexBindingDescriptions + input.vertexBindingDescriptionCount);
      uint32_t count = 0;
      for (const VkVertexInputBindingDescription& binding : pipeline->bindings)
      {
         count = std::max(count, binding.binding + 1);
         constexpr VkDeviceSize LARGEST_ATTRIBUTE = 32;
         VkDeviceSize& extent = pipeline->extents.emplace_back(0);
         for (const VkVertexInputAttributeDescription& attribute : std::span(input.pVertexAttributeDescriptions, input.vertexAttributeDescriptionCount))
         {
            if (attribute.binding == binding.binding)
               extent = std::max(extent, attribute.offset + LARGEST_ATTRIBUTE);
         }
      }
      // The rates of an extension are for its bindings
      pipeline->previous_binding = !input.pNext && count * 2 <= state->limits.vertex_bindings ? count : 0;
      if (const VkPipelineDynamicStateCreateInfo* dynamic = pipeline->copy->graphics.pDynamicState)
         std::ranges::copy_if(std::span(dynamic->pDynamicStates, dynamic->dynamicStateCount), std::back_inserter(pipeline->dynamic), [](VkDynamicState kept) { return GetUse(kept) == DynamicUse::Kept; });
      pipeline->dynamic_strides = std::ranges::contains(pipeline->dynamic, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE);
   }
   state->pipelines.Add(handle, std::move(pipeline));
}

void OnDestroyPipeline(const DeviceDispatch& dispatch, VkPipeline pipeline)
{
   if (dispatch.motion_vectors)
      dispatch.motion_vectors->pipelines.Remove(pipeline);
}

const Velocity* FindVelocity(const std::shared_ptr<State>& state, const std::shared_ptr<Pipeline>& pipeline, const VersionKey& key)
{
   const bool mask = key.patch != PixelPatch::MotionVectors && key.patch != PixelPatch::Blended;
   Pipeline::Version& last = pipeline->last[mask];
   if (last.velocity && last.key == key)
      return last.velocity.get();
   size_t index = 0; // They are only added to
   {
      std::scoped_lock lock(pipeline->mutex);
      const auto it = std::ranges::find(pipeline->versions, key, &Pipeline::Version::key);
      if (it != pipeline->versions.end())
      {
         if (it->velocity)
            last = *it;
         return it->velocity.get();
      }
      index = pipeline->versions.size();
      pipeline->versions.push_back({key});
   }
   System::Jobs::Queue("Motion vectors", [state = std::weak_ptr(state), pipeline, key, index, mask] {
      const std::shared_ptr<State> found = state.lock();
      if (!found)
         return;
      std::shared_lock lifetime(found->lifetime_mutex);
      if (found->destroyed)
         return;
      std::expected<Velocity, std::string> made = mask ? MakeMask(*found, *pipeline, key) : MakeVelocity(*found, *pipeline, key);
      if (mask || NeedsPixelShader(*pipeline, key))
      {
         std::scoped_lock lock(found->shaders_mutex);
         found->pixel_records[{pipeline->pixel_shader_hash, key.patch}] = made ? std::string() : made.error();
      }
      if (!made)
         Refuse(*found, mask ? std::format("reactive mask of a pixel shader (0x{:08X})", pipeline->pixel_shader_hash) : std::format("vertex shader (0x{:08X})", pipeline->vertex_shader_hash), made.error());
      auto velocity = std::make_shared<const Velocity>(made ? std::move(*made) : Velocity());
      std::scoped_lock lock(pipeline->mutex);
      pipeline->versions[index].velocity = std::move(velocity); }, [] { return System::Jobs::Outcome(); });
   return nullptr;
}

VkRenderPass GetRenderPass(State& state, VkFormat color_format, VkFormat depth, bool clear)
{
   std::scoped_lock lock(state.passes_mutex);
   const auto [it, added] = state.render_passes.try_emplace({color_format, depth, clear});
   if (!added)
      return it->second.first;
   const VkAttachmentDescription attachments[] = {{.format = color_format,
                                                     .samples = VK_SAMPLE_COUNT_1_BIT,
                                                     .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                                                     .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                                     .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                                     .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                                     .initialLayout = Resources::Allocator::Vulkan::REST_LAYOUT,
                                                     .finalLayout = Resources::Allocator::Vulkan::REST_LAYOUT},
      {.format = depth,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
         .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
         .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}};
   const VkAttachmentReference color = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, depth_stencil = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
   const bool has_depth = depth != VK_FORMAT_UNDEFINED;
   const VkSubpassDescription subpass = {
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &color, .pDepthStencilAttachment = has_depth ? &depth_stencil : nullptr};
   const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = has_depth ? 2u : 1u,
      .pAttachments = attachments,
      .subpassCount = 1,
      .pSubpasses = &subpass};
   Hooks::Scope::Guard scope;
   VkRenderPass created = VK_NULL_HANDLE;
   if (state.owner->functions.CreateRenderPass(state.device, &info, nullptr, &created) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   it->second = {created, Owned(state.owner, &DeviceFunctions::DestroyRenderPass, created)};
   return created;
}
} // namespace Vulkan
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
