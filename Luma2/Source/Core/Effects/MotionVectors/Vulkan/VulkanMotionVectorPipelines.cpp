#include <algorithm>
#include <cstring>
#include <format>
#include <iterator>
#include <set>
#include <span>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsState.hpp"
#include "Log/Log.hpp"
#include "Shaders/ShaderMotionVectorsSpirv.hpp"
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
   bool writes_depth = false;
};

Stages FindStages(std::span<const uint32_t> code)
{
   constexpr uint32_t VERTEX = 0, OP_EXECUTION_MODE = 16, DEPTH_REPLACING = 12;
   Stages stages;
   if (code.size() <= Spirv::HEADER_WORDS || code[0] != Spirv::MAGIC)
      return stages;
   for (size_t at = Spirv::HEADER_WORDS; at < code.size();)
   {
      const std::optional<Spirv::Instruction> instruction = Spirv::ReadInstruction(code, at);
      if (!instruction || instruction->op == Spirv::OP_DECORATE || instruction->op == Spirv::OP_FUNCTION)
         break;
      stages.vertex |= instruction->op == Spirv::OP_ENTRY_POINT && !instruction->operands.empty() && instruction->operands[0] == VERTEX;
      stages.writes_depth |= instruction->op == OP_EXECUTION_MODE && instruction->operands.size() > 1 && instruction->operands[1] == DEPTH_REPLACING;
      at = instruction->GetEnd();
   }
   return stages;
}

std::vector<uint32_t> Patch(State& state, std::span<const uint32_t> game_code, std::span<const uint32_t> code)
{
   const Stages stages = FindStages(game_code);
   if (!stages.vertex && !stages.writes_depth)
      return {};
   const uint32_t hash = Utils::Hash::CRC32({reinterpret_cast<const uint8_t*>(game_code.data()), game_code.size_bytes()});
   {
      std::scoped_lock lock(state.shaders_mutex);
      if (stages.vertex)
         state.vertex_shaders.try_emplace(hash, game_code.begin(), game_code.end());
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
   case VK_DYNAMIC_STATE_PATCH_CONTROL_POINTS_EXT:
   case VK_DYNAMIC_STATE_TESSELLATION_DOMAIN_ORIGIN_EXT:
   case VK_DYNAMIC_STATE_LINE_RASTERIZATION_MODE_EXT:
   case VK_DYNAMIC_STATE_LINE_STIPPLE_ENABLE_EXT: return DynamicUse::Dropped;
   default: return DynamicUse::Unknown;
   }
}

std::string FindRefusal(const Pipeline& pipeline, bool writes_depth)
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
   if (writes_depth)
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

Reads GetReads(const Shaders::Patching::SpirvMotionVectors& patched, std::span<const uint32_t> code)
{
   Reads reads = {.push_constants = patched.push_constants, .vertex_index = patched.vertex_index, .instance_index = patched.instance_index};
   const Spirv::Module module = Spirv::Reflect({reinterpret_cast<const uint8_t*>(code.data()), code.size_bytes()}, ShaderStage::Vertex).value_or(Spirv::Module());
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
   for (const Spirv::Descriptor& descriptor : module.descriptors)
   {
      if (descriptor.space != Spirv::PUSH_CONSTANT_SPACE && !std::ranges::contains(reads.sets, descriptor.space))
         reads.sets.push_back(descriptor.space);
   }
   return reads;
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

std::expected<Velocity, std::string> MakeVelocity(State& state, const Pipeline& pipeline, VkFormat depth, bool previous_vertices)
{
   const VkGraphicsPipelineCreateInfo& game = pipeline.copy->graphics;
   const VkPipelineShaderStageCreateInfo& game_stage = *std::ranges::find(pipeline.copy->stages, VK_SHADER_STAGE_VERTEX_BIT, &VkPipelineShaderStageCreateInfo::stage);
   std::vector<uint32_t> code;
   {
      std::scoped_lock lock(state.shaders_mutex);
      if (const auto it = state.vertex_shaders.find(pipeline.vertex_shader_hash); it != state.vertex_shaders.end())
         code = it->second;
   }
   if (code.empty())
      return std::unexpected("its code isn't known");
   const std::expected<Shaders::Patching::SpirvMotionVectors, std::string> patched = Shaders::Patching::AddSpirvMotionVectors(code,
      {.entry_point = game_stage.pName, .set = pipeline.layout->set, .previous_vertices = previous_vertices, .max_locations = state.limits.vertex_attributes});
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
   stages[1].module = CreateModule(state, Shaders::Patching::MakeSpirvMotionVectorPixelShader(), modules[1]);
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

   std::vector<VkDynamicState> dynamic = pipeline.dynamic;
   dynamic.insert(dynamic.end(), {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR});
   const VkPipelineDynamicStateCreateInfo dynamic_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = uint32_t(dynamic.size()), .pDynamicStates = dynamic.data()};
   const VkPipelineViewportStateCreateInfo viewport = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .pNext = game.pViewportState ? game.pViewportState->pNext : nullptr,
      .viewportCount = 1,
      .scissorCount = 1};
   const VkPipelineMultisampleStateCreateInfo multisample = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   const VkPipelineDepthStencilStateCreateInfo depth_stencil = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = VK_TRUE, .depthCompareOp = VK_COMPARE_OP_EQUAL};
   const VkPipelineColorBlendAttachmentState target = {.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT};
   const VkPipelineColorBlendStateCreateInfo blend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &target};
   // A game may leave the checks of its buffers' bounds to it
   const auto* robustness = FindInChain<VkPipelineRobustnessCreateInfoEXT>(game_stage.pNext, VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT);
   if (!robustness)
      robustness = FindInChain<VkPipelineRobustnessCreateInfoEXT>(game.pNext, VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT);
   VkPipelineRobustnessCreateInfoEXT robust = robustness ? *robustness : VkPipelineRobustnessCreateInfoEXT();
   robust.pNext = nullptr;
   const VkGraphicsPipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .pNext = robustness ? &robust : nullptr,
      .stageCount = uint32_t(std::size(stages)),
      .pStages = stages,
      .pVertexInputState = &vertex_input,
      .pInputAssemblyState = game.pInputAssemblyState,
      .pViewportState = &viewport,
      .pRasterizationState = game.pRasterizationState,
      .pMultisampleState = &multisample,
      .pDepthStencilState = &depth_stencil,
      .pColorBlendState = &blend,
      .pDynamicState = &dynamic_info,
      .layout = pipeline.layout->handle,
      .renderPass = GetRenderPass(state, depth, true)};
   if (info.renderPass == VK_NULL_HANDLE)
      return std::unexpected("the driver refused the pass for the motion vectors");
   VkPipeline created = VK_NULL_HANDLE;
   const VkResult result = state.owner->functions.CreateGraphicsPipelines(state.device, VK_NULL_HANDLE, 1, &info, nullptr, &created);
   if (result != VK_SUCCESS)
      return std::unexpected(std::format("vkCreateGraphicsPipelines failed ({})", int32_t(result)));
   return Velocity{.handle = created, .reads = GetReads(*patched, code), .owned = Owned(state.owner, &DeviceFunctions::DestroyPipeline, created)};
}
} // namespace

