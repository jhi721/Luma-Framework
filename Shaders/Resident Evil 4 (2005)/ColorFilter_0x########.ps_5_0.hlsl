// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
// clang-format on
#include "../Includes/DgVoodoo.hlsl"

// Resident Evil 4 (2005) color filter (bio4.exe blob 8287f687d5b0, file offset 0x78be98; dgVoodoo 2.87.6 -> ps_5_0 0x57FA68EB, 2.81.3 ->
// ps_4_0 0x17C1643E, without an alpha test) and its alpha test variants ("shader_hashes_ColorFilter" in main.cpp): three 1D curves
// with a channel mix, read from the bound 256 texel gradient (BIO4\gradients, replaced by the RE4 HD Project): row v 0.1 at u = R',
// 0.5 at G', 0.9 at B', summed.
// It runs on the whole frame after the HUD and the frame blend. The gradient only covers [0, 1] (the sampler clamps), which clipped
// what the fp16 frame keeps above 1: the frame is divided by its max channel there, graded, and multiplied back. One scalar for the
// three channels, so the grade's own channel ratios at white carry on above it.
// A gradient can also saturate inside the table (the menu's filter 3, gradient3.png: G' capped at 210/255 from 0.77, nearly flat
// from 0.5), which flattens everything bright at paper white. So above a pivot the grade is continued along its own tangent: the grade of a gray
// ramp, as BT.709 relative luminance in linear light, extended linearly from the pivot, and the vanilla grade scaled up to it by
// one scalar taken at the pixel's max channel. Linear RGB is scaled, so the grade's chromaticity stays; the scalar is never under 1.
// The pivot, its relative luminance and the slope there come from main.cpp's "AnalyzeColorFilterGradient" on the bound gradient
// read back ("LumaGameData"): they depend on the table alone, never on the pixel. At or under the pivot the pass is vanilla's.
// The Color Filter Strength setting fades the grade toward the ungraded frame.

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: the texture masks, one (and, or) pair per sampler, s0 at 44/45
}

Texture2D<float4> t0 : register(t0); // The frame
Texture2D<float4> t1 : register(t1); // The gradient
SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);

// dgVoodoo's alpha test variants (see "DgvAlphaTest"), each hash pair being 2.87.6's ps_5_0 translation and 2.81.3's ps_4_0 one
#if _27E497B0 || _03356638
#define ALPHA_TEST 2
#elif _39CFAFBE || _E06AA312
#define ALPHA_TEST 1
#else
#define ALPHA_TEST 0
#endif

// The gradient has one mip: level 0 is what vanilla's "Sample" read, and it can be read inside a branch
float3 SampleGradient(float2 uv)
{
   return ApplyDgvMask(t1.SampleLevel(s1_s, uv, 0), cb3[46], cb3[47]).rgb;
}

// Vanilla's grade of a gamma encoded color in [0, 1]
float3 Grade(float3 encoded)
{
   return SampleGradient(float2(encoded.r, 0.1)) + SampleGradient(float2(encoded.g, 0.5)) + SampleGradient(float2(encoded.b, 0.9));
}

// BT.709 relative luminance of the grade of a gray, by the gray's linear light value in [0, 1]
float GradedGrayLuminance(float gray)
{
   return GetLuminance(gamma_to_linear(Grade(linear_to_gamma(gray.xxx))), CS_BT709);
}

void main(DGV_MAIN_SIGNATURE)
{
   const float4 frame = ApplyDgvMask(t0.Sample(s0_s, v5.xy), cb3[44], cb3[45]);
#if TONEMAP_TYPE >= 1
   float3 color = IsNaN_Strict(frame.rgb) ? 0.0 : max(frame.rgb, 0.0);
   const float max_channel = max3(color);
   const float scale = max(max_channel, 1.0);
   color /= scale;
   o0.rgb = Grade(color);
   const float gray = gamma_to_linear(max_channel.xxx).x;
   // In linear light. What the frame keeps above 1 at least.
   float gain = max(gray, 1.0);
   [branch] if (gray > LumaData.GameData.ColorFilterPivot)
   {
      const float continued_luminance = LumaData.GameData.ColorFilterPivotLuminance + LumaData.GameData.ColorFilterSlope * (gray - LumaData.GameData.ColorFilterPivot);
      gain = max(gain, continued_luminance / max(GradedGrayLuminance(min(gray, 1.0)), FLT_MIN));
   }
   // Vanilla's values untouched where nothing is gained. Linear RGB times the gain, applied in the encoding (a pure power).
   if (gain > 1.0)
   {
      o0.rgb *= linear_to_gamma(gain.xxx).x;
   }
   o0.rgb = lerp(color * scale, o0.rgb, LumaSettings.GameSettings.ColorFilterStrength);
#else
   o0.rgb = Grade(saturate(frame.rgb));
#endif
   o0.a = frame.a;
   DgvAlphaTest(o0.a, cb3[8].z, ALPHA_TEST);
}
