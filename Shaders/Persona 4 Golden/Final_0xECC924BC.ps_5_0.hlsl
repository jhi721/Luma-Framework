// Persona 4 Golden - "Final___fp" (system/posteffect/hdr), the last scene pass: FXAA 2 and the game's contrast, from the scene target into
// the target the UI then draws on.
// The scene is a gamma encoded canvas (1 = paper white) with almost no range above it. The lighting constants are SDR, so only the contrast
// below and additive draws go past 1, once the targets are fp16.
// clang-format off
#include "Includes/Common.hlsl"
#include "../Includes/ExpandedBT709Reinhard.hlsl"
#include "../Includes/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMapSDR
// clang-format on

// 1 = Luma (HDR display map, SDR rolloff), 0 = vanilla clipped canvas
#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

cbuffer cbParam0 : register(b0)
{
   float ContrastParam0 : packoffset(c0);
   float ContrastParam1 : packoffset(c0.y);
   float ContrastParam2 : packoffset(c0.z);
   float ContrastParam3 : packoffset(c0.w);
   float ContrastParam4 : packoffset(c1);
   float ContrastParam5 : packoffset(c1.y);
   float ContrastParam6 : packoffset(c1.z);
   float ContrastParam7 : packoffset(c1.w);
   float4 GlareParam : packoffset(c2);
   float4 BloomParam : packoffset(c3);
   float4 BloomParam2 : packoffset(c4);
   float4 param2 : packoffset(c5); // y: FXAA on
   float4 colorControl : packoffset(c6);
   float4 modurateColor : packoffset(c7);
   float4 uRGB : packoffset(c8); // The contrast around 0.5 (1.05 seen)
}

SamplerState s_TextureBase0Smp : register(s0);
Texture2D<float4> s_TextureBase0 : register(t0);
Texture2D<float4> uiFeedback : register(t1); // What the last frame's UI added to the scene through the feedback, if CustomData2 is set

// The scene's alpha holds an 8 bit edge tag (254 everywhere means no antialiasing), which the vanilla test read as UNORM codes. We round it
// instead of truncating it, as the targets are now fp16.
int AlphaCode(float alpha)
{
   return (int)round(alpha * 255.0);
}

// The game's contrast, on the canvas. Vanilla clipped it at 1 in the 8 bit target, and what goes above is the only highlight range of
// the scene.
float3 ApplyGameContrast(float3 canvas)
{
   return (canvas - 0.5) * uRGB.rgb * 1.1 + 0.5;
}

// From the scene's canvas to the linear color Final shows
float3 GradeAndDisplayMap(float3 canvas)
{
   canvas = lerp(canvas, ApplyGameContrast(canvas), LumaSettings.GameSettings.ColorGradingIntensity);

   canvas = IsNaN_Strict(canvas) ? 0.0 : canvas;
#if TONEMAP_TYPE <= 0
   float3 color = saturate(gamma_to_linear(max(0.0, canvas)));
#else
   float3 color = gamma_to_linear(max(0.0, canvas)) * LumaSettings.GameSettings.Exposure;
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      // Contrast is a power of the relative luminance around mid gray, and saturation scales the residual from it. Both are neutral at 1.
      [branch] if (LumaSettings.GameSettings.Contrast != 1.0)
      {
         color *= pow(max(GetLuminance(color, CS_BT709), FLT_MIN) / MidGray, LumaSettings.GameSettings.Contrast - 1.0);
      }
      [branch] if (LumaSettings.GameSettings.Saturation != 1.0)
      {
         color = Saturation(color, LumaSettings.GameSettings.Saturation, CS_BT709);
      }
      // The display map needs its input clipped at 0, so we do it here, after saturation
      const float paperWhite = max(GamePaperWhiteNits, 1.0); // The peak can't go below paper white (the curve needs it above 0.18)
      const float peak = max(PeakWhiteNits, paperWhite) / paperWhite;
      color = ReinhardExpandedBT709(max(0.0, color), peak);
   }
   else
   {
      color = GammaCanvasDisplayMapSDR(color);
   }
#endif
   return color;
}

