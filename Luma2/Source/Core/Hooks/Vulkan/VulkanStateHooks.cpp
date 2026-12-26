#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <variant>
#include <vector>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Handlers/Vulkan/VulkanStateHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanUnmovedDetours.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanReadback.hpp"
#endif

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
namespace MotionVectors = Effects::MotionVectors::Vulkan;

template <typename Value>
void SetRange(std::vector<Value>& values, uint32_t first, uint32_t count, const Value* set)
{
   if (values.size() < first + count)
      values.resize(first + count);
   std::copy_n(set, count, values.begin() + first);
}

template <typename Value>
void SetFaces(Vk::CommandBuffer::State& state, VkStencilFaceFlags faces, Value VkStencilOpState::* member, Value value)
{
   if (faces & VK_STENCIL_FACE_FRONT_BIT)
      state.fixed.depth_stencil.front.*member = value;
   if (faces & VK_STENCIL_FACE_BACK_BIT)
      state.fixed.depth_stencil.back.*member = value;
}

template <typename Set>
void SetBlend(Vk::CommandBuffer::State& state, uint32_t first, uint32_t count, Set&& set)
{
   std::vector<Vk::BlendTarget>& targets = state.blend.targets;
   if (targets.size() < first + count)
      targets.resize(first + count);
   for (uint32_t i = 0; i < count; i++)
      set(targets[first + i], i);
}

// The rects of a call to run again. One, as most calls have, fits into the std::function that keeps it.
template <typename Rect>
class KeptRects
{
public:
   KeptRects(const Rect* rects, uint32_t count)
   {
      if (count == 1)
         kept = *rects;
      else
         kept = std::vector(rects, rects + count);
   }

   const Rect* data() const { return std::holds_alternative<Rect>(kept) ? std::get_if<Rect>(&kept) : std::get_if<std::vector<Rect>>(&kept)->data(); }

   size_t size() const { return std::holds_alternative<Rect>(kept) ? 1 : std::get_if<std::vector<Rect>>(&kept)->size(); }

private:
   std::variant<Rect, std::vector<Rect>> kept;
};

// The range an array's command sets
constexpr uint64_t GetPart(uint32_t first, uint32_t count)
{
   return uint64_t(first) << 32 | count;
}

// Of a temporary, which lives until the call it's passed to returns
template <typename Value>
const Value* GetAddress(const Value& value)
{
   return &value;
}

// The chains of the two have no structure yet
Vk::Replay KeepLocations(const VkRenderingAttachmentLocationInfoKHR& info)
{
   return [count = info.colorAttachmentCount, locations = info.pColorAttachmentLocations ? std::vector(info.pColorAttachmentLocations, info.pColorAttachmentLocations + info.colorAttachmentCount) : std::vector<uint32_t>()](
             const DeviceFunctions& functions, VkCommandBuffer command_buffer) {
      const VkRenderingAttachmentLocationInfoKHR kept = {
         .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO_KHR, .colorAttachmentCount = count, .pColorAttachmentLocations = locations.empty() ? nullptr : locations.data()};
      functions.CmdSetRenderingAttachmentLocations(command_buffer, &kept);
   };
}

Vk::Replay KeepInputIndices(const VkRenderingInputAttachmentIndexInfoKHR& info)
{
   const auto keep = [](const uint32_t* index) { return index ? std::optional(*index) : std::nullopt; };
   return [count = info.colorAttachmentCount, colors = info.pColorAttachmentInputIndices ? std::vector(info.pColorAttachmentInputIndices, info.pColorAttachmentInputIndices + info.colorAttachmentCount) : std::vector<uint32_t>(),
             depth = keep(info.pDepthInputAttachmentIndex), stencil = keep(info.pStencilInputAttachmentIndex)](const DeviceFunctions& functions, VkCommandBuffer command_buffer) {
      const VkRenderingInputAttachmentIndexInfoKHR kept = {.sType = VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO_KHR,
         .colorAttachmentCount = count,
         .pColorAttachmentInputIndices = colors.empty() ? nullptr : colors.data(),
         .pDepthInputAttachmentIndex = depth ? &*depth : nullptr,
         .pStencilInputAttachmentIndex = stencil ? &*stencil : nullptr};
      functions.CmdSetRenderingInputAttachmentIndices(command_buffer, &kept);
   };
}

