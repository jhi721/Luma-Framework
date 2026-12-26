#include "Handlers/Vulkan/VulkanStateHandlers.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanReadback.hpp"
#include "Trace/Vulkan/VulkanStats.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace MotionVectors = Effects::MotionVectors::Vulkan;

namespace {
// Null when the command buffer isn't followed
Vk::CommandBuffer* FindRecorded(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   return dispatch.objects ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr;
}

// The recorded state, null when the command buffer isn't followed. A dynamic state (`part` of it) is kept to be set again after a pass of Luma's:
// `make_replay` gives the Vk::Replay that does it, with copies of what the arguments point to.
template <typename MakeReplay>
Vk::CommandBuffer::State* KeepReplay(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkDynamicState dynamic, uint64_t part, MakeReplay&& make_replay)
{
   Vk::CommandBuffer* const recorded = FindRecorded(dispatch, command_buffer);
   if (!recorded)
      return nullptr;
   if (dispatch.objects->restores)
      Vk::SetDynamicState(recorded->state, dynamic, part, make_replay());
   return &recorded->state;
}

// The same with the function's arguments, for one without pointers
template <auto FUNCTION, typename... Values>
Vk::CommandBuffer::State* KeepState(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkDynamicState dynamic, uint64_t part, Values... values)
{
   return KeepReplay(dispatch, command_buffer, dynamic, part, [&] { return [=](const DeviceFunctions& functions, VkCommandBuffer cb) { (functions.*FUNCTION)(cb, values...); }; });
}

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

void EndQuery([[maybe_unused]] const DeviceDispatch& dispatch, Vk::CommandBuffer& recorded)
{
   uint32_t& active = recorded.state.in_pass ? recorded.state.queries : recorded.state.outer_queries;
   if (active == 0)
      return;
   active--;
#if DEVELOPMENT
   if (recorded.state.in_pass)
      Trace::Readback::Vulkan::ReadDeferred(dispatch, recorded);
#endif
}
} // namespace

void PreCmdPushConstants(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, uint32_t size, const void* values)
{
   RunEvent<&DeviceFunctions::CmdPushConstants>(dispatch, command_buffer, layout, stages, offset, size, values);
   if (!dispatch.objects)
      return;
#if DEVELOPMENT
   Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::PushConstants, 1);
#endif
   Vk::OnPushConstants(dispatch, command_buffer, layout, stages, offset, {static_cast<const std::byte*>(values), size});
}

void PreCmdPushConstants2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkPushConstantsInfoKHR* info)
{
   RunEvent<&DeviceFunctions::CmdPushConstants2>(dispatch, command_buffer, info);
   if (!dispatch.objects)
      return;
#if DEVELOPMENT
   Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::PushConstants, 1);
#endif
   Vk::OnPushConstants(dispatch, command_buffer, info->layout, info->stageFlags, info->offset, {static_cast<const std::byte*>(info->pValues), info->size});
}

void PreCmdSetViewport(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkViewport*& viewports)
{
   RunEvent<&DeviceFunctions::CmdSetViewport>(dispatch, command_buffer, first, count, viewports);
   Vk::CommandBuffer::State* const state = KeepReplay(dispatch, command_buffer, VK_DYNAMIC_STATE_VIEWPORT, GetPart(first, count), [&] {
      return [first, values = KeptRects(viewports, count)](const DeviceFunctions& functions, VkCommandBuffer cb) { functions.CmdSetViewport(cb, first, uint32_t(values.size()), values.data()); };
   });
   if (!state)
      return;
   SetRange(state->viewports, first, count, viewports);
   state->replaced_viewports.bound = false;
}

void PreCmdSetScissor(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkRect2D*& scissors)
{
   RunEvent<&DeviceFunctions::CmdSetScissor>(dispatch, command_buffer, first, count, scissors);
   Vk::CommandBuffer::State* const state = KeepReplay(dispatch, command_buffer, VK_DYNAMIC_STATE_SCISSOR, GetPart(first, count), [&] {
      return [first, values = KeptRects(scissors, count)](const DeviceFunctions& functions, VkCommandBuffer cb) { functions.CmdSetScissor(cb, first, uint32_t(values.size()), values.data()); };
   });
   if (!state)
      return;
   SetRange(state->scissors, first, count, scissors);
   state->replaced_scissors.bound = false;
}