void main(
    float2 uv : TEXCOORD0,
    float2 uv_nw : TEXCOORD1,
    float2 uv_ne : TEXCOORD2,
    float2 uv_sw : TEXCOORD3,
    float2 uv_se : TEXCOORD4,
    float2 texture_size : TEXCOORD5,
    out float4 o0 : SV_TARGET0,
    out float4 o1 : SV_TARGET1, // The vanilla canvas minus Luma's, and the contrast in alpha. o1 and o3 are for the feedback draws of the next frame
    out float4 o3 : SV_TARGET3, // The vanilla canvas. Both are unbound without feedback draws
    out float4 o4 : SV_TARGET4) // What the last frame's UI adds to o0 through the feedback, for frame generation. Unbound without it.
{
   const float4 center = s_TextureBase0.Sample(s_TextureBase0Smp, uv);
   float3 canvas = center.rgb;
   // CustomData1 is set if the scene is Luma's SMAA or upscaler output (see main.cpp), which is already antialiased
   [branch] if (LumaData.CustomData1 == 0 && (int)param2.y != 0)
   {
      const float2 nw = s_TextureBase0.Sample(s_TextureBase0Smp, uv_nw).yw;
      const float2 ne = s_TextureBase0.Sample(s_TextureBase0Smp, uv_ne).yw;
      const float2 sw = s_TextureBase0.Sample(s_TextureBase0Smp, uv_sw).yw;
      const float2 se = s_TextureBase0.Sample(s_TextureBase0Smp, uv_se).yw;
      const float alpha_max = max(max(max(nw.y, ne.y), max(sw.y, se.y)), center.w);
      const float alpha_min = min(min(min(nw.y, ne.y), min(sw.y, se.y)), center.w);

      // FXAA 2 on the green channel as luma, without its local contrast early out
      float2 dir = float2(-((nw.x + ne.x) - (sw.x + se.x)), (nw.x + sw.x) - (ne.x + se.x));
      const float dir_reduce = max((nw.x + ne.x + sw.x + se.x) * 0.03125, 0.0078125);
      const float rcp_dir_min = 1.0 / (min(abs(dir.x), abs(dir.y)) + dir_reduce);
      dir = clamp(dir * rcp_dir_min, -8.0, 8.0) / texture_size;

      const float3 rgb_a = s_TextureBase0.Sample(s_TextureBase0Smp, uv - dir / 6.0).rgb + s_TextureBase0.Sample(s_TextureBase0Smp, uv + dir / 6.0).rgb;
      const float3 rgb_b = s_TextureBase0.Sample(s_TextureBase0Smp, uv - dir * 0.5).rgb + s_TextureBase0.Sample(s_TextureBase0Smp, uv + dir * 0.5).rgb;
      canvas = AlphaCode(alpha_max) + AlphaCode(alpha_min) != 508 ? (rgb_a * 0.25 + rgb_b * 0.25) : canvas;
   }

   const float3 graded_canvas = ApplyGameContrast(canvas);
   const float3 color = GradeAndDisplayMap(canvas);
   o0.rgb = EncodeGammaCanvas(color, uv, LumaSettings.GameSettings.Dithering > 0.5);
   o0.a = 1.0;
   // This is without the UI paper white pre-scale and the dither, which the feedback sprite deals with itself. The three channels of the
   // contrast are equal, so one is enough.
   const float3 vanilla_canvas = saturate(graded_canvas);
   const float3 feedback_delta = vanilla_canvas - linear_to_gamma(max(0.0, color));
   o1 = float4(IsNaN_Strict(feedback_delta) ? 0.0 : feedback_delta, uRGB.g * 1.1);
   o3 = float4(vanilla_canvas, 1.0);
   o4 = float4(0.0, 0.0, 0.0, 1.0); // The alpha is the share of o0 that the sprites blended over it leave (see main.cpp)
   [branch] if (LumaData.CustomData2 != 0)
   {
      const float3 hudless_color = GradeAndDisplayMap(canvas - uiFeedback.Sample(s_TextureBase0Smp, uv).rgb);
      const float3 ui_echo = o0.rgb - EncodeGammaCanvas(hudless_color, uv, LumaSettings.GameSettings.Dithering > 0.5);
      o4.rgb = IsNaN_Strict(ui_echo) ? 0.0 : ui_echo;
   }
}
