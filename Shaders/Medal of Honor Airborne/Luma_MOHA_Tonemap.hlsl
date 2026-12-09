// Medal of Honor: Airborne HDR tonemap, shared by both final color passes ("UberPost_0xB9548800" with DoF on,
// "GammaCorrection_0x52B868E0" with it off). It reconstructs the game's scene mix and keeps its clamped grade as the SDR
// reference. On HDR displays it runs the same grade with its upper saturate()s as max(0) through "GammaCanvasDisplayMap"
// (the MacLeod-Boynton hue emulation, then the C-infinity rolloff). The output is gamma space (POST_PROCESS_SPACE_TYPE 0,
// 1 = paper white), as the HUD blends onto this canvas.

// clang-format off
#include "Includes/Common.hlsl"             // first (see its header): LumaGameSettings (grade sliders) before the LumaSettings cbuffer
#include "../Includes/Color.hlsl"
#include "../Includes/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap
// clang-format on

#include "Includes/GameBindings.hlsl" // b3/b4, the dgVoodoo masks, ApplyDgvMask, PowUE3

// 1 is HDR: the extended native grade, the MacLeod-Boynton hue emulation and the C-infinity display map (the default, for
// HDR displays). 0 is the vanilla clamped SDR reference.
#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

// UE3 UberPostProcess grade constants, at the register indices the disassembly reads them from.
#define DoFParams                 PsConstants[8]  // .x focus distance, .y 1/range, .z falloff exponent
#define DoFMaxBlur                PsConstants[9]  // .x max blur near, .y max blur far
#define SceneShadowsAndDesat      PsConstants[10] // .xyz shadows lift (subtracted), .w saturation weight
#define SceneInverseHighLights    PsConstants[11] // .xyz scene scale
#define SceneMidTones             PsConstants[12] // .xyz grade gamma
#define SceneLuminanceWeights     PsConstants[13] // .xyz desaturation luminance weights
#define GammaColorScaleAndInverse PsConstants[14] // .xyz output scale, .w output (inverse) gamma
#define GammaOverlayColor         PsConstants[15] // .xyz tint offset

SamplerState SceneColorTextureSampler_s : register(s0);
SamplerState BlurredImageSampler_s : register(s1);
Texture2D<float4> SceneColorTexture : register(t0); // fp16 scene color, alpha = linear scene depth
Texture2D<float4> BlurredImage : register(t1);      // quarter-res DoF/bloom blur, stored pre-divided by 4 (scaled back x4 below)

// The Luma bloom pyramid's mip 0 ("Luma_Bloom_impl.hlsl", Core's "DrawBloom"): half res linear fp16, bound by main.cpp
// before this draw at "kLumaBloomSlot". It replaces the game's bloom, so nothing glows twice.
Texture2D<float4> LumaBloomTexture : register(t6);

// Added in scene-referred linear light, before the exposure, the grade and the display map, so the glow is tonemapped
// with the scene. The source is half res, so one bilinear tap.
float3 ApplyLumaBloom(float3 untonemapped, float2 sceneUV)
{
   if (LumaSettings.GameSettings.LumaBloomEnable <= 0.5)
      return untonemapped;
   const float3 bloom = LumaBloomTexture.SampleLevel(SceneColorTextureSampler_s, sceneUV, 0.0).rgb;
   return untonemapped + max(0.0, bloom) * LumaSettings.GameSettings.BloomIntensity;
}

// The game's grade, as in the disassembly. "clampSDR" true is vanilla's saturate() path, false only clamps negatives
// (max(0)), keeping the highlights' channel ratios instead of a per-channel hue shift. "outputScale" is normally
// GammaColorScaleAndInverse.xyz; the HDR path passes 1 and applies the real scale afterwards.
// A bool rather than a clamp ceiling: both call sites pass a literal, so fxc folds the dead branch, while
// clamp(c, 0, FLT_MAX) would keep two extra min() per pixel in the HDR path.
float3 GradeUE3(float3 scene, bool clampSDR, float3 outputScale)
{
   return UE3Grade(scene, clampSDR, outputScale, SceneShadowsAndDesat, SceneInverseHighLights.xyz, SceneMidTones.xyz, SceneLuminanceWeights.xyz, GammaOverlayColor.xyz, GammaColorScaleAndInverse.w);
}

