// Mass Effect 2 (2010) UE3 DOFAndBloomGather. Replaced only to switch the game's own bloom off at its source when the
// Luma pyramid replaces it.
// QualityBloom=TRUE takes sixteen taps (0x565795ED, 2.81.3 0xE5D70519), QualityBloom=FALSE four (0x3BEE36AD, 0xD4C3E9E1).
#if _565795ED || _E5D70519
#define GATHER_TAP_COUNT 16
#else
#define GATHER_TAP_COUNT 4
#endif

// clang-format off
// The order matters, so don't sort: the game-local "Common.hlsl" goes first, or GameSettings resolves to the empty dummy.
#include "Includes/Common.hlsl"       // game-local: LumaSettings.GameSettings.LumaBloomEnable
#include "Includes/GameBindings.hlsl" // b3/b4, the dgVoodoo masks, ApplyDgvMask, PowUE3
// clang-format on

// Only what this pass samples.
SamplerState SceneColorTextureSampler_s : register(s0);
Texture2D<float4> SceneColorTexture : register(t0); // fp16 scene color; .w carries scene depth, not alpha

// cb4 is dgVoodoo's shared mirror, so a row means different things per pass: row 11 is the grade's shadows lift on
// the uber but the engine's bloom scale here. Named per pass on purpose; rows 8 and 10 match the uber.
#define DoFParams     PsConstants[8]  // .x focus distance, .y 1/range, .z falloff exponent
#define DoFMaxBlur    PsConstants[10] // .x max blur near, .y max blur far
#define DoFBloomScale PsConstants[11] // .x = bloom scale

// The vanilla glow's gain, or zero when the Luma pyramid owns the glow. Read as a boolean: a weight would leave half
// the glow here, and this is the glow's only switch. Uniform, so it folds in once instead of per tap.
//
// Vanilla's glow stays once an uber has drawn this frame. "main.cpp" binds the Luma pyramid only at the frame's first
// uber, so a gather that runs after it, for a second view, gets no Luma glow downstream and zeroing here would drop
// that view's bloom. Such a view is probably BioUIWorld's 3D UI preview, whose own "UIWorld_PostProcess" chain is a
// filmic uber alone (inferred from the packages, not captured).
static const float LumaGatherBloomScale = (LumaSettings.GameSettings.LumaBloomEnable > 0.5 && LumaData.GameData.UberRanThisFrame <= 0.5) ? 0.0 : DoFBloomScale.x;

// One tap: the raw sample accumulates for the average (depth included, in .w), the bright pass accumulates
// separately. Vanilla bright-pass: the tap passes through whole when any channel is above 1.0.
void GatherTap(float2 uv, inout float4 sceneSum, inout float3 bloomSum)
{
   const float4 s = ApplyDgvMask(SceneColorTexture.Sample(SceneColorTextureSampler_s, uv), DgvMaskT0, DgvFillT0);
   sceneSum += s;
   bloomSum += any(s.xyz > 1.0) ? s.xyz : (float3)0.0;
}

// The tail, identical in both perms apart from invN: one DoF weight from the average depth, the bloom as a separate
// summand, then the 1/4 pre-divide. The uber reads this alpha back as "blurred.w * 4.0", the same blur weight.
float4 GatherTail(float4 sceneSum, float3 bloomSum, float invN)
{
   const float4 avg = sceneSum * invN;

   // Vanilla DoF weight. "ME2_DoFSceneWeight" in "Luma_ME2_Tonemap.hlsl" computes the same thing, and the two are
   // deliberately not shared: they transcribe two different vanilla shaders, and this one takes the average depth of
   // the taps rather than the pixel's own.
   const float signedDistance = avg.w - DoFParams.x;
   const float normalizedDistance = saturate(abs(signedDistance) * DoFParams.y);
   const float maxBlur = (signedDistance >= 0.0) ? DoFMaxBlur.y : DoFMaxBlur.x;
   // The original floors the pow's base at 1e-4 before its log; passed explicitly so PowUE3's own 1e-30 floor never
   // engages and the transcription stays exact.
   const float blurAmount = min(PowUE3(max(normalizedDistance, 1e-4).xxx, DoFParams.zzz).x, maxBlur);

   const float3 bloom = bloomSum * LumaGatherBloomScale * invN;
   return float4(blurAmount * avg.xyz + bloom, blurAmount) * 0.25;
}

// Tap pairs are (vN.xy, vN.wz) for N = 5..12 (16 taps) or 5..6 (4 taps); note the swapped second pair.
void main(DGV_MAIN_SIGNATURE)
{
   float4 sceneSum = (float4)0.0;
   float3 bloomSum = (float3)0.0;
   GatherTap(v5.xy, sceneSum, bloomSum);
   GatherTap(v5.wz, sceneSum, bloomSum);
   GatherTap(v6.xy, sceneSum, bloomSum);
   GatherTap(v6.wz, sceneSum, bloomSum);
#if GATHER_TAP_COUNT == 16
   GatherTap(v7.xy, sceneSum, bloomSum);
   GatherTap(v7.wz, sceneSum, bloomSum);
   GatherTap(v8.xy, sceneSum, bloomSum);
   GatherTap(v8.wz, sceneSum, bloomSum);
   GatherTap(v9.xy, sceneSum, bloomSum);
   GatherTap(v9.wz, sceneSum, bloomSum);
   GatherTap(v10.xy, sceneSum, bloomSum);
   GatherTap(v10.wz, sceneSum, bloomSum);
   GatherTap(v11.xy, sceneSum, bloomSum);
   GatherTap(v11.wz, sceneSum, bloomSum);
   GatherTap(v12.xy, sceneSum, bloomSum);
   GatherTap(v12.wz, sceneSum, bloomSum);
#endif
   o0 = GatherTail(sceneSum, bloomSum, 1.0 / GATHER_TAP_COUNT);
}
