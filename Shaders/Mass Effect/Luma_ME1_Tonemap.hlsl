// Mass Effect (2007) HDR tonemap, split across the two color passes that end a frame (order measured in DevKit):
// UberPostProcessBlend (PS 0xAC8341E0) reads scene A (fp16, depth in alpha) and the quarter-res DoF/bloom blur into
// scene B, the copy 0x1E37D75B mirrors B into A, and FGammaCorrection (PS 0x17CE0932) reads A and writes the canvas
// (dgVoodoo's 8 bit backbuffer, upgraded to an fp16 mirror) the HUD blends onto. dgVoodoo 2.81.3 emits ps_4_0 twins
// (0x786BC3B3, 0x3BEF1CD6) that include the same entry points.
// The passes chain, so the uber replacement runs the HDR block and leaves linear light (1 = paper white) in the
// intermediate, and the gamma replacement adds that pass's fade, the UI paper white pre-scale, the gamma encode, the
// dither and the sanitize.
// The HDR signal is analytic, with no LUT, as in Borderlands GOTY and Medal of Honor Airborne: we reconstruct the scene
// mix as the game does, keep the game's clamped grade as the SDR reference, and run that same grade with its upper
// "saturate()"s as max(0), decoded to display linear. "GammaCanvasDisplayMap" then takes it to the user's peak, and the
// engine fade goes last, through the vanilla curve. SDR displays keep the vanilla grade in both passes.
// The engine skips the uber in elevators and some loading scenes. main.cpp reports that through
// "LumaData.GameData.UberRanThisFrame", and the gamma replacement then runs the HDR block itself off the ungraded scene
// (with DoF and the Luma glow when the standalone DOFAndBloom blend 0x218D4AE2 composited them).
// Measured cb4 exponents: uber 1.0, copy 1.0, gamma 0.625 = 1/1.6 (the game's DisplayGamma), so the intermediate holds
// linear graded light. main.cpp hands the gamma pass's exponent to the uber as "GameSettings.DisplayGammaInverse".
// Two dgVoodoo rules hold throughout: every fetch is followed by an `and`/`or` pair against b3, and the entry points
// declare all 13 interpolators, as linkage is by register.

// clang-format off
// Keep this order. The game-local "Includes/Common.hlsl" must come first: it defines "LUMA_GAME_CB_STRUCTS" before any
// shared header pulls "Settings.hlsl", or "GameSettings" resolves to the empty dummy.
#include "Includes/Common.hlsl"             // Defines "LumaGameSettings" (the grade sliders)
#include "../Includes/Color.hlsl"
#include "../Includes/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap, EncodeGammaCanvas
// clang-format on

#include "Includes/GameBindings.hlsl" // b3/b4, the dgVoodoo masks, ApplyDgvMask, PowUE3, DoFBlurAmount

// 1 runs the extended native grade through "GammaCanvasDisplayMap" on HDR displays (the default), 0 keeps the vanilla
// clamped SDR grade.
#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

// UE3 UberPostProcess grade constants, at the register indices the 0xAC8341E0 disassembly reads them from. This UE3
// build leaves row 9 unused, so everything from the blur clamp on sits one row above MoH Airborne's map.
#define DoFParams                 PsConstants[8]  // .x focus distance, .y 1/range, .z falloff exponent
#define DoFMaxBlur                PsConstants[10] // .x max blur near, .y max blur far
#define SceneShadowsAndDesat      PsConstants[11] // .xyz shadows lift (subtracted), .w saturation weight
#define SceneInverseHighLights    PsConstants[12] // .xyz scene scale
#define SceneMidTones             PsConstants[13] // .xyz grade gamma
#define SceneLuminanceWeights     PsConstants[14] // .xyz desaturation luminance weights
#define GammaColorScaleAndInverse PsConstants[15] // .xyz output scale, .w output inverse gamma, measured 1.0 (this pass doesn't encode)
#define GammaOverlayColor         PsConstants[16] // .xyz tint offset

SamplerState SceneColorTextureSampler_s : register(s0);
SamplerState BlurredImageSampler_s : register(s1);
Texture2D<float4> SceneColorTexture : register(t0); // fp16 scene A, .w is the scene depth, not alpha
Texture2D<float4> BlurredImage : register(t1);      // quarter-res DoF/bloom blur, stored pre-divided by 4 (scaled back x4 below)