Vk::Replay KeepDepthBias(const VkDepthBiasInfoEXT& info)
{
   const auto* representation = Utils::Vulkan::FindInChain<VkDepthBiasRepresentationInfoEXT>(info.pNext, VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT);
   return [info, representation = representation ? std::optional(*representation) : std::nullopt](const DeviceFunctions& functions, VkCommandBuffer command_buffer) {
      VkDepthBiasInfoEXT kept = info;
      kept.pNext = nullptr;
      std::optional<VkDepthBiasRepresentationInfoEXT> kept_representation = representation;
      if (kept_representation)
      {
         kept_representation->pNext = nullptr;
         kept.pNext = &*kept_representation;
      }
      functions.CmdSetDepthBias2EXT(command_buffer, &kept);
   };
}

void BeginQuery(Vk::CommandBuffer::State& state)
{
   (state.in_pass ? state.queries : state.outer_queries)++;
}

void OnEndQuery(const Context& context, VkCommandBuffer command_buffer)
{
   Vk::CommandBuffer* recorded = context.followed ? Vk::FindCommandBuffer(*context.dispatch, command_buffer) : nullptr;
   if (!recorded)
      return;
   uint32_t& active = recorded->state.in_pass ? recorded->state.queries : recorded->state.outer_queries;
   if (active == 0)
      return;
   active--;
   LUMA_TRACE(if (recorded->state.in_pass) Trace::Readback::Vulkan::ReadDeferred(*context.dispatch, *recorded);)
}

void OnEndConditional(const Context& context, VkCommandBuffer command_buffer)
{
   Vk::CommandBuffer* recorded = context.followed ? Vk::FindCommandBuffer(*context.dispatch, command_buffer) : nullptr;
   if (!recorded)
      return;
   recorded->state.conditional = false;
   if (recorded->state.in_pass)
      OnEndQuery(context, command_buffer);
}
} // namespace

void VKAPI_CALL DetourCmdSetBlendConstants(VkCommandBuffer command_buffer, const float constants[4])
{
   HandleBefore<&DeviceFunctions::CmdSetBlendConstants, &Handlers::Vulkan::PreCmdSetBlendConstants>(command_buffer, constants);
}

