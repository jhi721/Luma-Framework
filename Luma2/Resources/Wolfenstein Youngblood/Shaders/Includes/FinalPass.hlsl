// Wolfenstein: Youngblood, "viewcolorupsample", the final pass: the tonemapped canvas and the UI onto the swapchain image. The UI is a
// premultiplied sRGB layer that the game blends in linear space, with a chromatic aberration in the journal. Then come the brightness slider, a
// film grain, the color blind modes and the cutscenes' fade to black. All of it is kept, on a canvas that goes above 1. The scene is scaled by
// game / UI paper white here, and the display composition by UI Paper White (UI_DRAW_TYPE 2), so each lands at its own white.
// The game has it as a pixel shader, and as a compute shader for its asynchronous post process.
// "Luma_Youngblood_Hudless.hlsl" is the same pass drawn by Luma: with HUDLESS 1 it has no UI, and Luma's bindings.
#ifndef YOUNGBLOOD_FINAL_PASS_HLSL
#define YOUNGBLOOD_FINAL_PASS_HLSL

#include "Includes/Common.hlsl"
#include "Includes/Effects/RCAS.hlsl"

// Luma's pass has the game's two buffers as one
cbuffer _viewUniforms_ubo : register(b0, space0)
{
   float4 ResolutionScale;
   float4 UpsampleParms; // x: color blind mode, z: the game's sharpening, which RCAS replaces, w: grain
   float4 ChromaticAberrationScale; // x: of the UI, 0 = none
   float4 ChromaticAberrationCurve; // x: of the UI, y: the cutscenes' fade, 1 = black
   float4 GammaParms; // x: the brightness slider, an exponent
#if !HUDLESS
}

cbuffer _instanceUniforms_ubo : register(b0, space1)
{
#endif
   float4 UpsampleOffset; // Offset, scale: a view smaller than the image is in its middle
   float4 PositionToViewTexture; // zw: 1 / size
   float4 UpsampleSourceParms; // Size, 1 / size
   float4 AspectModifier; // Offset, scale: the bars around the UI's 3D models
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
   [branch] if (all(ResolutionScale.xy >= 1.0) && all(UpsampleOffset.xy == 0.0) && all(AspectModifier == float4(0.0, 0.0, 1.0, 1.0)))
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

#if !HUDLESS
// The UI in linear, times the white it's shown at. Alpha: how much of the scene it covers.
float4 SampleGui(float2 uv, bool isVideo, float white)
{
   float4 gui = SAMPLE(GuiMap, saturate(uv));
   if (isVideo && TONEMAP_TYPE >= 1)
   {
      // No-op in SDR output (peak == paper white)
      const float3 video = VideoAutoHDR(gamma_to_linear(gui.rgb, GCT_NONE), LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
      gui.rgb = linear_to_gamma(max(0.0, video), GCT_NONE);
   }
   gui.rgb = gamma_sRGB_to_linear(gui.rgb * white, GCT_NONE);
   return gui;
}

// The journal's: five taps on a line through the screen's center, from red to blue. A lens is behind the picture, so AutoHDR is within the taps.
float4 SampleAberratedGui(float2 uv, bool isVideo, float white)
{
   static const float3 Weights[5] = {float3(0.5, 0.0, 0.0), float3(0.3, 0.25, 0.0), float3(0.2, 0.5, 0.2), float3(0.0, 0.25, 0.3), float3(0.0, 0.0, 0.5)};
   const float strength = 1.0 - ChromaticAberrationScale.x;
   const float curve = 1.0 / max(1.0 - ChromaticAberrationCurve.x, 1e-6);
   const float2 direction = uv - 0.5;
   const float radius = length(direction); // 0 in the middle of an odd size, where the game divides by it
   const float2 shift = direction * ((1.0 - strength * strength) * 100.0 * PositionToViewTexture.z * pow(radius, curve) / max(radius, 1e-6));
   float4 color = 0.0;
   [unroll] for (uint i = 0; i < 5; i++)
   {
      const float4 gui = SampleGui(uv + shift * (float(i) * 0.5 - 1.0), isVideo, white);
      color += gui * float4(Weights[i], 0.2);
   }
   return color;
}
#endif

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
   const float2 canvasUV = ((uv + UpsampleOffset.xy) * AspectModifier.zw + AspectModifier.xy) * ResolutionScale.xy;
   const float2 canvasEnd = (UpsampleOffset.zw * AspectModifier.zw + AspectModifier.xy * 2.0) * ResolutionScale.xy;

   float3 scene = 0.0;
   [branch] if (all(canvasUV >= 0.0) && all(canvasUV <= canvasEnd))
   {
      scene = SampleSharpenedCanvas(canvasUV);
   }

   // From here on 1 is the UI's paper white
   const float sceneWhite = GetSceneWhite();
   scene = max(0.0, scene) * sceneWhite;

   const bool isVideo = LumaSettings.GameSettings.IsVideo > 0.5;
   const float guiWhite = isVideo ? sceneWhite : 1.0;
   float4 gui = 0.0;
#if !HUDLESS
   [branch] if (LumaSettings.GameSettings.HideGameplayUI <= 0.5 || isVideo)
   {
      [branch] if (ChromaticAberrationScale.x > 0.0)
      {
         gui = SampleAberratedGui(uv, isVideo, guiWhite);
      }
      else
      {
         gui = SampleGui(uv, isVideo, guiWhite);
      }
   }
#endif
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
   color *= 1.0 - ChromaticAberrationCurve.y; // Before the clamps: what the color blind modes put above 1 fades from there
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

#endif // YOUNGBLOOD_FINAL_PASS_HLSL
