// SMAA's predication signal from the scene depth (D24S8, standard depth, LESS_EQUAL): the plane deviation edge-ness of
// "DepthEdges.hlsl" on 1 / (1 - device depth), the view depth over the near plane of an infinite projection. The tolerance is a
// fraction of view depth, so the unknown near plane cancels; the far plane's finite distance only bends it right before the far
// plane. Adapted from the Kung Fu Panda mod's "Luma_KFP_DepthEdges.hlsl".

#include "../Includes/DepthEdges.hlsl"
#include "Includes/GameCBuffers.hlsl"

cbuffer DepthEdges : register(b0)
{
   CB::DepthEdgesConstants constants;
};

Texture2D<float> depth : register(t0); // R24_UNORM_X8_TYPELESS view of the scene depth
RWTexture2D<float> uav : register(u0); // R8_UNORM predication signal (0 = on the local plane, 1 = edge)

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   uav[id.xy] = DepthPredicationEdgeness(depth, id.xy, false, constants.tolerance);
}
