// Thief: The Dark Project Remastered - DarkCC, the final scene compose onto the swapchain (KEX permutations g<gamma>_b<bloom>):
// 0xC66EFB06 copy (g0_b0, also plain "DarkCC"), 0x535C810E bloom (g0_b1), 0xEC67BBFF game gamma (g1_b0), 0x9D142AF8 both (g1_b1).
// The scene is a gamma encoded canvas (1 = paper white): fp16 after Luma's upgrade, > 1 only from additive particles.
// clang-format off
#include "Includes/Common.hlsl"
#include "Includes/DisplayMap.hlsl"
// clang-format on

Texture2D<float4> tSceneTex : register(t0);
SamplerState sampler_tSceneTex : register(s0); // Point

#if _535C810E || _9D142AF8
Texture2D<float4> tBloomTex : register(t1);    // Half resolution
SamplerState sampler_tBloomTex : register(s1); // Linear

cbuffer PostProcess_DarkBloomComposer : register(b0)
{
   float uBloomScale;
}
#endif

#if _EC67BBFF
cbuffer PostProcess_DarkColorCorrection : register(b0)
{
   float uGammaCorrection;
}
#elif _9D142AF8
cbuffer PostProcess_DarkColorCorrection : register(b1)
{
   float uGammaCorrection;
}
#endif

float4 main(float4 pos : SV_POSITION, float2 uv : OUT_TEXCOORD) : SV_TARGET
{
   float4 color = tSceneTex.Sample(sampler_tSceneTex, uv);
#if _535C810E || _9D142AF8
   color.rgb += tBloomTex.Sample(sampler_tBloomTex, uv).rgb * uBloomScale;
#endif
#if _EC67BBFF || _9D142AF8
   // The game's brightness slider, on the canvas (vanilla: pow without the sign, values were >= 0)
   color.rgb = sign(color.rgb) * pow(abs(color.rgb), uGammaCorrection);
#endif
   color.rgb = DisplayMapCanvas(color.rgb, uv);
   return color;
}
