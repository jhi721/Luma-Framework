// The frame to the display. The game has no tone curve, only the per channel clip of its 8 bit canvas, so HDR displays get the per channel
// Reinhard in expanded BT.709 ("ReinhardExpandedBT709"), and SDR ones a rolloff to 1.
// It runs where the GUI starts ("Luma_Witcher_DisplayMap.ps_5_0.hlsl"), so the game's gamma slider and Exposure reach the scene only, and the
// output is pre-scaled for UI_DRAW_TYPE 2. Frames without a world run it at the present on the whole frame, UI included ("FinishCanvas").
// The Reinhard would dim their white (to 0.75 on a 400 nits display with paper white at 203, 0.91 on a 1000 nits one), so they get a max
// channel rolloff (0.93 and 1.0).
// Adapted from the Resident Evil 4 (2005) mod's "DisplayMap.hlsl".
#ifndef LUMA_WITCHER_DISPLAY_MAP
#define LUMA_WITCHER_DISPLAY_MAP

#include "Includes/Tonemap/ExpandedBT709Reinhard.hlsl"
#include "Includes/Tonemap/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap, GammaCanvasDisplayMapSDR, EncodeGammaCanvas

// "canvas" is gamma encoded, 1 = paper white (VANILLA_ENCODING_TYPE 1). "world" is false for a frame that is only UI or a video.
float3 DisplayMapCanvas(float3 canvas, float2 uv, bool world)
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
         [branch] if (world)
         {
            // Contrast is a power of the relative luminance around mid gray, and saturation scales the residual from it. Both are neutral at 1.
            [branch] if (LumaSettings.GameSettings.Contrast != 1.0)
            {
               color *= pow(max(GetLuminance(color, CS_BT709), FLT_MIN) / MidGray, LumaSettings.GameSettings.Contrast - 1.0);
            }
            [branch] if (LumaSettings.GameSettings.Saturation != 1.0)
            {
               color = Saturation(color, LumaSettings.GameSettings.Saturation, CS_BT709);
            }
            // The Reinhard needs its input clipped at 0, so we do it here, after saturation
            const float paperWhite = max(GamePaperWhiteNits, 1.0); // The peak can't go below paper white (the curve needs it above 0.18)
            const float peak = max(PeakWhiteNits, paperWhite) / paperWhite;
            color = ReinhardExpandedBT709(max(0.0, color), peak);
         }
         else
         {
            // The same contrast and saturation, then the rolloff, without the hue reference
            color = GammaCanvasDisplayMap(color, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, 0.0, 0.0);
         }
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
      canvas.rgb = DisplayMapCanvas(canvas.rgb, uv, LumaData.GameData.HasWorld != 0.0);
   }
   return canvas;
}

#endif // LUMA_WITCHER_DISPLAY_MAP
