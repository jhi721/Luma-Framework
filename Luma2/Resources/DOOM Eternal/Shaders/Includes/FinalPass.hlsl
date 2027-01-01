// DOOM Eternal, "computeviewcolorupsample", the final pass: the canvas and the UI onto the swapchain image. The game scales the canvas to the
// output's size, sharpens it, applies the screens of the retro render modes and the color blind modes, blends the UI, a premultiplied sRGB layer,
// in linear space, then come the brightness slider and a film grain. All of it is kept, on a canvas that goes above 1, but for the slider, which
// only moves the vanilla tonemap's image, and the sharpening: around a highlight it leaves dark outlines, so Luma's canvas gets RCAS instead.
// The scene is scaled by game / UI paper white here, and the display composition by UI Paper White (UI_DRAW_TYPE 2), so each lands at its own white.
// The game's own HDR (bits 0 to 3 of its flags) is left out: Luma replaces it. NVIDIA's and AMD's sets have the same shader.
// "Luma_DoomEternal_Hudless.hlsl" is the same pass drawn by Luma: with HUDLESS 1 the image has no UI, and the bindings are Luma's.
#ifndef DOOM_ETERNAL_FINAL_PASS_HLSL
#define DOOM_ETERNAL_FINAL_PASS_HLSL

#include "Includes/Common.hlsl"
#include "Includes/Effects/RCAS.hlsl"

// Luma's pass has the first 160 bytes of each of the game's two buffers as one
cbuffer viewUniforms : register(b0, space0)
{
   float4 ProjectionMatrixZ;
   float4 ProjectionMatrixY;
   float4 RenderViewSize;
   float CustomViewProjectionDepthRangeNDC;
   float CustomViewProjectionDepthBias;
   float FrustumVecTL_X;
   float FrustumVecTL_Y;
   float FrustumVecTL_Z;
   float FrustumVecDirX_X;
   float FrustumVecDirX_Y;
   float FrustumVecDirX_Z;
   float FrustumVecDirY_X;
   float FrustumVecDirY_Y;
   float FrustumVecDirY_Z;
   float GlobalViewOrigin_X;
   float GlobalViewOrigin_Y;
   float GlobalViewOrigin_Z;
   float GlobalViewOriginDeltaToPrev_X;
   float GlobalViewOriginDeltaToPrev_Y;
   float GlobalViewOriginDeltaToPrev_Z;
   float LightGridBounds;
   uint LightGridCascades;
   float LightGridResolution_X;
   float LightGridResolution_Y;
   float LightGridResolution_Z;
   float HDRDisplayMinStops;
   float HDRDisplayMidPoint;
   float HDRDisplayMaxStops;
   uint RenderMode; // 5 to 8 have a screen's pattern
   float ForceSubpixelOffset; // For screenshots of many frames: no grain
#if !HUDLESS
}

cbuffer instanceUniforms : register(b0, space1)
{
#endif
   float4 UpsampleSourceOffset; // In Luma's buffer at byte 160, after 4 unused ones. Offset, scale: a pixel to the canvas' uv
   float4 PositionToViewTexture; // zw: 1 / size
   float4 UpsampleSourceImageParms; // xy: the canvas' size
   float4 UpsampleParms; // x: color blind mode, z: sharpening (1 = none, below it softer; the game's canvas alone), w: grain
   float4 VHSParms2;
   float4 VHSParms0;
   float4 RandomIntInstance;
   float4 UpsampleTargetOffset;
   float ToneMapFlags;
   float ColorBlindIntensity;
   float ColorBlindCorrectionStrength;
   float ColorBlindContrast;
   float ColorBlindBrightness;
   float Gamma; // The brightness slider ("r_gamma"), as 1 / its value. Its default is 1.2.
}

#if HUDLESS
SamplerState LinearClampSampler : register(s0);
SamplerState NearestClampSampler : register(s1);
Texture2D<float4> ViewColorMap : register(t0); // The canvas
Texture2D<float4> GuiMap : register(t0); // Of the pass for the UI's alpha, which doesn't read the canvas
#else
SamplerState LinearClampSampler : register(s3, space0);
SamplerState NearestClampSampler : register(s4, space0);
Texture2D<float4> ViewColorMap : register(t3, space1); // The canvas
Texture2D<float4> GuiMap : register(t4, space1);
#endif
Texture2D<float2> UnusedMotionVectors : register(t31, space1); // Only read with dynamic sharpening, which is off