void PreCmdSetViewportWithCount(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkViewport*& viewports)
{
   RunEvent<&DeviceFunctions::CmdSetViewportWithCount>(dispatch, command_buffer, count, viewports);
   Vk::CommandBuffer::State* const state = KeepReplay(dispatch, command_buffer, VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, 0, [&] {
      return [values = KeptRects(viewports, count)](const DeviceFunctions& functions, VkCommandBuffer cb) { functions.CmdSetViewportWithCount(cb, uint32_t(values.size()), values.data()); };
   });
   if (!state)
      return;
   state->viewports.assign(viewports, viewports + count);
   state->replaced_viewports.bound = false;
}

void PreCmdSetScissorWithCount(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkRect2D*& scissors)
{
   RunEvent<&DeviceFunctions::CmdSetScissorWithCount>(dispatch, command_buffer, count, scissors);
   Vk::CommandBuffer::State* const state = KeepReplay(dispatch, command_buffer, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT, 0, [&] {
      return [values = KeptRects(scissors, count)](const DeviceFunctions& functions, VkCommandBuffer cb) { functions.CmdSetScissorWithCount(cb, uint32_t(values.size()), values.data()); };
   });
   if (!state)
      return;
   state->scissors.assign(scissors, scissors + count);
   state->replaced_scissors.bound = false;
}

void PreCmdSetStencilReference(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t reference)
{
   RunEvent<&DeviceFunctions::CmdSetStencilReference>(dispatch, command_buffer, faces, reference);
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetStencilReference>(dispatch, command_buffer, VK_DYNAMIC_STATE_STENCIL_REFERENCE, faces, faces, reference))
      SetFaces(*state, faces, &VkStencilOpState::reference, reference);
}

void PreCmdSetStencilCompareMask(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t mask)
{
   RunEvent<&DeviceFunctions::CmdSetStencilCompareMask>(dispatch, command_buffer, faces, mask);
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetStencilCompareMask>(dispatch, command_buffer, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, faces, faces, mask))
      SetFaces(*state, faces, &VkStencilOpState::compareMask, mask);
}

void PreCmdSetStencilWriteMask(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t mask)
{
   RunEvent<&DeviceFunctions::CmdSetStencilWriteMask>(dispatch, command_buffer, faces, mask);
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetStencilWriteMask>(dispatch, command_buffer, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, faces, faces, mask))
      SetFaces(*state, faces, &VkStencilOpState::writeMask, mask);
}

void PreCmdSetStencilOp(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkStencilFaceFlags faces, VkStencilOp fail, VkStencilOp pass, VkStencilOp depth_fail, VkCompareOp compare)
{
   RunEvent<&DeviceFunctions::CmdSetStencilOp>(dispatch, command_buffer, faces, fail, pass, depth_fail, compare);
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetStencilOp>(dispatch, command_buffer, VK_DYNAMIC_STATE_STENCIL_OP, faces, faces, fail, pass, depth_fail, compare))
   {
      SetFaces(*state, faces, &VkStencilOpState::failOp, fail);
      SetFaces(*state, faces, &VkStencilOpState::passOp, pass);
      SetFaces(*state, faces, &VkStencilOpState::depthFailOp, depth_fail);
      SetFaces(*state, faces, &VkStencilOpState::compareOp, compare);
   }
}

void PreCmdSetStencilTestEnable(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   RunEvent<&DeviceFunctions::CmdSetStencilTestEnable>(dispatch, command_buffer, enable);
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetStencilTestEnable>(dispatch, command_buffer, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, 0, enable))
      state->fixed.depth_stencil.stencilTestEnable = enable;
}

void PreCmdSetDepthTestEnable(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   RunEvent<&DeviceFunctions::CmdSetDepthTestEnable>(dispatch, command_buffer, enable);
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetDepthTestEnable>(dispatch, command_buffer, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, 0, enable))
      state->fixed.depth_stencil.depthTestEnable = enable;
}

void PreCmdSetDepthWriteEnable(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   RunEvent<&DeviceFunctions::CmdSetDepthWriteEnable>(dispatch, command_buffer, enable);
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetDepthWriteEnable>(dispatch, command_buffer, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, 0, enable))
      state->fixed.depth_stencil.depthWriteEnable = enable;
}