// The back half both replaced passes share: the extended grade, the MacLeod-Boynton hue emulation, the user's contrast and
// saturation, the C-infinity display map, the engine fade, paper white, the encode and the sanitize.
//
// Both grades are gamma space outputs of the pass's grade over the same scene:
//   "sdrVanillaGamma" is the original's output, clamped and with the fade (the TONEMAP_TYPE 0 output);
//   "extendedGradeGamma" is the same grade with its two upper saturate()s as max(0) and without the fade: vanilla below
//   the clip and its analytic continuation above it, the HDR signal.
//
// "fadeScale" and "overlay" carry the engine fade the extended grade lacks, applied here after the display map
// (UberPostProcessBlend scales, GammaCorrection lerps toward a color). fadeScale 1 and overlay.w 0 disable them.
float3 FinishMOHA(float3 sdrVanillaGamma, float3 extendedGradeGamma, float3 fadeScale, float4 overlay, float2 sceneUV)
{
   float3 outColor;
#if TONEMAP_TYPE >= 1
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      const float3 extendedLinear = gamma_to_linear(extendedGradeGamma);

      // The vanilla clip's hue turn, then the rolloff to the peak (see "GammaCanvasDisplayMap")
      float3 hdr = GammaCanvasDisplayMap(extendedLinear, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.HighlightsDesaturation);

      // The engine fade goes last, in linear: the display map's contrast pivots on mid gray, so a fade before it would
      // never reach black. Both are no-ops at rest.
      hdr *= fadeScale;
      outColor = lerp(hdr, overlay.xyz, overlay.w); // linear, 1.0 = paper white
   }
   else
#endif
   {
      // The vanilla reference, also on SDR displays
      outColor = gamma_to_linear(sdrVanillaGamma);
   }

   outColor *= GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true);
   outColor = max(0.0, outColor); // negatives would turn into NaN in linear_to_gamma below
#if POST_PROCESS_SPACE_TYPE == 0
   // Gamma space, so the game's HUD blends as in vanilla. The composition decodes it and applies paper white.
   outColor = linear_to_gamma(outColor);
   // Anti-banding dither, one step of the output quantizer: the 8 bit code in SDR, the 10 bit BT.2020 PQ code in HDR.
#if TONEMAP_TYPE >= 1
   if (LumaSettings.GameSettings.Dithering > 0.5)
   {
      ApplyOutputDithering(outColor, sceneUV, true, LumaSettings.DisplayMode != 0, LumaSettings.UIPaperWhiteNits);
   }
#endif
#endif
   // Sanitize last: the extended grade, the hue emulation, the encode and the dither can each emit NaN, which reads back
   // black from a unorm target. This also covers cb4[15] (-nan(ind) on a load fade), which vanilla's saturate flushes to 0.
   outColor = IsNaN_Strict(outColor) ? 0.0 : outColor; // explicit exponent/mantissa bit test
   outColor = max(0.0, outColor);

   return outColor;
}

