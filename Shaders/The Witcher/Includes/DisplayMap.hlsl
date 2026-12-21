// The frame to the display (see "GammaCanvasDisplayMap"). SDR displays roll it off to 1.
// It runs where the GUI starts ("Luma_Witcher_DisplayMap.hlsl"), so the game's gamma slider and Exposure reach the scene only, and the
// output is pre-scaled for UI_DRAW_TYPE 2. Frames without a world run it in the present blit on the whole frame, where the UI stays
// under 1 and the map is the identity within 1%.
// Adapted from the Resident Evil 4 (2005) mod's "DisplayMap.hlsl".
#ifndef LUMA_WITCHER_DISPLAY_MAP
#define LUMA_WITCHER_DISPLAY_MAP

#include "../../Includes/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap, GammaCanvasDisplayMapSDR, EncodeGammaCanvas

// "canvas" is gamma encoded, 1 = paper white (VANILLA_ENCODING_TYPE 1)
float3 DisplayMapCanvas(float3 canvas, float2 uv)
{
   canvas = IsNaN_Strict(canvas) ? 0.0 : canvas;
   // The game's gamma slider, per channel as its GDI ramp (identity at 1), vanilla included: main.cpp swallows the ramp
   canvas = pow(max(0.0, canvas), LumaSettings.GameSettings.GammaRampExponent);
#if TONEMAP_TYPE <= 0
   // Vanilla: the 8 bit back buffer clipped the frame at 1
   float3 color = saturate(gamma_to_linear(canvas));
#else
   float3 color = gamma_to_linear(canvas) * LumaSettings.GameSettings.Exposure;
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

#endif // LUMA_WITCHER_DISPLAY_MAP