void PreCmdSetDepthCompareOp(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkCompareOp compare)
{
   RunEvent<&DeviceFunctions::CmdSetDepthCompareOp>(dispatch, command_buffer, compare);
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetDepthCompareOp>(dispatch, command_buffer, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, 0, compare))
      state->fixed.depth_stencil.depthCompareOp = compare;
}

void PreCmdSetDepthBiasEnable(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetDepthBiasEnable>(dispatch, command_buffer, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, 0, enable))
      state->fixed.rasterization.depthBiasEnable = enable;
}

void PreCmdSetDepthBias(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, float constant, float clamp, float slope)
{
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetDepthBias>(dispatch, command_buffer, VK_DYNAMIC_STATE_DEPTH_BIAS, 0, constant, clamp, slope))
   {
      state->fixed.rasterization.depthBiasConstantFactor = constant;
      state->fixed.rasterization.depthBiasSlopeFactor = slope;
   }
}

void PreCmdSetDepthBias2EXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDepthBiasInfoEXT* info)
{
   Vk::CommandBuffer::State* const state = KeepReplay(dispatch, command_buffer, VK_DYNAMIC_STATE_DEPTH_BIAS, 0, [&] { return KeepDepthBias(*info); });
   if (!state)
      return;
   state->fixed.rasterization.depthBiasConstantFactor = info->depthBiasConstantFactor;
   state->fixed.rasterization.depthBiasSlopeFactor = info->depthBiasSlopeFactor;
}

void PreCmdSetLineWidth(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, float width)
{
   KeepState<&DeviceFunctions::CmdSetLineWidth>(dispatch, command_buffer, VK_DYNAMIC_STATE_LINE_WIDTH, 0, width);
}

void PreCmdSetCullMode(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkCullModeFlags mode)
{
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetCullMode>(dispatch, command_buffer, VK_DYNAMIC_STATE_CULL_MODE, 0, mode))
      state->fixed.rasterization.cullMode = mode;
}

void PreCmdSetFrontFace(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkFrontFace face)
{
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetFrontFace>(dispatch, command_buffer, VK_DYNAMIC_STATE_FRONT_FACE, 0, face))
      state->fixed.rasterization.frontFace = face;
}

void PreCmdSetPrimitiveTopology(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPrimitiveTopology topology)
{
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetPrimitiveTopology>(dispatch, command_buffer, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, 0, topology))
      state->fixed.topology = topology;
}

void PreCmdSetPolygonModeEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPolygonMode mode)
{
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetPolygonModeEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_POLYGON_MODE_EXT, 0, mode))
      state->fixed.rasterization.polygonMode = mode;
}

void PreCmdSetBlendConstants(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const float* constants)
{
   RunEvent<&DeviceFunctions::CmdSetBlendConstants>(dispatch, command_buffer, constants);
   Vk::CommandBuffer::State* const state = KeepReplay(dispatch, command_buffer, VK_DYNAMIC_STATE_BLEND_CONSTANTS, 0, [&] {
      return [values = std::array{constants[0], constants[1], constants[2], constants[3]}](const DeviceFunctions& functions, VkCommandBuffer cb) { functions.CmdSetBlendConstants(cb, values.data()); };
   });
   if (state)
      std::copy_n(constants, 4, state->blend_constants.begin());
}

void PreCmdSetColorBlendEnableEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBool32* enables)
{
   RunEvent<&DeviceFunctions::CmdSetColorBlendEnableEXT>(dispatch, command_buffer, first, count, enables);
   Vk::CommandBuffer::State* const state = KeepReplay(dispatch, command_buffer, VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT, GetPart(first, count), [&] {
      return [first, values = std::vector(enables, enables + count)](const DeviceFunctions& functions, VkCommandBuffer cb) { functions.CmdSetColorBlendEnableEXT(cb, first, uint32_t(values.size()), values.data()); };
   });
   if (state)
      SetBlend(*state, first, count, [&](Vk::BlendTarget& target, uint32_t i) { target.blendEnable = enables[i]; });
}

void PreCmdSetColorWriteMaskEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkColorComponentFlags* masks)
{
   RunEvent<&DeviceFunctions::CmdSetColorWriteMaskEXT>(dispatch, command_buffer, first, count, masks);
   Vk::CommandBuffer::State* const state = KeepReplay(dispatch, command_buffer, VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT, GetPart(first, count), [&] {
      return [first, values = std::vector(masks, masks + count)](const DeviceFunctions& functions, VkCommandBuffer cb) { functions.CmdSetColorWriteMaskEXT(cb, first, uint32_t(values.size()), values.data()); };
   });
   if (state)
      SetBlend(*state, first, count, [&](Vk::BlendTarget& target, uint32_t i) { target.colorWriteMask = masks[i]; });
}

void PreCmdSetColorBlendEquationEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkColorBlendEquationEXT* equations)
{
   RunEvent<&DeviceFunctions::CmdSetColorBlendEquationEXT>(dispatch, command_buffer, first, count, equations);
   Vk::CommandBuffer::State* const state = KeepReplay(dispatch, command_buffer, VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT, GetPart(first, count), [&] {
      return [first, values = std::vector(equations, equations + count)](const DeviceFunctions& functions, VkCommandBuffer cb) { functions.CmdSetColorBlendEquationEXT(cb, first, uint32_t(values.size()), values.data()); };
   });
   if (!state)
      return;
   SetBlend(*state, first, count, [&](Vk::BlendTarget& target, uint32_t i) {
      target.srcColorBlendFactor = equations[i].srcColorBlendFactor;
      target.dstColorBlendFactor = equations[i].dstColorBlendFactor;
      target.colorBlendOp = equations[i].colorBlendOp;
      target.srcAlphaBlendFactor = equations[i].srcAlphaBlendFactor;
      target.dstAlphaBlendFactor = equations[i].dstAlphaBlendFactor;
      target.alphaBlendOp = equations[i].alphaBlendOp;
   });
}

void PreCmdSetRasterizerDiscardEnable(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   KeepState<&DeviceFunctions::CmdSetRasterizerDiscardEnable>(dispatch, command_buffer, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, 0, enable);
}

void PreCmdSetPrimitiveRestartEnable(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   KeepState<&DeviceFunctions::CmdSetPrimitiveRestartEnable>(dispatch, command_buffer, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, 0, enable);
}

void PreCmdSetDepthBoundsTestEnable(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   KeepState<&DeviceFunctions::CmdSetDepthBoundsTestEnable>(dispatch, command_buffer, VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE, 0, enable);
}

void PreCmdSetDepthBounds(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, float min, float max)
{
   KeepState<&DeviceFunctions::CmdSetDepthBounds>(dispatch, command_buffer, VK_DYNAMIC_STATE_DEPTH_BOUNDS, 0, min, max);
}

void PreCmdSetPatchControlPointsEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count)
{
   KeepState<&DeviceFunctions::CmdSetPatchControlPointsEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_PATCH_CONTROL_POINTS_EXT, 0, count);
}

void PreCmdSetLogicOpEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkLogicOp op)
{
   KeepState<&DeviceFunctions::CmdSetLogicOpEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_LOGIC_OP_EXT, 0, op);
}

void PreCmdSetTessellationDomainOriginEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkTessellationDomainOrigin origin)
{
   KeepState<&DeviceFunctions::CmdSetTessellationDomainOriginEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_TESSELLATION_DOMAIN_ORIGIN_EXT, 0, origin);
}

void PreCmdSetDepthClampEnableEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   KeepState<&DeviceFunctions::CmdSetDepthClampEnableEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT, 0, enable);
}

void PreCmdSetRasterizationSamplesEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkSampleCountFlagBits samples)
{
   KeepState<&DeviceFunctions::CmdSetRasterizationSamplesEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_RASTERIZATION_SAMPLES_EXT, 0, samples);
}

void PreCmdSetAlphaToCoverageEnableEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   KeepState<&DeviceFunctions::CmdSetAlphaToCoverageEnableEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT, 0, enable);
}

void PreCmdSetAlphaToOneEnableEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   KeepState<&DeviceFunctions::CmdSetAlphaToOneEnableEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_ALPHA_TO_ONE_ENABLE_EXT, 0, enable);
}

void PreCmdSetLogicOpEnableEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   KeepState<&DeviceFunctions::CmdSetLogicOpEnableEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_LOGIC_OP_ENABLE_EXT, 0, enable);
}

void PreCmdSetRasterizationStreamEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t stream)
{
   KeepState<&DeviceFunctions::CmdSetRasterizationStreamEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_RASTERIZATION_STREAM_EXT, 0, stream);
}

void PreCmdSetDepthClipEnableEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   KeepState<&DeviceFunctions::CmdSetDepthClipEnableEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT, 0, enable);
}

void PreCmdSetSampleLocationsEnableEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   KeepState<&DeviceFunctions::CmdSetSampleLocationsEnableEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_ENABLE_EXT, 0, enable);
}

void PreCmdSetProvokingVertexModeEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkProvokingVertexModeEXT mode)
{
   KeepState<&DeviceFunctions::CmdSetProvokingVertexModeEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_PROVOKING_VERTEX_MODE_EXT, 0, mode);
}

void PreCmdSetLineRasterizationModeEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkLineRasterizationModeEXT mode)
{
   KeepState<&DeviceFunctions::CmdSetLineRasterizationModeEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_LINE_RASTERIZATION_MODE_EXT, 0, mode);
}

void PreCmdSetLineStippleEnableEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   KeepState<&DeviceFunctions::CmdSetLineStippleEnableEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_LINE_STIPPLE_ENABLE_EXT, 0, enable);
}

void PreCmdSetDepthClipNegativeOneToOneEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   KeepState<&DeviceFunctions::CmdSetDepthClipNegativeOneToOneEXT>(dispatch, command_buffer, VK_DYNAMIC_STATE_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE_EXT, 0, enable);
}

void PreCmdSetSampleMaskEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkSampleCountFlagBits samples, const VkSampleMask* values)
{
   KeepReplay(dispatch, command_buffer, VK_DYNAMIC_STATE_SAMPLE_MASK_EXT, 0, [&] {
      return [samples, mask = std::array{values[0], samples > 32 ? values[1] : 0u}](const DeviceFunctions& functions, VkCommandBuffer cb) { functions.CmdSetSampleMaskEXT(cb, samples, mask.data()); };
   });
}

void PreCmdSetSampleLocationsEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkSampleLocationsInfoEXT* info)
{
   KeepReplay(dispatch, command_buffer, VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT, 0, [&] {
      return [samples = info->sampleLocationsPerPixel, grid = info->sampleLocationGridSize, locations = std::vector(info->pSampleLocations, info->pSampleLocations + info->sampleLocationsCount)](
                const DeviceFunctions& functions, VkCommandBuffer cb) {
         const VkSampleLocationsInfoEXT kept = {VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT, nullptr, samples, grid, uint32_t(locations.size()), locations.data()};
         functions.CmdSetSampleLocationsEXT(cb, &kept);
      };
   });
}

void PreCmdSetVertexInputEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t binding_count, const VkVertexInputBindingDescription2EXT* bindings, uint32_t attribute_count, const VkVertexInputAttributeDescription2EXT* attributes)
{
   RunEvent<&DeviceFunctions::CmdSetVertexInputEXT>(dispatch, command_buffer, binding_count, bindings, attribute_count, attributes);
   Vk::CommandBuffer::State* const state = KeepReplay(dispatch, command_buffer, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT, 0, [&] {
      return [kept_bindings = std::vector(bindings, bindings + binding_count), kept_attributes = std::vector(attributes, attributes + attribute_count)](const DeviceFunctions& functions, VkCommandBuffer cb) {
         functions.CmdSetVertexInputEXT(cb, uint32_t(kept_bindings.size()), kept_bindings.data(), uint32_t(kept_attributes.size()), kept_attributes.data());
      };
   });
   if (!state)
      return;
   state->vertex_buffers.clear(); // It has the strides too
   state->vertex_bindings.assign(bindings, bindings + binding_count);
   state->vertex_attributes.assign(attributes, attributes + attribute_count);
}

void PreCmdBindVertexBuffers2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes, const VkDeviceSize* strides)
{
   RunEvent<&DeviceFunctions::CmdBindVertexBuffers2>(dispatch, command_buffer, first, count, buffers, offsets, sizes, strides);
   Vk::CommandBuffer* const recorded = FindRecorded(dispatch, command_buffer);
   if (!recorded)
      return;
   if (dispatch.objects->restores)
      Vk::SetVertexBuffers(recorded->state, first, {buffers, count}, offsets, sizes, strides);
   MotionVectors::OnBindVertexBuffers(dispatch, command_buffer, first, {buffers, count}, offsets, sizes, strides);
}

