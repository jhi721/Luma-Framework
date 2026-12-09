// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "../Includes/DgVoodoo.hlsl" // DGV_MAIN_SIGNATURE, ApplyDgvMask
#include "../Includes/PlatinumToneCurve.hlsl" // PlatinumToneCurve::FitTangent (the curve's continuation above 1)
#include "../Includes/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap (HDR), GammaCanvasDisplayMapSDR
// clang-format on

// Vanquish final grade "FilterShaderGather" (shader2.dat, D3D9 ps_3_0, dgVoodoo 2.87.6 -> ps_5_0 0xBC9B20C2, 2.81.3 -> ps_4_0
// 0x48FFD7B4, without alpha test, the one drawn in game) and its alpha test variants ("shader_hashes_Gather" in main.cpp).
// Transcribed from the translated disassembly. This is MGR:R's pass (its "Gather_0x########") except for the bloom, which here is
// weighted by its own alpha after g_BloomColor.
// Every value is gamma encoded (R'G'B', 1 = SDR white) as the game's 8-bit targets hold it. The inputs are the scene (t0, 1080p), the
// 320x176 bloom (t1) and the 256x1 ColorTableTexture (t2). The CPU rewrites t2 every frame, and its R is read per channel with the
// channel as U through a point sampler. The grade is the saturation g_Saido (c186 = cb4[194]) around the Y' of the curved colour, the
// g_MulColor gain (c184 = cb4[192]), the vertical g_AddColor gradient (c185 = cb4[193]), then the bloom times g_BloomColor
// (c187 = cb4[195]) and g_Brightness (c188 = cb4[196]).
// It writes the scene sized target that the game's FXAA or edge AA (exe blobs) reads, then the UI draws on their output (dgVoodoo's
// D3D9 back buffer). The curve is continued by its tangent above a pivot ("PlatinumToneCurve") and stays vanilla exact below it. In
// HDR the vanilla clip's hue turn (MacLeod-Boynton, hue only), the display map (a max-channel C-infinity rolloff to the peak) and
// the UI paper white pre-scale (UI_DRAW_TYPE 2) follow, in SDR a per-channel rolloff to 1 ("GammaCanvasDisplayMap.hlsl"), then the
// result is encoded back for the Core composition. "TONEMAP_TYPE" 0 is the vanilla clip.

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: [44]/[45] t0's masks, [46]/[47] t1's, [48]/[49] t2's, [8].z the alpha test reference (uint)
}

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // D3D9 constants at c<N> = cb4[N + 8]
}

Texture2D<float4> t0 : register(t0); // scene
Texture2D<float4> t1 : register(t1); // bloom
Texture2D<float4> t2 : register(t2); // ColorTableTexture

SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);

// dgVoodoo's alpha test variants (see "DgvAlphaTest"), each hash pair being dgVoodoo 2.87.6's ps_5_0 translation and 2.81.3's
// ps_4_0 one
#if _E004F806 || _EB2A1BAE
#define GATHER_ALPHA_TEST 1
#elif _021D5E4D || _B3C88B24
#define GATHER_ALPHA_TEST 2
#else
#define GATHER_ALPHA_TEST 0
#endif

// Cubic B-spline in 4 bilinear taps (Sigg and Hadwiger, "Fast Third-Order Texture Filtering", as MGR:R's and Bayonetta's bloom composite)
float4 SampleBloomBSpline(float2 uv)
{
   float2 size;
   t1.GetDimensions(size.x, size.y);
   const float2 grid = uv * size - 0.5;
   const float2 index = floor(grid);
   const float2 f = grid - index;
   const float2 g = 1.0 - f;
   const float2 w0 = g * g * g / 6.0;
   const float2 w1 = 2.0 / 3.0 - 0.5 * f * f * (2.0 - f);
   const float2 w2 = 2.0 / 3.0 - 0.5 * g * g * (2.0 - g);
   const float2 w3 = f * f * f / 6.0;
   const float2 g0 = w0 + w1;
   const float2 h0 = (index + w1 / g0 - 0.5) / size;
   const float2 h1 = (index + w3 / (w2 + w3) + 1.5) / size;
   const float4 t00 = ApplyDgvMask(t1.SampleLevel(s1_s, h0, 0.0), cb3[46], cb3[47]);
   const float4 t10 = ApplyDgvMask(t1.SampleLevel(s1_s, float2(h1.x, h0.y), 0.0), cb3[46], cb3[47]);
   const float4 t01 = ApplyDgvMask(t1.SampleLevel(s1_s, float2(h0.x, h1.y), 0.0), cb3[46], cb3[47]);
   const float4 t11 = ApplyDgvMask(t1.SampleLevel(s1_s, h1, 0.0), cb3[46], cb3[47]);
   return lerp(lerp(t11, t01, g0.x), lerp(t10, t00, g0.x), g0.y);
}

