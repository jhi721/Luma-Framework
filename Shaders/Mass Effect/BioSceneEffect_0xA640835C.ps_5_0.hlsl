// Mass Effect (2007) BioSceneEffect material (Render_Style), the scene's FX pass before the uber: radial vignette, a blue
// lift, highlight desaturation and the material's tint. Transcribed from dgVoodoo 2.87.3 and also included by the 2.81.3
// ps_4_0 twin (0x79B4213D). We replace it only to scale the vignette ("VignetteIntensity").

// clang-format off
// Keep this order: the game-local "Common.hlsl" first, so "LUMA_GAME_CB_STRUCTS" is defined before "Settings.hlsl".
#include "Includes/Common.hlsl"       // LumaSettings.GameSettings.VignetteIntensity
#include "Includes/GameBindings.hlsl" // b3/b4, the dgVoodoo masks, ApplyDgvMask
// clang-format on

SamplerState SceneColorTextureSampler_s : register(s0);
Texture2D<float4> SceneColorTexture : register(t0); // fp16 scene color

#define SceneUVTransform PsConstants[9]  // NDC to UV: .xy scale, .wz offset
#define MaterialTint     PsConstants[10] // .xyz, mixed in at 0.2
#define MaterialOffset   PsConstants[8]  // .xyz, added last

// All 13 interpolators declared in order, as linkage is by register (see "Luma_ME1_Tonemap.hlsl"). v5.xy is the
// viewport UV, v10 the clip position.
void main(DGV_MAIN_SIGNATURE)
{
   const float2 offset = (v5.xy - 0.5) * float2(0.832050, 0.554700);
   const float distanceSquared = dot(offset, offset);
   // The original's NaN guard is dropped: 1 - d^3 stays in [0.875, 1].
   const float vignette = pow(abs(1.0 - sqrt(distanceSquared) * distanceSquared), 20.0);
   const float scaledVignette = lerp(1.0, vignette, LumaSettings.GameSettings.VignetteIntensity);

   const float2 uv = (v10.xy / v10.w) * SceneUVTransform.xy + SceneUVTransform.wz;
   const float3 scene = ApplyDgvMask(SceneColorTexture.Sample(SceneColorTextureSampler_s, uv), DgvMaskT0, DgvFillT0).rgb;

   const float3 lit = (scaledVignette + float3(0.010363, 0.000006, 0.163092)) * scene;
   float3 graded = lit * float3(1.471244, 1.470001, 1.489571);
   // Halves the saturation where the input scene's channel average is above 1.1 (weights as in the original).
   if (dot(scene, 0.333) > 1.1)
   {
      graded = lerp(graded, dot(graded, float3(0.3, 0.59, 0.11)), 0.5);
   }
   const float3 desaturated = lerp(graded, dot(graded, float3(0.3, 0.59, 0.11)), 0.4);
   const float3 tinted = lerp(graded, MaterialTint.xyz * desaturated, 0.2);
   // Alpha carries the clip w (the linear view depth) on, as the scene alpha is the depth the later passes read.
   o0 = float4(tinted + MaterialOffset.xyz, v10.w);
}
