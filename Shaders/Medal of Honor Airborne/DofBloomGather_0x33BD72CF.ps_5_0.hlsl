// Medal of Honor: Airborne UE3 DOFAndBloomGather (VS 0xE3D90B67). Replaced to switch the game's bloom off at its source
// when the Luma bloom pyramid replaces it, and under DLSS/FSR to take the DoF amount from a per pixel history instead of
// the jittered depth (see "DoFAmountHistory").
//
// Why this pass and not the grade: this shader writes one quarter res target that sums the depth of field blur and the
// bloom into .xyz, with the DoF weight in .w:
//    o0.xyz = (blurAmount * avgOfFourTaps + bloom * 0.25) * 0.25,   o0.w = blurAmount * 0.25
// Nothing downstream can drop the bloom without the DoF, and scaling that sum in the grade would dim the defocus color
// too. Here the bloom is still a separate summand, so removing it leaves the DoF math untouched, bit for bit.
//
// The rest is transcribed from the original disassembly. Two details of the vanilla bright-pass stay as they are,
// because with Luma bloom off this pass must stay vanilla:
//  - it keeps the whole tap when any channel exceeds 1, not the excess over the threshold;
//  - only the first two of the four taps feed it, while all four feed the DoF average.

// clang-format off
#include "Includes/Common.hlsl"       // first (see its header): LumaSettings.GameSettings.LumaBloomEnable
#include "Includes/GameBindings.hlsl" // b3/b4, the dgVoodoo masks, ApplyDgvMask, DoFBlurAmount
// clang-format on

SamplerState SceneColorTextureSampler_s : register(s0);
Texture2D<float4> SceneColorTexture : register(t0); // fp16 scene color, alpha = linear scene depth
// DLSS/FSR only: every scene pixel's DoF amount accumulated over frames ("Luma_MOHA_DOFHistory.hlsl")
Texture2D<float> DoFAmountHistory : register(t1);

// Row meanings are per pass (see "GameBindings.hlsl"): row 10 is the grade's shadows lift, but here the engine's bloom
// scale (measured 1).
#define DoFBloomScale PsConstants[10] // .x = bloom scale
#define DoFParams     PsConstants[8]  // .x focus distance, .y 1/range, .z falloff exponent
#define DoFMaxBlur    PsConstants[9]  // .x max blur near, .y max blur far

// Vanilla bright-pass: pass the tap through when any channel is above 1.0, otherwise zero.
float3 BrightPassUE3(float3 c)
{
   const bool3 above = c > 1.0;
   return any(above) ? c : (float3)0.0;
}

// The four tap positions are (v5.xy, v6.xy, v5.wz, v6.wz), note the swapped second pair.
void main(DGV_MAIN_SIGNATURE)
{
   const float4 s0 = ApplyDgvMask(SceneColorTexture.Sample(SceneColorTextureSampler_s, v5.xy), DgvMaskT0, DgvFillT0);
   const float4 s1 = ApplyDgvMask(SceneColorTexture.Sample(SceneColorTextureSampler_s, v6.xy), DgvMaskT0, DgvFillT0);
   const float4 s2 = ApplyDgvMask(SceneColorTexture.Sample(SceneColorTextureSampler_s, v5.wz), DgvMaskT0, DgvFillT0);
   const float4 s3 = ApplyDgvMask(SceneColorTexture.Sample(SceneColorTextureSampler_s, v6.wz), DgvMaskT0, DgvFillT0);

   // The bloom, from the first two taps only, at 2x and the engine's bloom scale (cb4[10].x)
   float3 bloom = (BrightPassUE3(s0.xyz) + BrightPassUE3(s1.xyz)) * 2.0 * DoFBloomScale.x;
   // LumaBloomEnable leaves the glow to the Luma pyramid and this buffer to the defocus. It's read as a bool, as in the
   // tonemap: a C++ bool feeds it, and a weight would leave half the vanilla glow here. It's the vanilla glow's only
   // switch, BloomIntensity can't reach it.
   if (LumaSettings.GameSettings.LumaBloomEnable > 0.5)
      bloom = 0.0;

   // The depth of field, from all four taps, whose alpha is the scene depth
   const float4 sum = s0 + s1 + s2 + s3;
   float blurAmount = DoFBlurAmount(sum.w * 0.25, DoFParams, DoFMaxBlur);
   // Under DLSS/FSR the depth is jittered and the amount of its mean flips at silhouettes every frame, so we take the mean
   // of the taps' accumulated per pixel amounts, which follow the covered area instead. The history is sized like the
   // scene, otherwise the slot is empty or holds dgVoodoo's 1x1 placeholder for an unused slot.
   uint2 historySize, sceneSize;
   DoFAmountHistory.GetDimensions(historySize.x, historySize.y);
   SceneColorTexture.GetDimensions(sceneSize.x, sceneSize.y);
   if (all(historySize == sceneSize))
   {
      blurAmount = (DoFAmountHistory.Sample(SceneColorTextureSampler_s, v5.xy) + DoFAmountHistory.Sample(SceneColorTextureSampler_s, v6.xy) +
                    DoFAmountHistory.Sample(SceneColorTextureSampler_s, v5.wz) + DoFAmountHistory.Sample(SceneColorTextureSampler_s, v6.wz)) *
                   0.25;
   }

   // The grade multiplies this back by 4, hence the trailing 0.25: the engine stores it divided so it fits an 8 bit
   // range, and the fp16 upgrade lifted that ceiling but not the scale.
   o0 = float4((blurAmount * sum.xyz * 0.25 + bloom * 0.25) * 0.25, blurAmount * 0.25);
}