// A cubic B-spline in four samples, a low pass: the game sharpens with what it takes away
float3 SampleLowPass(float2 uv)
{
   const float2 position = uv * UpsampleSourceImageParms.xy + 0.5;
   const float2 texel = floor(position);
   const float2 f = frac(position);
   const float2 w0 = (f * (f * (3.0 - f) - 3.0) + 1.0) / 6.0;
   const float2 w1 = (f * f * (3.0 * f - 6.0) + 4.0) / 6.0;
   const float2 w2 = (f * (f * (3.0 - 3.0 * f) + 3.0) + 1.0) / 6.0;
   const float2 w3 = f * f * f / 6.0;
   const float2 g0 = w0 + w1;
   const float2 g1 = w2 + w3;
   const float2 uv0 = (texel - 1.5 + w1 / g0) / UpsampleSourceImageParms.xy;
   const float2 uv1 = (texel + 0.5 + w3 / g1) / UpsampleSourceImageParms.xy;
   const float3 top = ViewColorMap.SampleLevel(LinearClampSampler, uv0, 0.0).rgb * g0.x + ViewColorMap.SampleLevel(LinearClampSampler, float2(uv1.x, uv0.y), 0.0).rgb * g1.x;
   const float3 bottom = ViewColorMap.SampleLevel(LinearClampSampler, float2(uv0.x, uv1.y), 0.0).rgb * g0.x + ViewColorMap.SampleLevel(LinearClampSampler, uv1, 0.0).rgb * g1.x;
   return top * g0.y + bottom * g1.y;
}

// RCAS on Luma's canvas, before the scaling to the output's size, so on the canvas' own pixels
float3 SampleSharpenedCanvas(float2 uv, float sharpness)
{
   uint2 size;
   ViewColorMap.GetDimensions(size.x, size.y);
   const int2 last = int2(size) - 1;
   const float peak = max(GetGammaCanvasPeak(LumaSettings.GamePaperWhiteNits), 1.0);
   const float2 position = uv * size - 0.5;
   [branch] if (all(abs(position - round(position)) < 1.0 / 256.0)) // A sampler's precision. Every pixel without scaling.
   {
      return RCAS(clamp(int2(round(position)), 0, last), 0, last, sharpness, ViewColorMap, UnusedMotionVectors, peak).rgb;
   }
   const float2 a = frac(position);
   float3 color = 0.0;
   [unroll] for (uint i = 0; i < 4; i++)
   {
      const uint2 offset = uint2(i & 1, i >> 1);
      const float2 weight = lerp(1.0 - a, a, float2(offset));
      color += RCAS(clamp(int2(floor(position)) + int2(offset), 0, last), 0, last, sharpness, ViewColorMap, UnusedMotionVectors, peak).rgb * weight.x * weight.y;
   }
   return color;
}

// A screen's color stripes, one of three brighter
float3 GetStripe(float position)
{
   return position < 0.333 ? float3(1.5, 0.5, 0.5) : (position < 0.666 ? float3(0.5, 1.5, 0.5) : float3(0.5, 0.5, 1.5));
}

// Every other row is shifted by half a stripe
float3 GetShadowMask(float2 position)
{
   position = floor(position * float2(1.0, 0.5));
   return GetStripe(frac((position.x + position.y * 3.0) / 6.0));
}

// Darkens every other line
float GetScanlines(float position, float strength)
{
   return lerp(1.0, position - 2.0 * floor(position / 2.0), strength);
}