void main(DGV_MAIN_SIGNATURE)
{
   const float4 scene = ApplyDgvMask(t0.Sample(s0_s, v5.xy), cb3[44], cb3[45]);
   // Luma Bloom's texture (main.cpp, CustomData2 1): a B-spline magnification, not the bilinear's creases
   float4 bloom;
   [branch] if (LumaData.CustomData2 == 1)
   {
      bloom = SampleBloomBSpline(v5.xy);
   }
   else
   {
      bloom = ApplyDgvMask(t1.Sample(s1_s, v5.xy), cb3[46], cb3[47]);
   }

   // The sampler clamps U, so this is the vanilla curve of the clipped scene
   float3 ungraded = saturate(scene.rgb);
   float3 curved = float3(PlatinumToneCurve::Sample(t2, cb3[48], cb3[49], ungraded.r), PlatinumToneCurve::Sample(t2, cb3[48], cb3[49], ungraded.g),
                          PlatinumToneCurve::Sample(t2, cb3[48], cb3[49], ungraded.b));
#if TONEMAP_TYPE >= 1
   ungraded = IsNaN_Strict(scene.rgb) ? 0.0 : max(scene.rgb, 0.0);
   // "curved" is already the curve of these values: "PlatinumToneCurve::Sample" saturates its input
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      // Every pivot is at least a window up, so the fit is skipped where no channel can pass it
      [branch] if (max3(ungraded) > PlatinumToneCurve::kWindow)
      {
         curved = PlatinumToneCurve::Apply(PlatinumToneCurve::FitTangent(t2, cb3[48], cb3[49]), ungraded, curved);
      }
   }
   // SDR has no range above the table's own shoulder, so we keep the whole table (the fit above replaces it by a line from its
   // pivot, which pushes the highlights into the display map's rolloff) and only continue it by its end slope past the 1 the
   // 8-bit scene stopped at
   else if (max3(ungraded) > 1.0)
   {
      PlatinumToneCurve::Tangent tableEnd;
      tableEnd.pivot = 1.0;
      tableEnd.value = PlatinumToneCurve::Sample(t2, cb3[48], cb3[49], 1.0);
      tableEnd.slope = (tableEnd.value - PlatinumToneCurve::Sample(t2, cb3[48], cb3[49], 1.0 - PlatinumToneCurve::kWindow)) / PlatinumToneCurve::kWindow;
      curved = PlatinumToneCurve::Apply(tableEnd, ungraded, curved);
   }
#endif
   // "Color Grading Intensity" fades the level's look (MGR:R's): the curve toward identity, the saturation (an offset from the colour,
   // 0 = none) and the gradient toward none. The g_MulColor gain stays.
   const float gradeIntensity = LumaSettings.GameSettings.ColorGradingIntensity;
   float3 saturation = cb4[194].xyz;
   float3 gradient = saturate((1.0 - v5.y * cb4[193].w) * cb4[193].xyz);
   [branch] if (gradeIntensity != 1.0)
   {
      curved = lerp(ungraded, curved, gradeIntensity);
      saturation *= gradeIntensity;
      gradient *= gradeIntensity;
   }
   const float luma = dot(curved, kLumaWeights);
   // "Exposure" rides on the g_MulColor gain (encoded: its linear scale through the 2.2 decode)
   const float3 gain = cb4[192].xyz * pow(LumaSettings.GameSettings.Exposure, 1.0 / DefaultGamma);
   const float3 graded = ((curved - luma) * saturation + curved) * gain + gradient;
   const float4 tintedBloom = bloom * cb4[195];
   o0 = float4(graded + tintedBloom.rgb * tintedBloom.a * LumaSettings.GameSettings.BloomIntensity, tintedBloom.a) * cb4[196];

   DgvAlphaTest(o0.a, cb3[8].z, GATHER_ALPHA_TEST);

#if TONEMAP_TYPE >= 1
   o0.a = saturate(o0.a);
   // The 8-bit targets floored the saturation's negatives. Linear BT.709 from here, 1 = paper white.
   float3 color = gamma_to_linear(IsNaN_Strict(o0.rgb) ? 0.0 : max(o0.rgb, 0.0), GCT_MIRROR);
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      // The vanilla clip's hue turn, contrast, saturation and the max-channel rolloff to the peak, then the UI paper white pre-scale
      // the composition expects
      color = GammaCanvasDisplayMap(color, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.HighlightsDesaturation);
      color *= GetUIPaperWhitePreScale(GamePaperWhiteNits, UIPaperWhiteNits, true);
   }
   else
   {
      // SDR: a per-channel rolloff to 1 from 0.8 in place of the 8-bit target's clip
      color = GammaCanvasDisplayMapSDR(color);
   }
#else
   // The vanilla clip, as the 8-bit target did before the AA and the UI. On the HDR target it only takes the UI paper white pre-scale
   // the composition expects.
   if (LumaSettings.DisplayMode != 1)
   {
      o0 = saturate(o0);
      return;
   }
   o0.a = saturate(o0.a);
   float3 color = gamma_to_linear(saturate(o0.rgb), GCT_MIRROR);
   color *= GetUIPaperWhitePreScale(GamePaperWhiteNits, UIPaperWhiteNits, true);
#endif
   o0.rgb = linear_to_gamma(color, GCT_MIRROR);
}
