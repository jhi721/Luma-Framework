// Mirror's Edge - DOFAndBloomGather, 4 taps (dgVoodoo 2.87.5 -> ps_5_0 0x2BE8B514, 2.81.3 -> ps_4_0 0x587465D1) and its Max Samples
// permutation, 16 taps, the one in game (0xB977A1C4, 0x69A1F64A). Scene (alpha = linear depth) -> the R16G16B16A16 UNORM filter
// target, stored / MAX_SCENE_COLOR (4): rgb = unfocused weight * mean color + bloom, a = unfocused weight. The blend divides rgb by
// (a + its own unfocused weight), which mixes the DoF color into the bloom, so Bloom Intensity scales the bloom term here.
// clang-format off
#include "Includes/Common.hlsl"
#include "Includes/GameBindings.hlsl" // DgvConstants, PsConstants, DgVoodoo.hlsl
// clang-format on

#if _B977A1C4 || _69A1F64A
#define TAPS 16
#else
#define TAPS 4
#endif

Texture2D<float4> SceneColorTexture : register(t0);
SamplerState SceneColorSampler : register(s0);

#define PackedParameters PsConstants[8]  // .x focus distance, .y inverse focus radius, .z focus exponent
#define MinMaxBlurClamp  PsConstants[10] // .x max near blur, .y max far blur (both 0 by default: no DoF)
#define BloomScale       PsConstants[11] // .x

void main(DGV_MAIN_SIGNATURE)
{
   const float2 uvs[16] = {v5.xy, v5.wz, v6.xy, v6.wz, v7.xy, v7.wz, v8.xy, v8.wz, v9.xy, v9.wz, v10.xy, v10.wz, v11.xy, v11.wz, v12.xy, v12.wz};
   float4 colorSum = 0.0;
   float3 bloomSum = 0.0;
   [unroll] for (int i = 0; i < TAPS; i++)
   {
      const float4 color = ApplyDgvMask(SceneColorTexture.Sample(SceneColorSampler, uvs[i]), DgvConstants[44], DgvConstants[45]);
      colorSum += color;
      // A tap blooms whole when any channel is above 1, the sky (depth > 60000) never
      bloomSum += any(color.rgb > 1.0) ? (color.rgb * saturate(60000.0 - color.a)) : 0.0;
   }
   const float4 meanColor = colorSum / TAPS;
   const float3 bloom = bloomSum * (BloomScale.x / TAPS) * LumaSettings.GameSettings.BloomIntensity;

   const float focusOffset = meanColor.a - PackedParameters.x;
   const float maxBlur = (focusOffset >= 0.0) ? MinMaxBlurClamp.y : MinMaxBlurClamp.x;
   const float unfocused = min(exp2(PackedParameters.z * log2(max(saturate(abs(focusOffset) * PackedParameters.y), 0.0001))), maxBlur);

   o0 = float4(unfocused * meanColor.rgb + bloom, unfocused) / 4.0;
}
