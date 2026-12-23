// The Witcher EE bright pass of Core's bloom pyramid, drawn at the ColorGlow brightpass (Main.cpp). The pyramid's input is the
// brightpass's t0, the fp16 scene copy "full", gamma 2.2 encoded (1 = paper white), Karis averaged. The whole chain stays
// in that encoding, as the vanilla one does: same look, at a higher resolution, without its clamp.

// clang-format off
#include "Includes/Common.hlsl"
// clang-format on

// The brightpass's own constants stay bound while the pyramid is drawn (it only owns b12 and b13): dgVoodoo's cb4, D3D9 c<N> at cb4[N].
// c2.w = T, the area's "GlowThreshold" or "ColorGlowThreshold" 0.2.
cbuffer cb4 : register(b4)
{
   float4 cb4[4];
}

// brightpass_fx: x' * saturate((Y' - T) / (1 - T)), Y' the game's 0.30/0.59/0.11 luma of the encoded color. Vanilla's ps_1_1
// output clamp is left out, so highlights above 1 keep their energy.
float3 witcher_bloom_threshold(float3 color)
{
   const float threshold = cb4[2].w;
   color = max(0.0, color);
   const float luma = dot(color, float3(0.30, 0.59, 0.11));
   return color * saturate((luma - threshold) / (1.0 - threshold));
}

#define LUMA_BLOOM_THRESHOLD_FUNCTION(color) witcher_bloom_threshold(color)

#include "Core/Luma_Bloom.hlsl"
