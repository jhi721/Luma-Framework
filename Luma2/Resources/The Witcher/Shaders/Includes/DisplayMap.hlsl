// The frame to the display (see "GammaCanvasDisplayMap"). SDR displays roll it off to 1.
// It runs where the GUI starts ("Luma_Witcher_DisplayMap.ps_5_0.hlsl"), so the game's gamma slider and Exposure reach the scene only, and the
// output is pre-scaled for UI_DRAW_TYPE 2. Frames without a world run it at the present on the whole frame ("FinishCanvas"), where the UI stays
// under 1 and the map is the identity within 1%.
// Adapted from the Resident Evil 4 (2005) mod's "DisplayMap.hlsl".
#ifndef LUMA_WITCHER_DISPLAY_MAP
#define LUMA_WITCHER_DISPLAY_MAP

#include "Includes/Tonemap/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap, GammaCanvasDisplayMapSDR, EncodeGammaCanvas

// "canvas" is gamma encoded, 1 = paper white (VANILLA_ENCODING_TYPE 1)
float3 DisplayMapCanvas(float3 canvas, float2 uv)
{
   canvas = IsNaN_Strict(canvas) ? 0.0 : canvas;
   // The game's gamma slider, per channel as its GDI ramp (identity at 1), vanilla included: Main.cpp swallows the ramp
   canvas = pow(max(0.0, canvas), LumaSettings.GameSettings.GammaRampExponent);
   float3 color = gamma_to_linear(canvas);
   [branch] if (TONEMAP_TYPE < 1)
   {
      // Vanilla: the 8 bit back buffer clipped the frame at 1
      color = saturate(color);
   }
   else
   {
      color *= LumaSettings.GameSettings.Exposure;
      [branch] if (LumaSettings.DisplayMode == 1)
      {
         color = GammaCanvasDisplayMap(color, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.HighlightsDesaturation, 1.0);
      }
      else
      {
         color = GammaCanvasDisplayMapSDR(color);
      }
   }
   return EncodeGammaCanvas(color, uv, LumaSettings.GameSettings.Dithering > 0.5);
}

// The canvas after the UI, at the present. The display map normally ran where the GUI started (LumaData.GameData.DisplayMapped, Main.cpp
// "DrawDisplayMap"): then this only keeps the frame in range. Frames without a world (main menu, loading screens, videos) are mapped here
// whole.
float4 FinishCanvas(float4 canvas, float2 uv)
{
   canvas.a = saturate(canvas.a); // additive blends pushed the unclamped canvas alpha up to 5; the unorm swapchain kept it in range
   [branch] if (LumaData.GameData.DisplayMapped != 0.0)
   {
      canvas.rgb = IsNaN_Strict(canvas.rgb) ? 0.0 : max(canvas.rgb, 0.0);
      // SDR: the unorm swapchain clipped the GUI drawn over the mapped scene
      if (LumaSettings.DisplayMode != 1)
      {
         canvas.rgb = saturate(canvas.rgb);
      }
   }
   else
   {
      canvas.rgb = DisplayMapCanvas(canvas.rgb, uv);
   }
   return canvas;
}

#endif // LUMA_WITCHER_DISPLAY_MAP