// The DoF-on final pass. "sceneUV" is TEXCOORD1 (t0) and "blurUV" TEXCOORD0 (t1): the original samples t0 with v6 and t1
// with v5. Returns the canvas value (gamma space when POST_PROCESS_SPACE_TYPE is 0).
float3 RunMOHATonemap(float2 blurUV, float2 sceneUV)
{
   // The scene mix as in vanilla: a depth driven DoF weight, the DoF and bloom buffer at x4, normalized by the weight sum.
   float4 scene = ApplyDgvMask(SceneColorTexture.Sample(SceneColorTextureSampler_s, sceneUV), DgvMaskT0, DgvFillT0);

   const float sceneWeight = saturate(1.0 - DoFBlurAmount(scene.w, DoFParams, DoFMaxBlur)); // UE3 packs scene depth in the fp16 alpha

   float4 blurred = ApplyDgvMask(BlurredImage.Sample(BlurredImageSampler_s, blurUV), DgvMaskT1, DgvFillT1);
   // The engine's DoF blur and native bloom, summed in one target stored divided by 4, hence the x4. Vanilla's unorm view
   // also capped it at 4, a cap the fp16 upgrade lifted. Never scale it by BloomIntensity: it holds the DoF too, and in
   // the sniper scope it is the whole frame.
   const float weightSum = blurred.w * 4.0 + sceneWeight;
   float3 untonemapped = scene.xyz * sceneWeight + blurred.xyz * 4.0;
   untonemapped *= (abs(weightSum) > 0.0) ? rcp(weightSum) : FLT_MAX; // rcp guard, as the original does

   // After the normalization: the weight sum belongs to the DoF composite, and dividing the glow by it would fade the
   // bloom in and out with the defocus amount.
   untonemapped = ApplyLumaBloom(untonemapped, sceneUV);

   // Exposure is scene-referred, before the grade. Both grades below start from this value, so the SDR reference follows
   // it too.
   untonemapped *= LumaSettings.GameSettings.Exposure;

   // The grade's output scale is also the engine fade (level start, cutscenes). The vanilla grade keeps it, while the
   // extended grade runs with 1 and "FinishMOHA" applies the fade after the display map, so it can't bias the rolloff or
   // the hue emulation.
   const float3 outputScale = GammaColorScaleAndInverse.xyz;

   return FinishMOHA(GradeUE3(untonemapped, true, outputScale), GradeUE3(untonemapped, false, 1.0), outputScale, float4(0.0, 0.0, 0.0, 0.0), sceneUV);
}

// The DoF-off final pass, UE3's FGammaCorrectionPixelShader (PS 0x52B868E0, VS 0xA2F269CA). With "bAllowDepthOfField =
// False" it writes the final LDR canvas instead, reading only the fp16 scene (t0), with its own register map.
#define GcColorScale   PsConstants[12] // .xyz ColorScale
#define GcOverlayColor PsConstants[13] // .xyz OverlayColor, .w its blend weight (this pass's fade)
#define GcInverseGamma PsConstants[14] // .x inverse display gamma (1/DisplayGamma, 0.4545 at the ini default 2.2)

// "sceneUV" is TEXCOORD0 (v5), while UberPostProcessBlend reads the scene from TEXCOORD1.
float3 RunMOHAGammaCorrection(float2 sceneUV)
{
   float4 scene = ApplyDgvMask(SceneColorTexture.Sample(SceneColorTextureSampler_s, sceneUV), DgvMaskT0, DgvFillT0);

   // The engine skips UberPostProcessBlend in this configuration, so there is no game bloom: the Luma pyramid adds a
   // glow here instead of replacing one.
   float3 untonemapped = ApplyLumaBloom(scene.xyz, sceneUV) * LumaSettings.GameSettings.Exposure;

   // The original ends in a branch on PsConstants[8].x that blends a color grading LUT. That LUT is never bound, so
   // dgVoodoo folded its six sample stages to the constant (0, 0, 0, 1), and we only reproduce the direct path.
   // Vanilla: saturate(lerp(scene * ColorScale, Overlay.rgb, Overlay.a)), then the inverse gamma pow. The extended grade
   // leaves the overlay (the fade) to "FinishMOHA" and turns the saturate() (mad_sat in the original) into max(0), so
   // highlights keep their channel ratios.
   const float3 scaled = untonemapped * GcColorScale.xyz;
   return FinishMOHA(PowUE3(saturate(lerp(scaled, GcOverlayColor.xyz, GcOverlayColor.w)), GcInverseGamma.xxx),
                     PowUE3(max(0.0, scaled), GcInverseGamma.xxx), 1.0, GcOverlayColor, sceneUV);
}
