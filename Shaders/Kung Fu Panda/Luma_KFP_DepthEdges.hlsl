// SMAA's predication signal from the scene's hardware depth (D24, the motion vector fill's view of it): each tap linearized to view
// depth, then the plane deviation edge-ness of "DepthEdges.hlsl". The depth is rescaled by 1 / A first (device depth / A is the
// infinite projection's with the same near). Adapted from the Dead Space Trilogy mod's Luma_DS_DepthEdges.hlsl.

#include "../Includes/DepthEdges.hlsl"
#include "Includes/GameCBuffers.hlsl"

cbuffer DepthEdges : register(b0)
{
   CB::DepthEdgesConstants constants;
};

#if DEPTH_MULTISAMPLED
Texture2DMS<float> depth : register(t0); // R24_UNORM_X8_TYPELESS view of the game's MSAA scene depth: sample 0
#else
Texture2D<float> depth : register(t0); // R24_UNORM_X8_TYPELESS view of the scene depth
#endif
RWTexture2D<float> uav : register(u0); // R8_UNORM predication signal (0 = on the local plane, 1 = edge)

float ViewDepth(int3 p)
{
#if DEPTH_MULTISAMPLED
   const float device_depth = depth.Load(p.xy, 0);
#else
   const float device_depth = depth.Load(p);
#endif
   return constants.near_plane * RelativeViewDepth(saturate(device_depth * constants.depth_scale), false);
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const int3 p = int3(id.xy, 0);
   const float centerZ = ViewDepth(p);
   uav[id.xy] = PlaneDeviationEdgenessMirrored(id.xy, centerZ, ViewDepth(p - int3(1, 0, 0)), ViewDepth(p + int3(1, 0, 0)), ViewDepth(p - int3(0, 1, 0)), ViewDepth(p + int3(0, 1, 0)),
                                               DepthExtractTolerance(centerZ, constants.tolerance));
}