// Mip 0 of Core's "DrawBloom" pyramid: half-res linear fp16, bound by main.cpp at "kLumaBloomSlot".
Texture2D<float4> LumaBloomTexture : register(t6);

// The Luma glow, scene-referred linear, added where the vanilla glow was. Its gain is the engine's BloomScale (0.1
// measured) times "Bloom Intensity": the pyramid preserves energy, so an intensity of 1 matches vanilla strength.
float3 LumaBloom(float2 sceneUV)
{
   if (LumaSettings.GameSettings.LumaBloomEnable <= 0.5)
      return 0.0;
   const float3 bloom = LumaBloomTexture.SampleLevel(SceneColorTextureSampler_s, sceneUV, 0.0).rgb;
   return max(0.0, bloom) * LumaSettings.GameSettings.BloomScaleLive * LumaSettings.GameSettings.BloomIntensity;
}

// An UberPostProcessBlend grade value (clamped or extended) decoded to the linear light a gamma 2.2 display shows for
// it. The encode is split across the two passes: this one applies an exponent of 1.0 and FGammaCorrection 1/1.6 (the
// game's DisplayGamma), so the decode includes the downstream exponent (0.625 * 2.2 = 1.375 in total). The HDR signal
// needs this, as it must continue the full vanilla chain, not this pass alone.
float3 VanillaToLinear(float3 graded)
{
   // Read back by main.cpp with a few frames of latency, seeded with the measured 0.625. The fallback (1/1.6, the
   // shipped DisplayGamma) covers an unbound b13, which reads zeros and would make this pow(x, 0) = 1 (seen in TW2).
   const float displayGammaInverse = LumaSettings.GameSettings.DisplayGammaInverse;
   return gamma_to_linear(PowUE3(max(0.0, graded), (displayGammaInverse > 0.0 ? displayGammaInverse : 0.625).xxx));
}

// The game's grade, verbatim from the disassembly (see "UE3Grade"). "clampSDR" false uses max(0) instead of
// "saturate()", keeping the real channel ratios. "outputScale" is GammaColorScaleAndInverse.xyz: the HDR path passes 1
// and applies it later. Its output exponent (GammaColorScaleAndInverse.w) is a measured identity.
float3 GradeUE3(float3 scene, bool clampSDR, float3 outputScale)
{
   return UE3Grade(scene, clampSDR, outputScale, SceneShadowsAndDesat, SceneInverseHighLights.xyz, SceneMidTones.xyz, SceneLuminanceWeights.xyz, GammaOverlayColor.xyz, GammaColorScaleAndInverse.w);
}

// Sanitizes stage 1's fp16 output and the vanilla canvas ("EncodeGammaCanvas" sanitizes the HDR one). The extended grade
// and the display map can emit NaN (-nan(ind) on a fade), which reads back black in a UNORM target. We use the bit test,
// as fxc optimizes "x != x" away.
float3 Sanitize(float3 c)
{
   c = IsNaN_Strict(c) ? 0.0 : c;
   return max(0.0, c);
}

#if TONEMAP_TYPE >= 1
// The HDR back half both passes share: "GammaCanvasDisplayMap" with the user's contrast, saturation and highlights
// desaturation. Takes and returns linear BT.709, 1 = paper white, without the engine fade: the caller applies that after,
// as contrast pivots on mid gray and a fade before it would never reach black. "color" is the pass's own grade with its
// upper "saturate()"s as max(0), decoded to display linear: vanilla below the clip and its analytic continuation above,
// so range, relative luminance and chromaticity all come from the game's math.
float3 FinishME1HDR(float3 color)
{
   // 3-4. The vanilla clip's hue turn, then the rolloff to the peak (see "GammaCanvasDisplayMap").
   return GammaCanvasDisplayMap(color, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.HighlightsDesaturation);
}
#endif

