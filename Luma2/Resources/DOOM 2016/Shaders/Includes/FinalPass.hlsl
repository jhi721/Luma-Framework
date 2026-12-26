// DOOM (2016), the final pass: the tonemapped canvas and the UI onto the swapchain image.
// The UI is a premultiplied sRGB layer that the game blends in linear space, then come the brightness slider, a film grain and the color
// blind modes. All of it is kept, on a canvas that goes above 1. The scene is scaled by game / UI paper white here, and the display
// composition by UI Paper White (UI_DRAW_TYPE 2), so each lands at its own white.
// The game has it as a pixel and as a compute shader ("r_asyncPostProcess"): define COMPUTE as 0 or 1 before this.
// "Luma_DOOM_Final.hlsl" is the same pass drawn by Luma: with LUMA_PASS 1 only the bindings are its own.
#ifndef DOOM_2016_FINAL_PASS_HLSL
#define DOOM_2016_FINAL_PASS_HLSL

#include "Includes/Common.hlsl"

#if LUMA_PASS
cbuffer FinalInputs : register(b0) // The game's two buffers, one after the other
{
   float4 PositionToViewTexture : packoffset(c0);
   float4 GammaParms : packoffset(c1);
   float4 UpsampleParms : packoffset(c2);
   float4 ResolutionScale : packoffset(c3);
   float4 RenderMode : packoffset(c4);
   float4 RandomInt : packoffset(c5);
}
#else
cbuffer freqHigh_ubo : register(b0)
{
   float4 PositionToViewTexture : packoffset(c0); // Size, 1 / size
   float4 GammaParms : packoffset(c1); // x: the brightness slider, an exponent
   float4 UpsampleParms : packoffset(c2); // x: color blind mode, w: grain
}

cbuffer freqLow_ubo : register(b1)
{
   float4 ResolutionScale : packoffset(c0); // w: 0 bicubic, 1 bilinear
   float4 RenderMode : packoffset(c1); // x: 0 normal, 2 with black bars, from 3 "classic", at 320x240
   float4 RandomInt : packoffset(c2);
}
#endif

GAME_TEXTURE(ViewColorMap, 2) // The canvas
GAME_TEXTURE(GuiMap, 3) // Zero where there is no UI, and without a source in Luma's pass

float3 SampleCanvas(float2 uv)
{
   return SAMPLE(ViewColorMap, ClampToScaled(uv, ResolutionScale.xy, 1.0 / PositionToViewTexture.xy)).rgb;
}

// A cubic B-spline in 4 bilinear taps: its weights are positive, so it doesn't overshoot
float3 SampleCanvasBicubic(float2 uv)
{
   const float2 size = PositionToViewTexture.xy;
   uv = uv * size + 0.5;
   const float2 base = floor(uv);
   const float2 a = frac(uv);
   const float2 w0 = (1.0 / 6.0) * (a * (a * (-a + 3.0) - 3.0) + 1.0);
   const float2 w1 = (1.0 / 6.0) * (a * a * (3.0 * a - 6.0) + 4.0);
   const float2 w2 = (1.0 / 6.0) * (a * (a * (-3.0 * a + 3.0) + 3.0) + 1.0);
   const float2 w3 = (1.0 / 6.0) * (a * a * a);
   const float2 g0 = w0 + w1;
   const float2 g1 = w2 + w3;
   const float2 uv0 = (base - 1.0 + w1 / g0 - 0.5) / size;
   const float2 uv1 = (base + 1.0 + w3 / g1 - 0.5) / size;
   return (SampleCanvas(uv0) * g0.x + SampleCanvas(float2(uv1.x, uv0.y)) * g1.x) * g0.y +
      (SampleCanvas(float2(uv0.x, uv1.y)) * g0.x + SampleCanvas(uv1) * g1.x) * g1.y;
}

