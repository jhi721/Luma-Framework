// Yakuza: Like a Dragon - ps_particle_glare: the four glow levels, added onto the canvas (SRC_ALPHA / ONE).
// clang-format off
// "Common.hlsl" first: it defines the game's settings struct
#include "Includes/Common.hlsl"
#include "Includes/Canvas.hlsl"
// clang-format on

Texture2D<float4> Level0Texture : register(t0);
Texture2D<float4> Level1Texture : register(t1);
Texture2D<float4> Level2Texture : register(t2);
Texture2D<float4> Level3Texture : register(t3);
SamplerState Level0Sampler : register(s0);
SamplerState Level1Sampler : register(s1);
SamplerState Level2Sampler : register(s2);
SamplerState Level3Sampler : register(s3);

void main(float2 v0 : TEXCOORD0, out float4 o0 : SV_Target0)
{
   const float3 glow = 0.25 * (Level0Texture.Sample(Level0Sampler, v0).rgb + Level1Texture.Sample(Level1Sampler, v0).rgb + Level2Texture.Sample(Level2Sampler, v0).rgb + Level3Texture.Sample(Level3Sampler, v0).rgb);
   // The vanilla UNORM target clamped it before the blend. It's part of the scene, so it follows the game paper white.
   o0 = float4(saturate(glow) * pow(GetCanvasPreScale(), 1.0 / DefaultGamma), 1.0);
}