// The vanilla scene mix, shared by the uber and the standalone DOFAndBloom blend (same rows and interpolators): the
// depth-driven DoF weight, the combined DoF and native bloom blur times 4, and the Luma glow in the numerator. Returns
// (numerator, weight sum), and each pass divides with its own guard. "sceneUV" is TEXCOORD1 (v6, for t0), "blurUV"
// TEXCOORD0 (v5, for t1).
float4 ME1SceneMix(float2 blurUV, float2 sceneUV, out float sceneDepth)
{
   float4 scene = ApplyDgvMask(SceneColorTexture.Sample(SceneColorTextureSampler_s, sceneUV), DgvMaskT0, DgvFillT0);

   // UE3 packs the scene depth in the fp16 alpha. We hand it back so the entry point writes it to the target's alpha
   // without a second t0 sample: the copy pass carries it into scene A, where the SMAA predication CS reads it.
   sceneDepth = scene.w;
   const float sceneWeight = saturate(1.0 - DoFBlurAmount(sceneDepth, DoFParams, DoFMaxBlur)); // vanilla DoF weight

   float4 blurred = ApplyDgvMask(BlurredImage.Sample(BlurredImageSampler_s, blurUV), DgvMaskT1, DgvFillT1);
   // The engine's combined DoF blur and native bloom target, stored divided by 4, hence the x4. Vanilla's UNORM view also
   // capped it at 4, a cap the fp16 upgrade lifted. Don't scale it by "BloomIntensity": DoF and bloom are summed into this
   // buffer, so it carries defocused scene, not only glow. The Luma glow goes into the numerator where the vanilla glow
   // was, so the DoF weight sum divides it too.
   return float4(scene.xyz * sceneWeight + blurred.xyz * 4.0 + LumaBloom(sceneUV), blurred.w * 4.0 + sceneWeight);
}

// Stage 1, UberPostProcessBlend to the fp16 intermediate: linear light (1 = paper white) in HDR, the vanilla value in
// SDR.
float3 RunME1Tonemap(float2 blurUV, float2 sceneUV, out float sceneDepth)
{
   // 1. Scene mix.
   const float4 mix = ME1SceneMix(blurUV, sceneUV, sceneDepth);
   float3 untonemapped = mix.xyz * ((abs(mix.w) > 0.0) ? rcp(mix.w) : FLT_MAX); // rcp guard, as the original does

   // Exposure is scene-referred, before the grade. The SDR reference derives from the same value, so the grade tracks it.
   untonemapped *= LumaSettings.GameSettings.Exposure;

   // The output scale doubles as the engine fade. We hold it out of the extended grade and apply it as a gain after the
   // display map, so it can't bias the rolloff or the hue emulation.
   const float3 outputScale = GammaColorScaleAndInverse.xyz;

   float3 outColor;
#if TONEMAP_TYPE >= 1
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      // The extended grade without the fade (outputScale 1), decoded through the downstream display gamma (see
      // "VanillaToLinear").
      const float3 hdr = FinishME1HDR(VanillaToLinear(GradeUE3(untonemapped, false, 1.0)));
      // The engine fade goes last, after the creative sliders, as the gain vanilla's chain gives it: the scale sits before
      // this pass's exponent and the display gamma, so in linear it's scale^(w * DisplayGammaInverse * 2.2), not scale. At
      // rest (scale 1) it's a no-op, and mid fade it follows the vanilla curve instead of running brighter.
      outColor = hdr * VanillaToLinear(PowUE3(outputScale, GammaColorScaleAndInverse.www)); // Linear, 1 = paper white
   }
   else
#endif
   {
      // 2. The game's grade with the fade, in the vanilla encoding: the output with "TONEMAP_TYPE" 0 and on SDR displays
      // ("RunME1GammaCorrection" matches).
      outColor = GradeUE3(untonemapped, true, outputScale);
   }

   outColor = Sanitize(outColor);

#if DEVELOPMENT
   // Debug views (all off = normal): DevSetting01 solid magenta, 02 the reconstructed scene mix, 03 the vanilla grade.
   if (LumaSettings.DevSetting01 > 0.5)
      return float3(1.0, 0.0, 1.0);
   if (LumaSettings.DevSetting02 > 0.5)
      return saturate(untonemapped);
   if (LumaSettings.DevSetting03 > 0.5)
      return saturate(GradeUE3(untonemapped, true, outputScale));
#endif

   return outColor;
}

// Stage 2, FGammaCorrection (PS 0x17CE0932) to the canvas, the frame's last color pass before the HUD. It reads scene A:
// stage 1's linear HDR when the uber ran, the ungraded fp16 scene when it was skipped. It has its own register map.
#define GcColorScale   PsConstants[8]  // .xyz ColorScale
#define GcOverlayColor PsConstants[10] // .xyz OverlayColor, .w its blend weight (this pass's fade)
#define GcInverseGamma PsConstants[11] // .x inverse display gamma (measured 0.625 = 1/1.6, the game's DisplayGamma default)

