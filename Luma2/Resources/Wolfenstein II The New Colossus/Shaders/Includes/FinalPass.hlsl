// Wolfenstein II, "viewcolorupsample", the final pass: the tonemapped canvas and the UI onto the swapchain image. The UI is a premultiplied
// sRGB layer that the game blends in linear space, then come the brightness slider, a film grain and the color blind modes. All of it is kept,
// on a canvas that goes above 1. The scene is scaled by game / UI paper white here, and the display composition by UI Paper White
// (UI_DRAW_TYPE 2), so each lands at its own white.
// The game has it as a compute shader, and as a pixel shader for the fullscreen videos.
// "Luma_Wolfenstein2_Hudless.hlsl" is the same pass drawn by Luma: with HUDLESS 1 it has no UI, and Luma's bindings.
#ifndef WOLFENSTEIN_II_FINAL_PASS_HLSL
#define WOLFENSTEIN_II_FINAL_PASS_HLSL

#include "Includes/Common.hlsl"
#include "Includes/Effects/RCAS.hlsl"

// Luma's pass has the game's two buffers as one
cbuffer _viewUniforms_ubo : register(b0, space0)
{
   float4 ResolutionScale;
   float4 UpsampleParms; // x: color blind mode, z: the game's sharpening, which RCAS replaces, w: grain
   float4 GammaParms; // x: the brightness slider, an exponent
#if !HUDLESS
}

cbuffer _instanceUniforms_ubo : register(b0, space1)
{
#endif
   float4 UpsampleOffset; // Offset, scale
   float4 PositionToViewTexture; // zw: 1 / size
   float4 UpsampleSourceParms; // Width twice (a mistake of the game's), 1 / size
   float4 RandomInt;
}

#if HUDLESS
Texture2D<float4> ViewColorMap : register(t0); // The canvas
SamplerState ViewColorMap_sampler : register(s0); // Linear, clamps
#else
GAME_TEXTURE(ViewColorMap, 1, 1) // The canvas
GAME_TEXTURE(GuiMap, 1, 2) // Zero where there is no UI
#endif
Texture2D<float2> UnusedMotionVectors : register(t31, space1); // Only read with dynamic sharpening, which is off

float3 SampleCanvas(float2 uv)
{
   return SAMPLE(ViewColorMap, ClampToScaled(uv, ResolutionScale.xy, UpsampleSourceParms.zw)).rgb;
}

// RCAS, before the scaling to the output's size, so on the canvas' own pixels
float3 SampleSharpenedCanvas(float2 uv)
{
   const float sharpness = LumaSettings.GameSettings.RCASSharpness;
   [branch] if (sharpness <= 0.0)
   {
      return SampleCanvas(uv);
   }
   uint2 size;
   ViewColorMap.GetDimensions(size.x, size.y);
   const int2 last = int2(size * ResolutionScale.xy + 0.01) - 1; // The game truncates
   const float peak = TONEMAP_TYPE >= 1 ? GetGammaCanvasPeak(LumaSettings.GamePaperWhiteNits) : 1.0;
   [branch] if (all(ResolutionScale.xy >= 1.0))
   {
      return RCAS(int2(uv * size), 0, last, sharpness, ViewColorMap, UnusedMotionVectors, peak).rgb;
   }
   const float2 position = uv * size - 0.5;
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
   const float2 canvasUV = uv * ResolutionScale.xy;

   float3 scene = SampleSharpenedCanvas(canvasUV);

   // From here on 1 is the UI's paper white
   const float sceneWhite = GetSceneWhite();
   scene = max(0.0, scene) * sceneWhite;

#if HUDLESS
   float4 gui = 0.0;
#else
   float4 gui = SAMPLE(GuiMap, uv);
#endif
   const bool isVideo = LumaSettings.GameSettings.IsVideo > 0.5;
   if (isVideo && TONEMAP_TYPE >= 1)
   {
      // No-op in SDR output (peak == paper white)
      const float3 video = VideoAutoHDR(gamma_to_linear(gui.rgb, GCT_NONE), LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
      gui.rgb = linear_to_gamma(max(0.0, video), GCT_NONE);
   }
   const float guiWhite = isVideo ? sceneWhite : 1.0;
   gui.rgb = gamma_sRGB_to_linear(gui.rgb * guiWhite, GCT_NONE);
   if (LumaSettings.GameSettings.HideGameplayUI > 0.5 && !isVideo)
   {
      gui = 0.0;
   }
   float3 color = linear_to_sRGB_gamma(gamma_sRGB_to_linear(scene, GCT_NONE) * (1.0 - gui.a) + gui.rgb, GCT_NONE);

   // What follows was made for a white of 1: the pixel's own is the scene's or the UI's
   const float white = lerp(sceneWhite, guiWhite, gui.a);
   color /= white;
   if (GammaParms.x != 1.0)
   {
      // The slider doesn't move white, so neither what is above it: the display map has placed that already
      color = color < 1.0 ? pow(color, GammaParms.x) : color;
   }
   if (UpsampleParms.w > 0.0)
   {
      const float2 grainUV = UpsampleOffset.xy + UpsampleOffset.zw * pixel + float2(int2(RandomInt.xy) & 1023) / 1023.0;
      const float grain = frac(sin(grainUV.x + grainUV.y * 521.0) * 493013.0) * 2.0 - 1.0;
      color += grain * saturate(1.0 - dot(color, BT709Weights)) * UpsampleParms.w;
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

   [branch] if (TONEMAP_TYPE >= 1 && LumaSettings.GameSettings.Dithering > 0.5)
   {
      ApplyOutputDithering(color, uv, true, LumaSettings.DisplayMode != 0, LumaSettings.UIPaperWhiteNits);
   }
   // UI added over a highlight and the color blind modes can go past the peak, the latter below 0 too
   const float peak = max(GetGammaCanvasPeak(LumaSettings.UIPaperWhiteNits), 1.0);
   return IsNaN_Strict(color) ? 0.0 : clamp(color, 0.0, peak);
}

#endif // WOLFENSTEIN_II_FINAL_PASS_HLSL