// The color blind modes: a daltonization in an opponent space, then a simulation, both on the encoded values
float3 ApplyColorBlindMode(float3 color, float mode)
{
   static const float3x3 RGBToOpponent = float3x3(0.2814, 0.6938, 0.0638, -0.0971, 0.1458, -0.0250, -0.0930, -0.2529, 0.4665);
   static const float3x3 OpponentToRGB = float3x3(1.1677, -6.4315, -0.5044, 0.9014, 2.5970, 0.0159, 0.7214, 0.1257, 2.0517);
   float3 opponent = mul(RGBToOpponent, color);
   float3x3 simulation;
   if (mode == 1.0)
   {
      opponent.x -= opponent.y * 1.5;
      simulation = float3x3(0.20, 0.99, -0.19, 0.16, 0.79, 0.04, 0.01, -0.01, 1.0);
   }
   else if (mode == 2.0)
   {
      opponent.x -= opponent.y * 1.5;
      simulation = float3x3(0.43, 0.72, -0.15, 0.34, 0.57, 0.09, -0.02, 0.03, 1.0);
   }
   else
   {
      opponent.x -= (3.0 * opponent.z - opponent.y) * 0.25;
      simulation = float3x3(0.97, 0.11, -0.08, 0.02, 0.82, 0.16, -0.06, 0.88, 0.18);
   }
   return mul(simulation, mul(OpponentToRGB, opponent));
}

float3 FinalPass(float2 pixel)
{
   const float2 uv = pixel * PositionToViewTexture.zw;

   float3 scene;
   if (RenderMode.x < 3.0)
   {
      scene = lerp(SampleCanvasBicubic(uv), SampleCanvas(uv), ResolutionScale.w);
      if (RenderMode.x == 2.0 && (uv.y < 0.05 * ResolutionScale.y || uv.y > 0.95 * ResolutionScale.y))
      {
         scene = 0.0;
      }
   }
   else
   {
      const float2 classicSize = float2(320.0, 240.0);
      scene = SampleCanvas(floor(uv * classicSize + 0.5) / classicSize);
      scene = linear_to_sRGB_gamma(floor(gamma_sRGB_to_linear(scene, GCT_POSITIVE) * 512.0) / 512.0, GCT_POSITIVE);
   }

   // From here on 1 is the UI's paper white
   const float sceneWhite = GetSceneWhite();
   scene = max(0.0, scene) * sceneWhite;

   float4 gui = SAMPLE(GuiMap, uv / ResolutionScale.xy);
   gui.rgb = gamma_sRGB_to_linear(gui.rgb, GCT_NONE);
   if (RenderMode.x != 0.0)
   {
      gui.rgb = lerp(dot(gui.rgb, GameLuminance), gui.rgb, 0.9) * 0.9;
   }
   if (LumaSettings.GameSettings.HideGameplayUI > 0.5)
   {
      gui = 0.0;
   }
   float3 color = linear_to_sRGB_gamma(gamma_sRGB_to_linear(scene, GCT_NONE) * (1.0 - gui.a) + gui.rgb, GCT_NONE);

   // What follows was made for a white of 1: the pixel's own is the scene's or the UI's
   const float white = lerp(sceneWhite, 1.0, gui.a);
   color /= white;
   if (GammaParms.x != 1.0)
   {
      // The slider doesn't move white, so neither what is above it: the display map has placed that already
      color = color < 1.0 ? pow(color, GammaParms.x) : color;
   }
   if (UpsampleParms.w > 0.0)
   {
      const float2 grainUV = uv + float2(int2(RandomInt.xy) & 1023) / 1023.0;
      const float grain = frac(sin(grainUV.x + grainUV.y * 521.0) * 493013.0) * 2.0 - 1.0;
      color += grain * saturate(1.0 - dot(color, GameLuminance)) * UpsampleParms.w;
      color = TONEMAP_TYPE >= 1 ? max(0.0, color) : saturate(color);
   }
   if (UpsampleParms.x == 1.0 || UpsampleParms.x == 2.0 || UpsampleParms.x == 3.0)
   {
      color = ApplyColorBlindMode(color, UpsampleParms.x);
   }
   if (TONEMAP_TYPE <= 0)
   {
      color = saturate(color); // As the game's 8 bit swapchain
   }
   color *= white;

   if (TONEMAP_TYPE >= 1 && LumaSettings.GameSettings.Dithering > 0.5)
   {
#if COMPUTE
      // It writes an R11G11B10_FLOAT image, that a copy brings to the swapchain. Not the tonemap's pattern: the game's canvas has that one already.
      color = DitherCanvas(color, frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715)))));
#else
      ApplyOutputDithering(color, uv, true, LumaSettings.DisplayMode != 0, LumaSettings.UIPaperWhiteNits);
#endif
   }
   // UI added over a highlight and the color blind modes can go past the peak, the latter below 0 too
   const float peak = max(GetGammaCanvasPeak(LumaSettings.UIPaperWhiteNits), 1.0);
   return IsNaN_Strict(color) ? 0.0 : clamp(color, 0.0, peak);
}

#endif // DOOM_2016_FINAL_PASS_HLSL
