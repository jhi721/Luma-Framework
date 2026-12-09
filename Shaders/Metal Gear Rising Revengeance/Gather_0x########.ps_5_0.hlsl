// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "../Includes/DgVoodoo.hlsl" // DGV_MAIN_SIGNATURE, ApplyDgvMask
#include "../Includes/PlatinumToneCurve.hlsl" // PlatinumToneCurve::FitTangent (the HDR continuation)
#include "../Includes/Reinhard.hlsl" // Reinhard::ReinhardPiecewise (hue reference)
#include "../Includes/MacLeodBoynton.hlsl" // MacLeodBoynton::HueAndPurityEmulationBT2020
// clang-format on

// MGR:R final pass "FilterShaderGather" (shader2.dat, D3D9 ps_3_0, dgVoodoo 2.87.5 -> ps_5_0 0x726E6E78, 2.81.3 -> ps_4_0
// 0x27337F04, without alpha test) and its variants below ("shader_hashes_Gather" in main.cpp). Render layer 0x62
// (FUN_00a3ab10), after FXAA's layer (which never draws), into the scene target before the UI (straight into the canvas, dgVoodoo's
// D3D9 back buffer, when the output is at the render resolution: no copy). Transcribed from the translated disassembly. Every value
// is gamma encoded (R'G'B', 1 = SDR white) as the game's 8-bit targets hold it: the 256x1 ColorTableTexture (t2, the spline
// the CPU writes every frame, one grey curve in R, G and B: FUN_00eac880) read per channel with the channel as U, saturation
// g_Saido (c186 = cb4[194]) around Y' of the curved colour, the g_MulColor gain (c184 = cb4[192], with the light pre-scale's
// inverse and the auto exposure: FUN_00eb50c0) and the vertical g_AddColor gradient (c185 = cb4[193]); then the bloom (t1) times
// g_BloomColor (c187 = cb4[195]) is added and everything multiplied by g_Brightness (c188 = cb4[196], the brightness option).
// HDR: the curve continued by its tangent above a pivot ("PlatinumToneCurve"), vanilla exact below it. Then the vanilla clip's hue
// turn (MacLeod-Boynton, its whitening scaled by "Highlights Desaturation"), "Contrast" and "Saturation", the display map (a
// max-channel C-infinity rolloff to the peak) and the UI paper white pre-scale (UI_DRAW_TYPE 2), encoded back for the Core
// composition.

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
Texture2D<float4> t3 : register(t3); // NoiseTexture (GATHER_NOISE)

SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);
SamplerState s2_s : register(s2);
SamplerState s3_s : register(s3);

// Each hash pair is dgVoodoo 2.87.5's ps_5_0 translation and 2.81.3's ps_4_0 one.
// dgVoodoo's alpha test (see "DgvAlphaTest"): 0 none, 1 GREATEREQUAL, 2 GREATER
#if _562F84D7 || _B9449F1B || _970F67BD || _27F82C3D || _0CDD2BDB || _1771F599 || _B3BB0D35 || _C68E6BA9
#define GATHER_ALPHA_TEST 1
#elif _DD1B4599 || _38B31283 || _F263AE82 || _81DF6FB5 || _252B2AE7 || _B57E19F1 || _FF4AFD3B || _5979509E
#define GATHER_ALPHA_TEST 2
#else
#define GATHER_ALPHA_TEST 0
#endif
// 1: "FilterShaderGatherNoise" (0xCE6E1597 without alpha test, seen in game), the same pass times a noise texture, drawn in its place:
// g_NoiseOffset (c189 = cb4[197]) scales and offsets its UV, g_NoiseColor (c190 = cb4[198]) its value and .w its strength. 2: the same
// with no texture on s3 (0xD7D5CA35, never seen in game, hashed offline): dgVoodoo reads (0, 0, 0, 1) there.
// 0 also covers GatherNoise as Steam006's PC Fix patches it ("DisableNoiseFilter", 0xC9453909 seen in game, the others reproduced
// offline): the noise texld's destination moves from r2 to r3, so the noise term reads r2's bloom sample instead (the frame times
// 1 + w * (bloom * color - 1)). Its intent is no noise, so it gets this noise-free body.
#if _CE6E1597 || _07C2BDDE || _970F67BD || _27F82C3D || _F263AE82 || _81DF6FB5
#define GATHER_NOISE 1
#elif _D7D5CA35 || _D959F596 || _B3BB0D35 || _C68E6BA9 || _FF4AFD3B || _5979509E
#define GATHER_NOISE 2
#else
#define GATHER_NOISE 0
#endif

float Curve(float x)
{
   return PlatinumToneCurve::Sample(t2, cb3[48], cb3[49], x);
}

float3 Curve(float3 color)
{
   return float3(Curve(color.r), Curve(color.g), Curve(color.b));
}