float3 ApplyScreenPattern(float3 color, uint2 pixel, float dotDistance)
{
   if (RenderMode == 5)
   {
      const float scale = 1.0 / VHSParms2.x;
      const float2 position = float2(pixel) * scale;
      color *= lerp(1.0, VHSParms0.y == 0.0 ? GetShadowMask(position) : GetStripe(frac(position.x / 3.0)), VHSParms0.x);
      color *= GetScanlines(position.y, VHSParms0.z);
   }
   else if (RenderMode == 7)
   {
      color *= GetScanlines(float(pixel.y) * 0.25, 0.25) * GetScanlines(float(pixel.x) * 0.25, 0.25);
   }
   else if (RenderMode == 6)
   {
      color *= lerp(1.0, GetShadowMask(float2(pixel) * 0.5), 0.75) * GetScanlines(float(pixel.y) * 0.5, 1.0);
   }
   else if (RenderMode == 8) // Dots, larger where the picture is brighter
   {
      const float size = clamp(dot(linear_to_sRGB_gamma(saturate(color), GCT_NONE), BT709Weights), 0.175, 0.3);
      const float coverage = smoothstep(0.9, 0.2, saturate(dotDistance / size)) * 0.5;
      color = lerp(color * coverage * 8.0, float3(80.0, 180.0, 61.0) / 255.0 * coverage, 0.35);
   }
   return color;
}

// Moves what the eye doesn't see to the other two channels. "white": where the game clips it.
float3 ApplyColorBlindMode(float3 color, float mode, float white)
{
   static const float3x3 RGBToLMS = float3x3(0.31399021, 0.63951296, 0.04649755, 0.15537241, 0.75789446, 0.08670142, 0.01775239, 0.10944209, 0.87256920);
   static const float3x3 LMSToRGB = float3x3(5.47221184, -4.64196014, 0.16963708, -1.12524188, 2.29317093, -0.16789520, 0.02980165, -0.19318072, 1.16364789);
   color = (color - 0.5) * lerp(0.75, 1.5, ColorBlindContrast) + ColorBlindBrightness;
   const float3 lms = mul(RGBToLMS, color);
   float3 simulated = lms;
   float3 shift = 0.0;
   if (mode == 1.0)
   {
      simulated.x = dot(lms, float3(0.0, 1.05118299, -0.05116099));
      const float3 lost = color - mul(LMSToRGB, simulated);
      shift = float3(0.0, lost.x * ColorBlindIntensity + lost.yz);
   }
   else if (mode == 2.0)
   {
      simulated.y = dot(lms, float3(0.95130920, 0.0, 0.04866992));
      const float3 lost = color - mul(LMSToRGB, simulated);
      shift = float3(lost.y * ColorBlindIntensity + lost.x, 0.0, lost.y * ColorBlindIntensity + lost.z);
   }
   else if (mode == 3.0)
   {
      simulated.z = dot(lms, float3(-0.86744738, 1.86727095, 0.0));
      const float3 lost = color - mul(LMSToRGB, simulated);
      shift = float3(lost.z * ColorBlindIntensity + lost.xy, 0.0);
   }
   return lerp(color, clamp(color + shift, 0.0, white), ColorBlindCorrectionStrength);
}

// The UI as the game draws it: sRGB codes, premultiplied. Alpha: how much of the scene it covers.
float4 SampleGui(float2 uv, bool isVideo)
{
   [branch] if (LumaSettings.GameSettings.HideGameplayUI > 0.5 && !isVideo)
   {
      return 0.0;
   }
   return GuiMap.SampleLevel(NearestClampSampler, uv, 0.0);
}