void VKAPI_CALL DetourCmdSetDepthTestEnable(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetDepthTestEnable, &Handlers::Vulkan::PreCmdSetDepthTestEnable>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetCullMode(VkCommandBuffer command_buffer, VkCullModeFlags mode)
{
   HandleBefore<&DeviceFunctions::CmdSetCullMode, &Handlers::Vulkan::PreCmdSetCullMode>(command_buffer, mode);
}

void VKAPI_CALL DetourCmdSetLineWidth(VkCommandBuffer command_buffer, float width)
{
   HandleBefore<&DeviceFunctions::CmdSetLineWidth, &Handlers::Vulkan::PreCmdSetLineWidth>(command_buffer, width);
}

LUMA_COMMAND_DETOUR(CmdPushConstants,
   (VkCommandBuffer command_buffer, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, uint32_t size, const void* values),
   (command_buffer, layout, stages, offset, size, values),
   LUMA_COUNT(PushConstants, 1)
      Vk::OnPushConstants(*context.dispatch, command_buffer, layout, stages, offset, {static_cast<const std::byte*>(values), size}))
LUMA_COMMAND_DETOUR(CmdPushConstants2, (VkCommandBuffer command_buffer, const VkPushConstantsInfoKHR* info), (command_buffer, info),
   LUMA_COUNT(PushConstants, 1)
      Vk::OnPushConstants(*context.dispatch, command_buffer, info->layout, info->stageFlags, info->offset, {static_cast<const std::byte*>(info->pValues), info->size}))

// One that only sets something of the recorded state, `state` in the last argument
#define LUMA_RECORD_DETOUR(name, parameters, arguments, ...) \
   LUMA_COMMAND_DETOUR(name, parameters, arguments, if (Vk::CommandBuffer* recorded = Vk::FindCommandBuffer(*context.dispatch, command_buffer)) {                             \
         Vk::CommandBuffer::State& state = recorded->state;                                                                     \
         __VA_ARGS__; })

// One that sets a dynamic state, to be run again after a pass of Luma's: `part` of it, `replayed` from what `captured` keeps
#define LUMA_STATE_DETOUR(name, dynamic, part, replayed, captured, parameters, arguments, ...) \
   LUMA_RECORD_DETOUR(name, parameters, arguments, if (context->objects->restores) Vk::SetDynamicState(state, VK_DYNAMIC_STATE_##dynamic, part, LUMA_UNWRAP captured(const DeviceFunctions& functions, VkCommandBuffer cb) { functions.name replayed; }); __VA_ARGS__)

// One that the trace doesn't show
#define LUMA_REPLAY_DETOUR(name, dynamic, type) \
   LUMA_STATE_DETOUR(name, dynamic, 0, (cb, value), ([=]), (VkCommandBuffer command_buffer, type value), (command_buffer, value), )

LUMA_STATE_DETOUR(CmdSetViewport, VIEWPORT, GetPart(first, count), (cb, first, uint32_t(values.size()), values.data()), ([ first, values = KeptRects(viewports, count) ]), (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkViewport* viewports), (command_buffer, first, count, viewports),
   SetRange(state.viewports, first, count, viewports);
   state.replaced_viewports.bound = false)
LUMA_STATE_DETOUR(CmdSetScissor, SCISSOR, GetPart(first, count), (cb, first, uint32_t(values.size()), values.data()), ([ first, values = KeptRects(scissors, count) ]), (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkRect2D* scissors), (command_buffer, first, count, scissors),
   SetRange(state.scissors, first, count, scissors);
   state.replaced_scissors.bound = false)
LUMA_STATE_DETOUR(CmdSetViewportWithCount, VIEWPORT_WITH_COUNT, 0, (cb, uint32_t(values.size()), values.data()), ([values = KeptRects(viewports, count)]), (VkCommandBuffer command_buffer, uint32_t count, const VkViewport* viewports), (command_buffer, count, viewports),
   state.viewports.assign(viewports, viewports + count);
   state.replaced_viewports.bound = false)
LUMA_STATE_DETOUR(CmdSetScissorWithCount, SCISSOR_WITH_COUNT, 0, (cb, uint32_t(values.size()), values.data()), ([values = KeptRects(scissors, count)]), (VkCommandBuffer command_buffer, uint32_t count, const VkRect2D* scissors), (command_buffer, count, scissors),
   state.scissors.assign(scissors, scissors + count);
   state.replaced_scissors.bound = false)
LUMA_STATE_DETOUR(CmdSetStencilReference, STENCIL_REFERENCE, faces, (cb, faces, reference), ([=]), (VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t reference), (command_buffer, faces, reference),
   SetFaces(state, faces, &VkStencilOpState::reference, reference))
LUMA_STATE_DETOUR(CmdSetStencilCompareMask, STENCIL_COMPARE_MASK, faces, (cb, faces, mask), ([=]), (VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t mask), (command_buffer, faces, mask),
   SetFaces(state, faces, &VkStencilOpState::compareMask, mask))
LUMA_STATE_DETOUR(CmdSetStencilWriteMask, STENCIL_WRITE_MASK, faces, (cb, faces, mask), ([=]), (VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t mask), (command_buffer, faces, mask),
   SetFaces(state, faces, &VkStencilOpState::writeMask, mask))
LUMA_STATE_DETOUR(CmdSetStencilOp, STENCIL_OP, faces, (cb, faces, fail, pass, depth_fail, compare), ([=]),
   (VkCommandBuffer command_buffer, VkStencilFaceFlags faces, VkStencilOp fail, VkStencilOp pass, VkStencilOp depth_fail, VkCompareOp compare),
   (command_buffer, faces, fail, pass, depth_fail, compare), SetFaces(state, faces, &VkStencilOpState::failOp, fail);
   SetFaces(state, faces, &VkStencilOpState::passOp, pass); SetFaces(state, faces, &VkStencilOpState::depthFailOp, depth_fail);
   SetFaces(state, faces, &VkStencilOpState::compareOp, compare))
LUMA_STATE_DETOUR(CmdSetStencilTestEnable, STENCIL_TEST_ENABLE, 0, (cb, enable), ([=]), (VkCommandBuffer command_buffer, VkBool32 enable), (command_buffer, enable), state.fixed.depth_stencil.stencilTestEnable = enable)
LUMA_STATE_DETOUR(CmdSetDepthWriteEnable, DEPTH_WRITE_ENABLE, 0, (cb, enable), ([=]), (VkCommandBuffer command_buffer, VkBool32 enable), (command_buffer, enable), state.fixed.depth_stencil.depthWriteEnable = enable)
LUMA_STATE_DETOUR(CmdSetDepthCompareOp, DEPTH_COMPARE_OP, 0, (cb, compare), ([=]), (VkCommandBuffer command_buffer, VkCompareOp compare), (command_buffer, compare), state.fixed.depth_stencil.depthCompareOp = compare)
LUMA_STATE_DETOUR(CmdSetDepthBiasEnable, DEPTH_BIAS_ENABLE, 0, (cb, enable), ([=]), (VkCommandBuffer command_buffer, VkBool32 enable), (command_buffer, enable), state.fixed.rasterization.depthBiasEnable = enable)
LUMA_STATE_DETOUR(CmdSetDepthBias, DEPTH_BIAS, 0, (cb, constant, clamp, slope), ([=]), (VkCommandBuffer command_buffer, float constant, float clamp, float slope), (command_buffer, constant, clamp, slope),
   state.fixed.rasterization.depthBiasConstantFactor = constant;
   state.fixed.rasterization.depthBiasSlopeFactor = slope)
LUMA_STATE_DETOUR(CmdSetFrontFace, FRONT_FACE, 0, (cb, face), ([=]), (VkCommandBuffer command_buffer, VkFrontFace face), (command_buffer, face), state.fixed.rasterization.frontFace = face)
LUMA_STATE_DETOUR(CmdSetPrimitiveTopology, PRIMITIVE_TOPOLOGY, 0, (cb, topology), ([=]), (VkCommandBuffer command_buffer, VkPrimitiveTopology topology), (command_buffer, topology), state.fixed.topology = topology)
LUMA_STATE_DETOUR(CmdSetPolygonModeEXT, POLYGON_MODE_EXT, 0, (cb, mode), ([=]), (VkCommandBuffer command_buffer, VkPolygonMode mode), (command_buffer, mode), state.fixed.rasterization.polygonMode = mode)
LUMA_STATE_DETOUR(CmdSetColorBlendEnableEXT, COLOR_BLEND_ENABLE_EXT, GetPart(first, count), (cb, first, uint32_t(values.size()), values.data()), ([ first, values = std::vector(enables, enables + count) ]), (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBool32* enables), (command_buffer, first, count, enables),
   SetBlend(state, first, count, [&](Vk::BlendTarget& target, uint32_t i) { target.blendEnable = enables[i]; }))
LUMA_STATE_DETOUR(CmdSetColorWriteMaskEXT, COLOR_WRITE_MASK_EXT, GetPart(first, count), (cb, first, uint32_t(values.size()), values.data()), ([ first, values = std::vector(masks, masks + count) ]), (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkColorComponentFlags* masks),
   (command_buffer, first, count, masks), SetBlend(state, first, count, [&](Vk::BlendTarget& target, uint32_t i) { target.colorWriteMask = masks[i]; }))
LUMA_STATE_DETOUR(CmdSetColorBlendEquationEXT, COLOR_BLEND_EQUATION_EXT, GetPart(first, count), (cb, first, uint32_t(values.size()), values.data()), ([ first, values = std::vector(equations, equations + count) ]), (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkColorBlendEquationEXT* equations),
   (command_buffer, first, count, equations), SetBlend(state, first, count, [&](Vk::BlendTarget& target, uint32_t i) {
      target.srcColorBlendFactor = equations[i].srcColorBlendFactor;
      target.dstColorBlendFactor = equations[i].dstColorBlendFactor;
      target.colorBlendOp = equations[i].colorBlendOp;
      target.srcAlphaBlendFactor = equations[i].srcAlphaBlendFactor;
      target.dstAlphaBlendFactor = equations[i].dstAlphaBlendFactor;
      target.alphaBlendOp = equations[i].alphaBlendOp;
   }))
LUMA_REPLAY_DETOUR(CmdSetRasterizerDiscardEnable, RASTERIZER_DISCARD_ENABLE, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetPrimitiveRestartEnable, PRIMITIVE_RESTART_ENABLE, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetDepthBoundsTestEnable, DEPTH_BOUNDS_TEST_ENABLE, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetPatchControlPointsEXT, PATCH_CONTROL_POINTS_EXT, uint32_t)
LUMA_REPLAY_DETOUR(CmdSetLogicOpEXT, LOGIC_OP_EXT, VkLogicOp)
LUMA_REPLAY_DETOUR(CmdSetTessellationDomainOriginEXT, TESSELLATION_DOMAIN_ORIGIN_EXT, VkTessellationDomainOrigin)
LUMA_REPLAY_DETOUR(CmdSetDepthClampEnableEXT, DEPTH_CLAMP_ENABLE_EXT, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetRasterizationSamplesEXT, RASTERIZATION_SAMPLES_EXT, VkSampleCountFlagBits)
LUMA_REPLAY_DETOUR(CmdSetAlphaToCoverageEnableEXT, ALPHA_TO_COVERAGE_ENABLE_EXT, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetAlphaToOneEnableEXT, ALPHA_TO_ONE_ENABLE_EXT, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetLogicOpEnableEXT, LOGIC_OP_ENABLE_EXT, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetRasterizationStreamEXT, RASTERIZATION_STREAM_EXT, uint32_t)
LUMA_REPLAY_DETOUR(CmdSetDepthClipEnableEXT, DEPTH_CLIP_ENABLE_EXT, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetSampleLocationsEnableEXT, SAMPLE_LOCATIONS_ENABLE_EXT, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetProvokingVertexModeEXT, PROVOKING_VERTEX_MODE_EXT, VkProvokingVertexModeEXT)
LUMA_REPLAY_DETOUR(CmdSetLineRasterizationModeEXT, LINE_RASTERIZATION_MODE_EXT, VkLineRasterizationModeEXT)
LUMA_REPLAY_DETOUR(CmdSetLineStippleEnableEXT, LINE_STIPPLE_ENABLE_EXT, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetDepthClipNegativeOneToOneEXT, DEPTH_CLIP_NEGATIVE_ONE_TO_ONE_EXT, VkBool32)
#undef LUMA_REPLAY_DETOUR

LUMA_STATE_DETOUR(CmdSetDepthBounds, DEPTH_BOUNDS, 0, (cb, min, max), ([=]), (VkCommandBuffer command_buffer, float min, float max), (command_buffer, min, max), )
LUMA_STATE_DETOUR(CmdSetSampleMaskEXT, SAMPLE_MASK_EXT, 0, (cb, samples, mask.data()), ([ samples, mask = std::array{values[0], samples > 32 ? values[1] : 0u} ]),
   (VkCommandBuffer command_buffer, VkSampleCountFlagBits samples, const VkSampleMask* values), (command_buffer, samples, values), )
LUMA_STATE_DETOUR(CmdSetSampleLocationsEXT, SAMPLE_LOCATIONS_EXT, 0, (cb, GetAddress(VkSampleLocationsInfoEXT{VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT, nullptr, samples, grid, uint32_t(locations.size()), locations.data()})),
   ([ samples = info->sampleLocationsPerPixel, grid = info->sampleLocationGridSize, locations = std::vector(info->pSampleLocations, info->pSampleLocations + info->sampleLocationsCount) ]),
   (VkCommandBuffer command_buffer, const VkSampleLocationsInfoEXT* info), (command_buffer, info), )
LUMA_RECORD_DETOUR(CmdSetDepthBias2EXT, (VkCommandBuffer command_buffer, const VkDepthBiasInfoEXT* info), (command_buffer, info),
   if (context->objects->restores) Vk::SetDynamicState(state, VK_DYNAMIC_STATE_DEPTH_BIAS, 0, KeepDepthBias(*info));
   state.fixed.rasterization.depthBiasConstantFactor = info->depthBiasConstantFactor;
   state.fixed.rasterization.depthBiasSlopeFactor = info->depthBiasSlopeFactor)
LUMA_STATE_DETOUR(CmdSetVertexInputEXT, VERTEX_INPUT_EXT, 0, (cb, uint32_t(kept_bindings.size()), kept_bindings.data(), uint32_t(kept_attributes.size()), kept_attributes.data()),
   ([ kept_bindings = std::vector(bindings, bindings + binding_count), kept_attributes = std::vector(attributes, attributes + attribute_count) ]),
   (VkCommandBuffer command_buffer, uint32_t binding_count, const VkVertexInputBindingDescription2EXT* bindings, uint32_t attribute_count,
      const VkVertexInputAttributeDescription2EXT* attributes),
   (command_buffer, binding_count, bindings, attribute_count, attributes), state.vertex_buffers.clear(); // It has the strides too
   state.vertex_bindings.assign(bindings, bindings + binding_count); state.vertex_attributes.assign(attributes, attributes + attribute_count))
LUMA_RECORD_DETOUR(CmdBindVertexBuffers2,
   (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes, const VkDeviceSize* strides),
   (command_buffer, first, count, buffers, offsets, sizes, strides), if (context->objects->restores) Vk::SetVertexBuffers(state, first, {buffers, count}, offsets, sizes, strides);
   MotionVectors::OnBindVertexBuffers(*context.dispatch, command_buffer, first, {buffers, count}, offsets, sizes, strides))
LUMA_RECORD_DETOUR(CmdBindVertexBuffers, (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets),
   (command_buffer, first, count, buffers, offsets), Vk::SetVertexBuffers(state, first, {buffers, count}, offsets, nullptr, nullptr);
   MotionVectors::OnBindVertexBuffers(*context.dispatch, command_buffer, first, {buffers, count}, offsets, nullptr, nullptr))
// For the events and the motion vectors
LUMA_COMMAND_DETOUR(CmdBindIndexBuffer, (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkIndexType type), (command_buffer, buffer, offset, type),
   MotionVectors::OnBindIndexBuffer(*context.dispatch, command_buffer, buffer, offset, std::nullopt, type))
LUMA_COMMAND_DETOUR(CmdBindIndexBuffer2, (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, VkIndexType type),
   (command_buffer, buffer, offset, size, type), MotionVectors::OnBindIndexBuffer(*context.dispatch, command_buffer, buffer, offset, size, type))
LUMA_RECORD_DETOUR(CmdBeginQuery, (VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query, VkQueryControlFlags flags), (command_buffer, pool, query, flags),
   BeginQuery(state))
LUMA_RECORD_DETOUR(CmdBeginQueryIndexedEXT, (VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query, VkQueryControlFlags flags, uint32_t index),
   (command_buffer, pool, query, flags, index), BeginQuery(state))
LUMA_RECORD_DETOUR(CmdBeginConditionalRenderingEXT, (VkCommandBuffer command_buffer, const VkConditionalRenderingBeginInfoEXT* info), (command_buffer, info),
   state.conditional = true;
   state.queries += state.in_pass)
LUMA_RECORD_DETOUR(CmdBeginTransformFeedbackEXT,
   (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets), (command_buffer, first, count, buffers, offsets),
   state.queries += state.in_pass)
LUMA_RECORD_DETOUR(CmdSetRenderingAttachmentLocations, (VkCommandBuffer command_buffer, const VkRenderingAttachmentLocationInfoKHR* info), (command_buffer, info),
   if (state.rendering) state.rendering->locations = KeepLocations(*info))
LUMA_RECORD_DETOUR(CmdSetRenderingInputAttachmentIndices, (VkCommandBuffer command_buffer, const VkRenderingInputAttachmentIndexInfoKHR* info), (command_buffer, info),
   if (state.rendering) state.rendering->input_indices = KeepInputIndices(*info))
#undef LUMA_STATE_DETOUR
#undef LUMA_RECORD_DETOUR

LUMA_AFTER_DETOUR(CmdEndQuery, (VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query), (command_buffer, pool, query), OnEndQuery)
LUMA_AFTER_DETOUR(CmdEndQueryIndexedEXT, (VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query, uint32_t index), (command_buffer, pool, query, index), OnEndQuery)
LUMA_AFTER_DETOUR(CmdEndConditionalRenderingEXT, (VkCommandBuffer command_buffer), (command_buffer), OnEndConditional)
LUMA_AFTER_DETOUR(CmdEndTransformFeedbackEXT,
   (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets), (command_buffer, first, count, buffers, offsets), OnEndQuery)
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