// Cubic B-spline in 4 bilinear taps (Sigg and Hadwiger, "Fast Third-Order Texture Filtering", as Bayonetta's bloom composite)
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
   float3 curved = Curve(ungraded);
   [branch] if (TONEMAP_TYPE >= 1 && LumaSettings.DisplayMode == 1)
   {
      ungraded = IsNaN_Strict(scene.rgb) ? 0.0 : max(scene.rgb, 0.0);
      // Every pivot is at least a window up, so the fit is skipped where no channel can pass it
      [branch] if (max3(ungraded) > PlatinumToneCurve::kWindow)
      {
         curved = PlatinumToneCurve::Apply(PlatinumToneCurve::FitTangent(t2, cb3[48], cb3[49]), ungraded, Curve(ungraded));
      }
   }
   // "Color Grading Intensity" fades the level's look (Bayonetta's): the curve toward identity, the saturation (an offset from the
   // colour, 0 = none) and the gradient toward none. The g_MulColor gain stays: it carries the auto exposure.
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
   // "Exposure" rides on the g_MulColor gain, where the vanilla auto exposure is (encoded: its linear scale through the 2.2 decode)
   const float3 gain = cb4[192].xyz * pow(LumaSettings.GameSettings.Exposure, 1.0 / DefaultGamma);
   const float3 graded = ((curved - luma) * saturation + curved) * gain + gradient;
   o0 = (float4(graded, 0.0) + bloom * cb4[195] * LumaSettings.GameSettings.BloomIntensity) * cb4[196];
#if GATHER_NOISE
#if GATHER_NOISE == 2
   const float4 noise = float4(0.0, 0.0, 0.0, 1.0);
#else
   const float4 noise = ApplyDgvMask(t3.Sample(s3_s, v5.xy * cb4[197].xy + cb4[197].zw), cb3[50], cb3[51]);
#endif
   o0 *= 1.0 + cb4[198].w * (noise * cb4[198] - 1.0);
#endif

   DgvAlphaTest(o0.a, cb3[8].z, GATHER_ALPHA_TEST);

   // SDR: the 8-bit target clipped the scene before the UI blended on it
   if (LumaSettings.DisplayMode != 1)
   {
      o0 = saturate(o0);
      return;
   }
   o0.a = saturate(o0.a);
#if TONEMAP_TYPE >= 1
   // The 8-bit targets floored the saturation's negatives
   float3 color = IsNaN_Strict(o0.rgb) ? 0.0 : max(o0.rgb, 0.0);
   // Vanilla clipped per channel in 8-bit (the scene before the curve, this pass' target here), turning bright highlights toward the
   // primaries, while the curve's tangent continuation and the max-channel map keep the unclipped hue. We restore only that hue turn,
   // at hue strength 1, from a per-channel Reinhard with ceiling 5 and shoulder 1.5, the reference our RenoDX ports ship. It is the
   // identity below the shoulder, so the scene under 1.5 stays exact and the solve (some 300 instructions) is skipped there.
   // "Highlights Desaturation" is the chrominance strength, the share of the reference's whitening (0 = none, 1 = vanilla's).
   // This runs before the map on purpose: the map is hue neutral and contains any channel the turn lifts.
   color = gamma_to_linear(color, GCT_MIRROR);
   const float3 color2020 = BT709_To_BT2020(color);
   [branch] if (max3(color2020) > 1.5)
   {
      color = BT2020_To_BT709(MacLeodBoynton::HueAndPurityEmulationBT2020(color2020, Reinhard::ReinhardPiecewise(color2020, 5.0, 1.5), 1.0,
                                                                          LumaSettings.GameSettings.HighlightsDesaturation));
   }
   // Contrast (a power of relative luminance around mid gray) and saturation, as in "GammaCanvasDisplayMap": the map below doesn't
   // take them
   const float contrast = LumaSettings.GameSettings.Contrast;
   [branch] if (contrast != 1.0)
   {
      color *= pow(max(GetLuminance(color, CS_BT709), FLT_MIN) / MidGray, contrast - 1.0);
   }
   const float saturationScale = LumaSettings.GameSettings.Saturation;
   [branch] if (saturationScale != 1.0)
   {
      color = Saturation(color, saturationScale, CS_BT709);
   }
   // Linear BT.709, 1 = paper white; the peak can't go below paper white (the rolloff needs it above its 0.18 anchor)
   const float paperWhite = max(GamePaperWhiteNits, 1.0);
   color = Tonemap::CInfinityRollOff::MaxChannel(color, max(PeakWhiteNits, paperWhite) / paperWhite, 0.18, kDisplayMapStrength);
#else
   // The vanilla clip, on the fp16 target: only the UI paper white pre-scale the composition expects
   float3 color = gamma_to_linear(saturate(o0.rgb), GCT_MIRROR);
#endif
   color *= GetUIPaperWhitePreScale(GamePaperWhiteNits, UIPaperWhiteNits, true);
   o0.rgb = linear_to_gamma(color, GCT_MIRROR);
}
