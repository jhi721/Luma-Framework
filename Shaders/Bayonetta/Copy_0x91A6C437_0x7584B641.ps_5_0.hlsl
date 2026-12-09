// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "../Includes/DgVoodoo.hlsl" // DGV_MAIN_SIGNATURE, ApplyDgvMask
#include "../Includes/Reinhard.hlsl" // Reinhard::ReinhardPiecewise (hue reference)
#include "../Includes/MacLeodBoynton.hlsl" // MacLeodBoynton::HueAndPurityEmulationBT2020
// clang-format on

// Bayonetta "filtershadercopytex" (D3D9 ps_3_0, dgVoodoo 2.87.5 -> ps_5_0 0x91A6C437, 2.81.3 -> ps_4_0 0x7584B641), t0 * cb4[192].
// The "espshadermultiparticle*" shaders translate to the same code. The game copies with it everywhere: the bloom levels, the bloom
// composite and the scene to the back buffer.
// main.cpp flags one draw a frame with "LumaData.CustomData1" 1: "ResetRender", the scene copied into dgVoodoo's D3D9 back buffer
// (the canvas) right before the UI and the movies draw on it. The scene is gamma encoded (1 = paper white, gamma 2.2 display) with
// the grade's and the bloom's values above 1, so that copy carries the HDR path, as MGR:R's Gather does. It linearizes, restores the
// vanilla clip's hue turn (MacLeod-Boynton), applies the user's contrast and saturation and the display map (a max-channel C-infinity
// rolloff to the peak), pre-scales by the UI paper white (UI_DRAW_TYPE 2) and encodes back for the Core composition.
// Elsewhere the copy is vanilla, with its colour unclamped on the fp16 targets (the 8-bit bloom levels clamp on their own), except
// for the bloom composite's alpha ("CustomData1" 2 and 3).

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: [44]/[45] t0's masks
}

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // D3D9 constants: [192] colour multiplier
}

Texture2D<float4> t0 : register(t0);
SamplerState s0_s : register(s0);

// Cubic B-spline in 4 bilinear taps (Sigg and Hadwiger, "Fast Third-Order Texture Filtering"), as the shared "Bloom.hlsl" upsample
float4 SampleBSpline(float2 uv)
{
   float2 size;
   t0.GetDimensions(size.x, size.y);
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
   const float4 t00 = ApplyDgvMask(t0.SampleLevel(s0_s, h0, 0.0), cb3[44], cb3[45]);
   const float4 t10 = ApplyDgvMask(t0.SampleLevel(s0_s, float2(h1.x, h0.y), 0.0), cb3[44], cb3[45]);
   const float4 t01 = ApplyDgvMask(t0.SampleLevel(s0_s, float2(h0.x, h1.y), 0.0), cb3[44], cb3[45]);
   const float4 t11 = ApplyDgvMask(t0.SampleLevel(s0_s, h1, 0.0), cb3[44], cb3[45]);
   return lerp(lerp(t11, t01, g0.x), lerp(t10, t00, g0.x), g0.y);
}

void main(DGV_MAIN_SIGNATURE)
{
   // The bloom composite from Luma Bloom's texture (main.cpp, CustomData2 1): a B-spline magnification, not the bilinear's creases
   [branch] if (LumaData.CustomData1 >= 2 && LumaData.CustomData2 == 1)
   {
      o0 = SampleBSpline(v5.xy) * cb4[192];
   }
   else
   {
      o0 = ApplyDgvMask(t0.Sample(s0_s, v5.xy), cb3[44], cb3[45]) * cb4[192];
   }
   // Additive blends read the source alpha: the 8-bit targets clamped it
   o0.a = saturate(o0.a);
   // The bloom composite: "Bloom Intensity" through its blend's source alpha, at most 1 when the blend lerps (3)
   if (LumaData.CustomData1 >= 2)
   {
      o0.a *= (LumaData.CustomData1 == 2) ? LumaSettings.GameSettings.BloomIntensity : min(LumaSettings.GameSettings.BloomIntensity, 1.0);
      return;
   }
   if (LumaData.CustomData1 == 0)
   {
      return;
   }
   // SDR: the 8-bit canvas clipped the scene before the UI blended on it
   if (LumaSettings.DisplayMode != 1)
   {
      o0.rgb = saturate(o0.rgb);
      return;
   }
#if TONEMAP_TYPE >= 1
   float3 color = IsNaN_Strict(o0.rgb) ? 0.0 : max(o0.rgb, 0.0);
   // Vanilla clipped per channel in 8-bit (the scene before the grade, the canvas here), turning bright highlights toward the
   // primaries, while the grades' tangent continuation and the max-channel map keep the unclipped hue. We restore only that hue turn,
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
   // The vanilla clip, on the HDR canvas: only the UI paper white pre-scale the composition expects
   float3 color = gamma_to_linear(saturate(o0.rgb), GCT_MIRROR);
#endif
   color *= GetUIPaperWhitePreScale(GamePaperWhiteNits, UIPaperWhiteNits, true);
   o0.rgb = linear_to_gamma(color, GCT_MIRROR);
}
