#include "Trace/Vulkan/VulkanStates.hpp"

#if DEVELOPMENT
#include "Trace/StateNames.hpp"

namespace Luma {
namespace Trace {
namespace Vulkan {
namespace {
// D3D12_FILTER, D3D12_BLEND... numbers: StateNames takes those. Comparisons, stencil and blend operations and cull modes are Vulkan's
// plus 1.
uint32_t GetD3DBlend(VkBlendFactor factor)
{
   switch (factor)
   {
   case VK_BLEND_FACTOR_ZERO: return 1;
   case VK_BLEND_FACTOR_ONE: return 2;
   case VK_BLEND_FACTOR_SRC_COLOR: return 3;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return 4;
   case VK_BLEND_FACTOR_SRC_ALPHA: return 5;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA: return 6;
   case VK_BLEND_FACTOR_DST_ALPHA: return 7;
   case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return 8;
   case VK_BLEND_FACTOR_DST_COLOR: return 9;
   case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return 10;
   case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE: return 11;
   case VK_BLEND_FACTOR_CONSTANT_COLOR:
   case VK_BLEND_FACTOR_CONSTANT_ALPHA: return 14;
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR:
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA: return 15;
   case VK_BLEND_FACTOR_SRC1_COLOR: return 16;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR: return 17;
   case VK_BLEND_FACTOR_SRC1_ALPHA: return 18;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA: return 19;
   default: return 0;
   }
}

// As StateNames::DescribeBlend's
struct Blend
{
   bool BlendEnable;
   uint32_t SrcBlend, BlendOp, DestBlend, SrcBlendAlpha, BlendOpAlpha, DestBlendAlpha;
};

struct StencilFace
{
   uint32_t StencilFunc, StencilFailOp, StencilDepthFailOp, StencilPassOp;
};

StencilFace GetStencilFace(const VkStencilOpState& state)
{
   return {uint32_t(state.compareOp) + 1, uint32_t(state.failOp) + 1, uint32_t(state.depthFailOp) + 1, uint32_t(state.passOp) + 1};
}
} // namespace

uint32_t GetTopology(const FixedState& state)
{
   switch (state.topology)
   {
   case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: return 1;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST: return 2;
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: return 3;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST: return 4;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP: return 5;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN: return 6;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY: return 10;
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: return 11;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY: return 12;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY: return 13;
   case VK_PRIMITIVE_TOPOLOGY_PATCH_LIST: return 32 + state.control_points;
   default: return 0;
   }
}

Capture::Rasterizer DescribeRasterizer(const FixedState& state)
{
   const VkPipelineRasterizationStateCreateInfo& info = state.rasterization;
   return {
      .state_bound = info.sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .cull = info.cullMode == VK_CULL_MODE_FRONT_AND_BACK ? "FRONT_AND_BACK" : StateNames::GetCullName(info.cullMode + 1),
      .fill = StateNames::GetFillName(info.polygonMode == VK_POLYGON_MODE_FILL ? 3 : 2),
      .front_ccw = info.frontFace == VK_FRONT_FACE_COUNTER_CLOCKWISE,
      .depth_bias = info.depthBiasEnable ? int32_t(info.depthBiasConstantFactor) : 0,
      .slope_scaled_depth_bias = info.depthBiasEnable ? info.depthBiasSlopeFactor : 0.f,
      .depth_clip = !info.depthClampEnable,
      .scissor_enable = true,
   };
}

Capture::DepthStencil DescribeDepthStencil(const FixedState& state)
{
   const VkPipelineDepthStencilStateCreateInfo& info = state.depth_stencil;
   return {
      .state_bound = info.sType == VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
      .depth_enable = info.depthTestEnable != VK_FALSE,
      .depth_write = info.depthTestEnable != VK_FALSE && info.depthWriteEnable != VK_FALSE,
      .depth_func = StateNames::GetComparisonName(uint32_t(info.depthCompareOp) + 1),
      .stencil_enable = info.stencilTestEnable != VK_FALSE,
      .stencil_ref = info.front.reference,
      .read_mask = info.front.compareMask,
      .write_mask = info.front.writeMask,
      .front = StateNames::DescribeStencilFace(GetStencilFace(info.front)),
      .back = StateNames::DescribeStencilFace(GetStencilFace(info.back)),
   };
}

std::string DescribeBlend(const BlendTarget& target)
{
   return StateNames::DescribeBlend(Blend{target.blendEnable != VK_FALSE, GetD3DBlend(target.srcColorBlendFactor), uint32_t(target.colorBlendOp) + 1,
      GetD3DBlend(target.dstColorBlendFactor), GetD3DBlend(target.srcAlphaBlendFactor), uint32_t(target.alphaBlendOp) + 1, GetD3DBlend(target.dstAlphaBlendFactor)});
}

} // namespace Vulkan
} // namespace Trace
} // namespace Luma
#endif
