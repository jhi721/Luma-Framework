// The frame to the display (see "GammaCanvasDisplayMap"), in the outer clips: the last pass with the scene alone, before FXAA and the
// GUI. SDR displays roll it off to 1.
// The scene there is S, linear in the game's 2.0 power encoding (the RGBA8 canvas stores sqrt(S)), and the display decodes the canvas
// with 2.2: linear light is gamma_to_linear(sqrt(S)).
#ifndef LUMA_REHD_DISPLAY_MAP
#define LUMA_REHD_DISPLAY_MAP

#include "../../Includes/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap, GammaCanvasDisplayMapSDR, EncodeGammaCanvas

// S to the canvas the rest of the chain (FXAA, GUI, copies) reads as vanilla's sqrt(saturate(S))
float3 DisplayMapScene(float3 scene, float2 uv)
{
#if TONEMAP_TYPE <= 0
   return sqrt(saturate(scene));
#else
   scene = IsNaN_Strict(scene) ? 0.0 : max(scene, 0.0);
   float3 color = gamma_to_linear(sqrt(scene)) * LumaSettings.GameSettings.Exposure;
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      color = GammaCanvasDisplayMap(color, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.HighlightsDesaturation);
   }
   else
   {
      color = GammaCanvasDisplayMapSDR(color);
   }
   return EncodeGammaCanvas(color, uv, LumaSettings.GameSettings.Dithering > 0.5);
#endif
}

// FXAA3's edge metric, which vanilla writes to alpha: the BT.601 weighted sum of the clipped S (the squared canvas)
float CanvasEdgeMetric(float3 canvas)
{
   const float3 clipped = saturate(canvas);
   return dot(clipped * clipped, float3(0.299, 0.587, 0.114));
}

#endif // LUMA_REHD_DISPLAY_MAP
