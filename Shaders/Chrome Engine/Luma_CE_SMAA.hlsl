// SMAA's inputs on the tonemap's output (main.cpp "RunPostTonemapAA", Luma_SMAA_impl.hlsl).

#include "../Includes/DepthEdges.hlsl"
#include "Includes/Common.hlsl"

// The predication signal from the game's reversed Z scene depth (ZBUFFER, D32_FLOAT_S8X24, read as R32_FLOAT_X8X24), the camera motion
// pass' t0. Method and the SMAA_PREDICATION_THRESHOLD 0.5 contract: see "PlaneDeviationEdgeness" and "RelativeViewDepth" in
// Includes/DepthEdges.hlsl.
Texture2D<float> depth : register(t0);
RWTexture2D<float> edgeness : register(u0);

[numthreads(8, 8, 1)] void predication_cs(uint3 id : SV_DispatchThreadID) {
   edgeness[id.xy] = DepthPredicationEdgeness(depth, id.xy, true);
}

// The tonemap's linear output encoded with gamma 2.2 (mirrored below 0) for SMAA's edge detection; its neighborhood blend decodes it
Texture2D<float4> source : register(t0);

float4 gamma_snapshot_ps(float4 pos : SV_Position) : SV_Target
{
   const float4 color = source.Load(int3(pos.xy, 0));
   return float4(linear_to_gamma(color.rgb, GCT_MIRROR), color.a);
}
