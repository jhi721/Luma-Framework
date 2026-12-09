// The canvas to the display (see "GammaCanvasDisplayMap"), pre-scaled for the UI paper white. SDR displays keep the vanilla canvas.
// Where the scene ends, before the UI (Luma_KFP_DisplayMap), or in the present blit when it didn't run (KFP_Present.hlsl).
// Adapted from the Dead Space Trilogy mod's DS_DisplayMap.hlsl (its Dead Space 1 path, without the uber post's LUT hue flag).
#ifndef LUMA_KFP_DISPLAY_MAP
#define LUMA_KFP_DISPLAY_MAP

#include "../../Includes/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap, EncodeGammaCanvas

// "canvas": gamma encoded, 1 = paper white (gamma 2.2 display, VANILLA_ENCODING_TYPE 1)
float3 DisplayMapCanvas(float3 canvas, float2 uv)
{
   canvas = IsNaN_Strict(canvas) ? 0.0 : canvas;
   // The game's brightness slider, per channel as its gamma ramp (identity at 1); what draws after the map (UI, video) is left out
   canvas = sign(canvas) * pow(abs(canvas), LumaSettings.GameSettings.GammaRampExponent);
   float3 color = gamma_to_linear(max(0.0, canvas)) * LumaSettings.GameSettings.Exposure;
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      color = GammaCanvasDisplayMap(color, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.HighlightsDesaturation, 1.0);
   }
   else
   {
      // SDR: the 8 bit back buffer clipped the frame before the UI blended on it
      color = saturate(color);
   }
   return EncodeGammaCanvas(color, uv, LumaSettings.GameSettings.Dithering > 0.5);
}

#endif // LUMA_KFP_DISPLAY_MAP
