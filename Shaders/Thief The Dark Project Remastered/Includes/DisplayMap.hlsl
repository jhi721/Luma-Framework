// The canvas to the display (see "GammaCanvasDisplayMap"), pre-scaled for the UI paper white. SDR displays roll it off to 1.
// It runs where the scene ends, in DarkCC before the HUD. Adapted from the Kung Fu Panda mod's "KFP_DisplayMap.hlsl", without its
// gamma ramp.
#ifndef LUMA_THIEF_DISPLAY_MAP
#define LUMA_THIEF_DISPLAY_MAP

#include "../../Includes/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap, GammaCanvasDisplayMapSDR, EncodeGammaCanvas

// 1 = Luma (HDR display map, SDR rolloff), 0 = vanilla clipped canvas.
#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

// "canvas": gamma encoded, 1 = paper white (gamma 2.2 display, VANILLA_ENCODING_TYPE 1)
float3 DisplayMapCanvas(float3 canvas, float2 uv)
{
   canvas = IsNaN_Strict(canvas) ? 0.0 : canvas;
#if TONEMAP_TYPE <= 0
   // Vanilla: the 8 bit back buffer clipped the frame at 1 before the HUD blended on it
   float3 color = saturate(gamma_to_linear(max(0.0, canvas)));
#else
   float3 color = gamma_to_linear(max(0.0, canvas)) * LumaSettings.GameSettings.Exposure;
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      color = GammaCanvasDisplayMap(color, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.HighlightsDesaturation, 1.0);
   }
   else
   {
      color = GammaCanvasDisplayMapSDR(color);
   }
#endif
   return EncodeGammaCanvas(color, uv, LumaSettings.GameSettings.Dithering > 0.5);
}

#endif // LUMA_THIEF_DISPLAY_MAP
