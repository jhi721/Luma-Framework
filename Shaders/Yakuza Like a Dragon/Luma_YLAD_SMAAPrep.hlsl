// SMAA inputs for Yakuza: Like a Dragon, dispatched by main.cpp at the game's FXAA (0x1B7A922F) before "DrawSMAA()":
// - a gamma 2.2 copy of the linear scene (R11G11B10F, BT.709, before the tonemap): SMAA's thresholds assume an encoded signal
//   (SMAA-INP-1); values above 1 go through as is (SMAA-INP-6). Luma_SMAA_impl.hlsl decodes it again for the blend.
// - the predication edge-ness from the scene depth (D32S8, reversed Z): see "DepthPredicationEdgeness" in Includes/DepthEdges.hlsl.
//   Without depth main.cpp sets the predication scale to 1 (plain ULTRA), and the mask is still written (0) so it's never stale.

#include "Includes/Common.hlsl"

#include "../Includes/DepthEdges.hlsl"

// Luma_SMAA_impl.hlsl's cbuffer: predication z = relative depth tolerance (TW2's 0.02), w = 1 with depth, 0 without
cbuffer SmaaMetricsCB : register(b1)
{
   CB::SmaaMetrics smaa_metrics;
}

Texture2D<float3> scene : register(t0);
Texture2D<float> depth : register(t1);
RWTexture2D<float4> scene_gamma : register(u0);
RWTexture2D<float> edgeness : register(u1);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   if (any(id.xy >= uint2(smaa_metrics.rt_metrics.zw)))
      return;
   scene_gamma[id.xy] = float4(linear_to_gamma(scene.Load(int3(id.xy, 0)), GCT_MIRROR), 1.0);
   edgeness[id.xy] = smaa_metrics.predication.w != 0.0 ? DepthPredicationEdgeness(depth, id.xy, true, smaa_metrics.predication.z) : 0.0;
}