// Vanilla: saturate(lerp(scene * ColorScale, Overlay.rgb, Overlay.a)), then the inverse gamma pow. Exposure applies only
// on gamma-only frames, as the uber's output already carries it.
float3 GradeGCVanilla(float3 scene)
{
   scene *= LumaData.GameData.UberRanThisFrame > 0.5 ? 1.0 : LumaSettings.GameSettings.Exposure;
   float3 c = lerp(scene * GcColorScale.xyz, GcOverlayColor.xyz, GcOverlayColor.w);
   return PowUE3(saturate(c), GcInverseGamma.xxx);
}

// The extended grade of gamma-only frames. The overlay (this pass's fade) is held out and applied after the HDR block,
// and the vanilla "saturate()" becomes max(0), so highlights keep their real channel ratios. It applies
// "GcInverseGamma" itself, so the caller decodes with a plain "gamma_to_linear()", not "VanillaToLinear()".
float3 GradeGCExtended(float3 scene)
{
   float3 c = scene * GcColorScale.xyz;
   c = max(0.0, c); // mad_sat in the original
   return PowUE3(c, GcInverseGamma.xxx);
}

// "sceneUV" is TEXCOORD0 (v5), unlike UberPostProcessBlend, which reads the scene from TEXCOORD1.
float3 RunME1GammaCorrection(float2 sceneUV)
{
   float4 scene = ApplyDgvMask(SceneColorTexture.Sample(SceneColorTextureSampler_s, sceneUV), DgvMaskT0, DgvFillT0);

   float3 canvas;
#if TONEMAP_TYPE >= 1
   // HDR displays. SDR ones keep the vanilla grade below, as the uber did.
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      // The post-load flash isn't a stale graded buffer: gating this on the intermediate's alpha changed nothing in
      // game, so don't re-add that.
      float3 outColor; // linear, 1.0 = paper white
      if (LumaData.GameData.UberRanThisFrame > 0.5)
      {
         // Stage 1 left linear light here, already through this pass's exponent (see "VanillaToLinear"). Only the scale
         // applies, as the gain vanilla's chain gives it: it sits before this pass's exponent and the display gamma.
         outColor = scene.xyz * gamma_to_linear(PowUE3(GcColorScale.xyz, GcInverseGamma.xxx));
      }
      else
      {
         // Gamma-only frame: the fp16 scene without the uber's grade (with DoF and bloom only if a standalone blend ran), so
         // the whole HDR block runs here off this pass's own extended grade (see "GradeGCExtended"). The Luma glow isn't
         // added here: the uber or the blend composites it.
         float3 untonemapped = scene.xyz * LumaSettings.GameSettings.Exposure;
         outColor = FinishME1HDR(gamma_to_linear(GradeGCExtended(untonemapped)));
      }
      // The fade goes last, after the creative sliders. It's branched, not lerped: fxc would hoist the uniform decode into
      // the preamble, and .w is 0 whenever no fade runs, so the branch skips the whole re-encode.
      [branch] if (GcOverlayColor.w > 0.0)
      {
         // Vanilla lerps toward the overlay before its inverse gamma pow and the display decode, so the fade is taken in
         // that encoded domain: the linear HDR is encoded through the inverse of the two exponents, blended and decoded
         // again. Below 1 this is the vanilla fade, above it its continuation.
         const float invGamma = max(GcInverseGamma.x, 1e-4);
         const float3 encoded = PowUE3(linear_to_gamma(outColor, GCT_POSITIVE), (1.0 / invGamma).xxx);
         outColor = gamma_to_linear(PowUE3(lerp(encoded, GcOverlayColor.xyz, GcOverlayColor.w), invGamma.xxx));
      }

      // The UI paper white pre-scale and the gamma encode, so the game's gamma space HUD blends as in vanilla (composition
      // decodes and applies paper white), then the output dither and the sanitize.
      canvas = EncodeGammaCanvas(outColor, sceneUV, LumaSettings.GameSettings.Dithering > 0.5);
   }
   else
#endif
   {
      canvas = Sanitize(GradeGCVanilla(scene.xyz));
   }
   // One return: fxc reports X4000 on a return inside the dynamic branch ("SolvePurity" in "MacLeodBoynton.hlsl" still
   // reports its own).
   return canvas;
}
