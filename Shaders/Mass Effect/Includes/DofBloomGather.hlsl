#ifndef LUMA_ME1_DOF_BLOOM_GATHER
#define LUMA_ME1_DOF_BLOOM_GATHER

// The per-tap body of UE3's DOFAndBloomGather, for both QualityBloom permutations (TRUE 0x56854256: 16 taps, x1/64;
// FALSE 0x28F8DB16: 4 taps, x1/16; both include a 1/4 pre-divide for the UNORM clamp). Transcribed from dgVoodoo 2.87.3
// and also included by the 2.81.3 ps_4_0 twins (0x4B65EEAE, 0xAA369C00). We replace it only to drop the vanilla bloom
// when the Luma pyramid is on.

// clang-format off
// Keep this order: the game-local "Common.hlsl" first, so "LUMA_GAME_CB_STRUCTS" is defined before "Settings.hlsl".
#include "Common.hlsl"       // game-local: LumaSettings.GameSettings.LumaBloomEnable
#include "GameBindings.hlsl" // b3/b4, the dgVoodoo masks, ApplyDgvMask, DoFBlurAmount
// clang-format on

// Only what this pass samples.
SamplerState SceneColorTextureSampler_s : register(s0);
Texture2D<float4> SceneColorTexture : register(t0); // fp16 scene color, .w is the scene depth, not alpha

// cb4 is dgVoodoo's shared constant mirror, so a row's meaning depends on the pass: row 11 is the uber grade's shadows
// lift, but here the engine's bloom scale, hence names per pass. Rows 8 and 10 match the uber pass.
#define DoFParams     PsConstants[8]  // .x focus distance, .y 1/range, .z falloff exponent
#define DoFMaxBlur    PsConstants[10] // .x max blur near, .y max blur far
#define DoFBloomScale PsConstants[11] // .x = bloom scale

// The vanilla glow gain, or 0 when the Luma pyramid owns the glow. "LumaBloomEnable" is a C++ bool read as a boolean (a
// weight would leave half the vanilla glow), and it's that glow's only switch.
static const float LumaGatherBloomScale = (LumaSettings.GameSettings.LumaBloomEnable > 0.5) ? 0.0 : DoFBloomScale.x;

// One tap: (blur * color + bloom, blur). The vanilla bright-pass lets the tap through when any channel is above 1.
float4 GatherTap(float2 uv)
{
   const float4 s = ApplyDgvMask(SceneColorTexture.Sample(SceneColorTextureSampler_s, uv), DgvMaskT0, DgvFillT0);

   const float3 bloom = any(s.xyz > 1.0) ? s.xyz * LumaGatherBloomScale : (float3)0.0;

   const float blurAmount = DoFBlurAmount(s.w, DoFParams, DoFMaxBlur); // vanilla DoF weight, per tap

   return float4(blurAmount * s.xyz + bloom, blurAmount);
}

#endif // LUMA_ME1_DOF_BLOOM_GATHER