// In linear, times the white it's shown at
float4 DecodeGui(float4 gui, bool isVideo, float white)
{
   if (isVideo && TONEMAP_TYPE >= 1)
   {
      // No-op in SDR output (peak == paper white)
      const float3 video = VideoAutoHDR(gamma_to_linear(gui.rgb, GCT_NONE), LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
      gui.rgb = linear_to_gamma(max(0.0, video), GCT_NONE);
   }
   gui.rgb = gamma_sRGB_to_linear(gui.rgb * white, GCT_NONE);
   return gui;
}

// The target's pixel that a thread writes
int2 GetTargetPixel(uint3 id)
{
   return int2(UpsampleTargetOffset.xy / UpsampleTargetOffset.zw) + int2(id.xy);
}

// Of the output, and of the UI
float2 GetOutputUV(uint3 id)
{
   return PositionToViewTexture.zw * (float2(id.xy) + 0.5);
}

float3 FinalPass(uint3 id)
{
   const float2 uv = GetOutputUV(id);
   float2 canvasUV = uv; // The game's too: without its source offset, which only render mode 8 uses
   float dotDistance = 0.0;
   if (RenderMode == 8)
   {
      const float2 center = floor(float2(id.xy) / 6.0) * 6.0 + 3.0;
      dotDistance = distance(center, float2(id.xy)) / 6.0 * 0.5;
      canvasUV = center * UpsampleSourceOffset.zw;
   }

   const float4 canvas = ViewColorMap.SampleLevel(LinearClampSampler, canvasUV, 0.0);
   const bool isExtended = canvas.a > (1.0 + EXTENDED_CANVAS_ALPHA) / 2.0;
   float3 scene = canvas.rgb;
   [branch] if (isExtended)
   {
      [branch] if (LumaSettings.GameSettings.RCASSharpness > 0.0)
      {
         scene = SampleSharpenedCanvas(canvasUV, LumaSettings.GameSettings.RCASSharpness);
      }
   }
   else if (UpsampleParms.z != 1.0)
   {
      scene = lerp(SampleLowPass(canvasUV), scene, UpsampleParms.z);
   }
   scene = isExtended ? max(0.0, scene) : saturate(scene);
   [branch] if (RenderMode >= 5 || UpsampleParms.x > 0.0)
   {
      float3 light = ApplyScreenPattern(gamma_sRGB_to_linear(scene, GCT_NONE), id.xy, dotDistance);
      if (UpsampleParms.x > 0.0)
      {
         light = ApplyColorBlindMode(light, UpsampleParms.x, isExtended ? FLT_MAX : 1.0);
      }
      scene = linear_to_sRGB_gamma(light, GCT_NONE);
   }

   // From here on 1 is the UI's paper white
   const float sceneWhite = GetSceneWhite();
   scene *= sceneWhite;
   const bool isVideo = LumaSettings.GameSettings.IsVideo > 0.5;
   const float guiWhite = isVideo ? sceneWhite : 1.0;
#if HUDLESS
   const float4 gui = 0.0;
#else
   const float4 gui = DecodeGui(SampleGui(uv, isVideo), isVideo, guiWhite);
#endif
   float3 color = linear_to_sRGB_gamma(gamma_sRGB_to_linear(scene, GCT_NONE) * (1.0 - gui.a) + gui.rgb, GCT_NONE);

   // What follows was made for a white of 1: the pixel's own is the scene's or the UI's
   const float white = lerp(sceneWhite, guiWhite, gui.a);
   color /= white;
   const float gamma = TONEMAP_TYPE >= 1 ? 1.0 / 1.2 : Gamma; // Luma's image is always at the slider's default, wherever the player left it
   if (gamma != 1.0)
   {
      // It doesn't move white, so neither what Luma's canvas has above it: the display map has placed that already
      color = isExtended && color >= 1.0 ? color : pow(max(0.0, color), gamma);
   }
   if (UpsampleParms.w > 0.0 && ForceSubpixelOffset == 0.0)
   {
      const float2 grainUV = uv + float2(int2(RandomIntInstance.xy) & 1023) / 1023.0;
      const float grain = frac(sin(grainUV.x + grainUV.y * 521.0) * 493013.0) * 2.0 - 1.0;
      color += grain * saturate(1.0 - dot(color, BT709Weights)) * UpsampleParms.w;
   }
   if (TONEMAP_TYPE <= 0)
   {
      color = saturate(color); // As the game's 8 bit swapchain
   }
   color *= white;

   [branch] if (TONEMAP_TYPE >= 1 && LumaSettings.GameSettings.Dithering > 0.5)
   {
      ApplyOutputDithering(color, uv, true, LumaSettings.DisplayMode != 0, LumaSettings.UIPaperWhiteNits);
   }
   // UI added over a highlight, the sharpening and the color blind modes can go past the peak, the latter below 0 too
   const float peak = max(GetGammaCanvasPeak(LumaSettings.UIPaperWhiteNits), 1.0);
   return IsNaN_Strict(color) ? 0.0 : clamp(color, 0.0, peak);
}

#endif // DOOM_ETERNAL_FINAL_PASS_HLSL