void Refuse(State& state, std::string_view what, std::string_view reason)
{
   {
      std::scoped_lock lock(state.shaders_mutex);
      const auto it = state.refusals.find(reason);
      if (it != state.refusals.end())
      {
         it->second++;
         return;
      }
      state.refusals.emplace(reason, 1);
   }
   Log::Warning("Motion vectors: a {} gets none, {}", what, reason);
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
      PatchStage(*state, stage, copy.arena);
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
   sets.push_back(state->set_layout);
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
      bool writes_depth = false;
      {
         std::scoped_lock lock(state->shaders_mutex);
         writes_depth = state->depth_writers.contains(pipeline->pixel_shader_hash);
      }
      pipeline->refusal = FindRefusal(*pipeline, writes_depth);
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

std::shared_ptr<const Velocity> FindVelocity(const std::shared_ptr<State>& state, const std::shared_ptr<Pipeline>& pipeline, VkFormat depth, bool previous_vertices)
{
   size_t index = 0; // They are only added to
   {
      std::scoped_lock lock(pipeline->mutex);
      const auto it = std::ranges::find_if(pipeline->versions, [&](const Pipeline::Version& version) { return version.depth == depth && version.previous_vertices == previous_vertices; });
      if (it != pipeline->versions.end())
         return it->velocity;
      index = pipeline->versions.size();
      pipeline->versions.push_back({depth, previous_vertices});
   }
   System::Jobs::Queue("Motion vectors", [state = std::weak_ptr(state), pipeline, depth, previous_vertices, index] {
      const std::shared_ptr<State> found = state.lock();
      if (!found)
         return;
      std::shared_lock lifetime(found->lifetime_mutex);
      if (found->destroyed)
         return;
      std::expected<Velocity, std::string> made = MakeVelocity(*found, *pipeline, depth, previous_vertices);
      if (!made)
         Refuse(*found, std::format("vertex shader (0x{:08X})", pipeline->vertex_shader_hash), made.error());
      auto velocity = std::make_shared<const Velocity>(made ? std::move(*made) : Velocity());
      std::scoped_lock lock(pipeline->mutex);
      pipeline->versions[index].velocity = std::move(velocity); }, [] { return System::Jobs::Outcome(); });
   return nullptr;
}

VkRenderPass GetRenderPass(State& state, VkFormat depth, bool clear)
{
   std::scoped_lock lock(state.passes_mutex);
   const auto [it, added] = state.render_passes.try_emplace({depth, clear});
   if (!added)
      return it->second.first;
   const VkAttachmentDescription attachments[] = {{.format = MOTION_VECTOR_FORMAT,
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
   const VkSubpassDescription subpass = {
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &color, .pDepthStencilAttachment = &depth_stencil};
   const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = uint32_t(std::size(attachments)),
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