void PreCmdBindVertexBuffers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets)
{
   RunEvent<&DeviceFunctions::CmdBindVertexBuffers>(dispatch, command_buffer, first, count, buffers, offsets);
   Vk::CommandBuffer* const recorded = FindRecorded(dispatch, command_buffer);
   if (!recorded)
      return;
   Vk::SetVertexBuffers(recorded->state, first, {buffers, count}, offsets, nullptr, nullptr);
   MotionVectors::OnBindVertexBuffers(dispatch, command_buffer, first, {buffers, count}, offsets, nullptr, nullptr);
}

void PreCmdBindIndexBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkIndexType type)
{
   RunEvent<&DeviceFunctions::CmdBindIndexBuffer>(dispatch, command_buffer, buffer, offset, type);
   if (dispatch.objects)
      MotionVectors::OnBindIndexBuffer(dispatch, command_buffer, buffer, offset, std::nullopt, type);
}

void PreCmdBindIndexBuffer2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, VkIndexType type)
{
   RunEvent<&DeviceFunctions::CmdBindIndexBuffer2>(dispatch, command_buffer, buffer, offset, size, type);
   if (dispatch.objects)
      MotionVectors::OnBindIndexBuffer(dispatch, command_buffer, buffer, offset, size, type);
}

void PreCmdBeginQuery(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkQueryPool, uint32_t, VkQueryControlFlags)
{
   if (Vk::CommandBuffer* const recorded = FindRecorded(dispatch, command_buffer))
      BeginQuery(recorded->state);
}

void PreCmdBeginQueryIndexedEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkQueryPool, uint32_t, VkQueryControlFlags, uint32_t)
{
   if (Vk::CommandBuffer* const recorded = FindRecorded(dispatch, command_buffer))
      BeginQuery(recorded->state);
}

void PostCmdEndQuery(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkQueryPool, uint32_t)
{
   if (Vk::CommandBuffer* const recorded = FindRecorded(dispatch, command_buffer))
      EndQuery(dispatch, *recorded);
}

void PostCmdEndQueryIndexedEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkQueryPool, uint32_t, uint32_t)
{
   if (Vk::CommandBuffer* const recorded = FindRecorded(dispatch, command_buffer))
      EndQuery(dispatch, *recorded);
}

void PreCmdBeginConditionalRenderingEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkConditionalRenderingBeginInfoEXT*)
{
   Vk::CommandBuffer* const recorded = FindRecorded(dispatch, command_buffer);
   if (!recorded)
      return;
   recorded->state.conditional = true;
   recorded->state.queries += recorded->state.in_pass;
}

void PostCmdEndConditionalRenderingEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   Vk::CommandBuffer* const recorded = FindRecorded(dispatch, command_buffer);
   if (!recorded)
      return;
   recorded->state.conditional = false;
   if (recorded->state.in_pass)
      EndQuery(dispatch, *recorded);
}

void PreCmdBeginTransformFeedbackEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t, uint32_t, const VkBuffer*, const VkDeviceSize*)
{
   if (Vk::CommandBuffer* const recorded = FindRecorded(dispatch, command_buffer))
      recorded->state.queries += recorded->state.in_pass;
}

void PostCmdEndTransformFeedbackEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t, uint32_t, const VkBuffer*, const VkDeviceSize*)
{
   if (Vk::CommandBuffer* const recorded = FindRecorded(dispatch, command_buffer))
      EndQuery(dispatch, *recorded);
}

void PreCmdSetRenderingAttachmentLocations(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderingAttachmentLocationInfoKHR* info)
{
   Vk::CommandBuffer* const recorded = FindRecorded(dispatch, command_buffer);
   if (recorded && recorded->state.rendering)
      recorded->state.rendering->locations = KeepLocations(*info);
}

void PreCmdSetRenderingInputAttachmentIndices(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderingInputAttachmentIndexInfoKHR* info)
{
   Vk::CommandBuffer* const recorded = FindRecorded(dispatch, command_buffer);
   if (recorded && recorded->state.rendering)
      recorded->state.rendering->input_indices = KeepInputIndices(*info);
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
