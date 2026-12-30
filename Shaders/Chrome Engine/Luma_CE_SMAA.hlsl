// SMAA's input on the tonemap's output (main.cpp "RunPostTonemapAA", Luma_SMAA_impl.hlsl).

#include "Includes/Common.hlsl"

// The tonemap's linear output encoded with gamma 2.2 (mirrored below 0) for SMAA's edge detection; its neighborhood blend decodes it
Texture2D<float4> source : register(t0);

float4 gamma_snapshot_ps(float4 pos : SV_Position) : SV_Target
{
   const float4 color = source.Load(int3(pos.xy, 0));
   return float4(linear_to_gamma(color.rgb, GCT_MIRROR), color.a);
}
