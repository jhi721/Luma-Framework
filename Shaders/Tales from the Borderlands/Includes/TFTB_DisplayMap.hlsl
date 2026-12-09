// Maps the canvas to the display (see "GammaCanvasDisplayMap"), pre-scaled for the UI paper white. It maps the frame after
// the AA slot (the game's SMAA or its AA-off pass-through) and before the UI ("Luma_TFTB_DisplayMap"). When that didn't run, it maps the
// whole frame in dgVoodoo's present blit ("TFTB_Present_0x880A17D3") or where the game copies the frame into the swap chain
// ("OverrideCopyResource" in main.cpp).
// Adapted from the Kung Fu Panda mod's "KFP_DisplayMap.hlsl" (without the gamma ramp, as the game doesn't call "SetGammaRamp") and the
// Resident Evil 4 (2005) mod's "DisplayMap.hlsl" ("TONEMAP_TYPE" 0).
// SDR mode stays vanilla apart from "Exposure": no rolloff, and the post curves aren't extended.
#ifndef LUMA_TFTB_DISPLAY_MAP
#define LUMA_TFTB_DISPLAY_MAP

#include "../../Includes/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap, EncodeGammaCanvas

// "canvas": gamma encoded, 1 = paper white (gamma 2.2 display, VANILLA_ENCODING_TYPE 1)
float3 DisplayMapCanvas(float3 canvas, float2 uv)
{
   canvas = IsNaN_Strict(canvas) ? 0.0 : canvas;
   float3 color = gamma_to_linear(max(0.0, canvas));
#if TONEMAP_TYPE >= 1
   color *= LumaSettings.GameSettings.Exposure;
   const bool use_display_map = LumaSettings.DisplayMode == 1;
#else
   const bool use_display_map = false;
#endif
   [branch] if (use_display_map)
   {
      color = GammaCanvasDisplayMap(color, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.HighlightsDesaturation, 1.0);
   }
   else
   {
      // Vanilla: the 8 bit target after the post pass clipped the frame at 1
      color = saturate(color);
   }
   return EncodeGammaCanvas(color, uv, LumaSettings.GameSettings.Dithering > 0.5);
}

#endif // LUMA_TFTB_DISPLAY_MAP
