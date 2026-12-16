#ifndef SRC_YKR_COLOR_CORRECT_HLSL
#define SRC_YKR_COLOR_CORRECT_HLSL

// The "color correct" family (CDrawEffectScreenColorCorrection, ps_ccr_* and fx_ccr_*_mask): the first full-screen pass that
// reads the finished scene, then FXAA, the HUD and render_fb. "ColorCorrect_0x########" has the vanilla grade of every
// permutation (the family differs from the Yakuza 3-5 mod's: its contrast divides the whole Y'CbCr->R'G'B' result, chroma
// included), with each scene sample wrapped in "YKR_ColorCorrectScene"; its "main" runs it once per grade below and hands both
// results to "YKR_ColorCorrectOutput".
//
// SDR: the vanilla grade on the scene as vanilla stored it ("YKR_VanillaScene"), exact.
// HDR (RenoDX's "Vanilla+"): the grade runs a second time on the extended scene compressed into its [0,1] range (Neutwo on the
// display-linear max channel, peak 1), then the result is expanded by the same scale, then Exposure, the vanilla grade's
// MacLeod-Boynton hue and the shared C-infinity rolloff to the peak. Output: gamma space, 1.0 = UI paper white, values above 1
// allowed (POST_PROCESS_SPACE_TYPE 0, UI_DRAW_TYPE 2).

// clang-format off
// ORDER IS LOAD-BEARING - do not sort. "Common.hlsl" first, it pulls the Luma settings.
#include "Common.hlsl"
#include "../../Includes/GammaCanvasDisplayMap.hlsl"
// clang-format on

#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

// Set by "main" before the second (HDR) grade
static bool ykr_color_correct_compressed = false;
// The smallest compression scale among this pixel's scene samples (the "_ca" permutations take three)
static float ykr_color_correct_scale = 1.0;

bool YKR_ColorCorrectHDR()
{
#if TONEMAP_TYPE >= 1
   return LumaSettings.DisplayMode == 1;
#else
   return false;
#endif
}

float4 YKR_ColorCorrectScene(float4 scene)
{
   if (!ykr_color_correct_compressed)
   {
      return YKR_VanillaScene(scene);
   }
   // The vanilla display decoded the encoded scene with its 2.2 gamma
   const float3 encoded = max(scene.rgb, 0.0);
   const float display_max = pow(max3(encoded), 2.2);
   const float scale = display_max > 0.0 ? MacLeodBoynton::Neutwo(display_max) / display_max : 1.0;
   // ponytail: "_ca" expands its three taps by the most compressed one's scale; exact for every other permutation (one tap)
   ykr_color_correct_scale = min(ykr_color_correct_scale, scale);
   return float4(encoded * pow(scale, 1.0 / 2.2), saturate(scene.a));
}

// Both grades are gamma 2.2 encoded and end in a saturate
float4 YKR_ColorCorrectOutput(float4 vanilla_graded, float4 hdr_graded)
{
   const float3 vanilla_encoded = saturate(vanilla_graded.rgb);
   float3 color = gamma_to_linear(vanilla_encoded);
   [branch] if (ykr_color_correct_compressed)
   {
      const float3 extended_linear = gamma_to_linear(saturate(hdr_graded.rgb)) / ykr_color_correct_scale * LumaSettings.GameSettings.Exposure;
      // The materials bend each channel through the soft vanilla curve, so the vanilla grade is the hue reference. Where it whitens
      // (the curve's clip) its hue is unstable, so it fades to this color's own hue by its HSV saturation coordinate,
      // (max - min) / max of the gamma-encoded grade (0.05..0.3, Y5R's gate); both are max-normalized so the lerp blends hues.
      const float vanilla_max = max3(vanilla_encoded);
      const float hue_gate = smoothstep(0.05, 0.3, vanilla_max > 0.0 ? (vanilla_max - min3(vanilla_encoded)) / vanilla_max : 0.0);
      const float3 extended_bt2020 = BT709_To_BT2020(extended_linear);
      const float3 vanilla_bt2020 = BT709_To_BT2020(color);
      const float3 hue_reference_bt2020 = lerp(extended_bt2020 / max(max3(extended_bt2020), 1e-6), vanilla_bt2020 / max(max3(vanilla_bt2020), 1e-6), hue_gate);
      // The hue comes from that reference, so the display map adds none of its own (its last argument)
      color = GammaCanvasDisplayMap(BT2020_To_BT709(MacLeodBoynton::HueOnlyBT2020(extended_bt2020, hue_reference_bt2020)), LumaSettings.GameSettings.Contrast,
                                    LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.HighlightDechroma, 0.0);
   }
   // max also turns NaN into 0
   return float4(YKR_EncodeOutput(max(0.0, color)), vanilla_graded.a);
}

// The masked permutations ("fx_ccr_*_mask") are a second color correct, over a copy of the first one's output: that canvas is mapped to the
// display already, so they only grade it (no Exposure, no display map), in its own gamma space and in every display mode. A pixel above
// paper white is graded as its max channel normalized color, then scaled back: up to paper white the grade is vanilla's, and where the
// mask is 0 the canvas comes out unchanged.
float4 YKR_ColorCorrectCanvas(float4 canvas)
{
   const float3 encoded = max(canvas.rgb, 0.0) / YKR_CanvasPreScale();
   ykr_color_correct_scale = 1.0 / max(max3(encoded), 1.0);
   return float4(encoded * ykr_color_correct_scale, saturate(canvas.a));
}

float4 YKR_ColorCorrectCanvasOutput(float4 graded)
{
   return float4(saturate(graded.rgb) / ykr_color_correct_scale * YKR_CanvasPreScale(), graded.a);
}

#endif // SRC_YKR_COLOR_CORRECT_HLSL
