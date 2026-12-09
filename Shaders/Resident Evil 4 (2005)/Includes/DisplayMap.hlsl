// The frame to the display (see "GammaCanvasDisplayMap"). SDR displays roll it off to 1.
// It runs last, in dgVoodoo's present blit, on the whole frame: the game draws the HUD into the scene before its frame blend and its
// color filter, so no pass has the scene without the HUD. Most of the HUD stays under 1 (a gauge and a map marker reach 1.1 and
// 1.5), where the map is the identity within 1%.
// Adapted from the Thief: The Dark Project Remastered mod's "DisplayMap.hlsl".
#ifndef LUMA_RE4_DISPLAY_MAP
#define LUMA_RE4_DISPLAY_MAP

#include "../../Includes/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap, GammaCanvasDisplayMapSDR, EncodeGammaCanvas

// Linear BT.709 gains that move white from D65 to D93, the 9300 K white of Japanese studio monitors (xy 0.2838 0.2981; not the
// consumer sets' 9300 K + 27 MPCD, xy 0.281 0.311), at the same relative luminance. There's no chromatic adaptation, so white turns
// blue, as a D93 display looks to a D65 adapted eye.
// We don't use "NTSCJ_2_BT709" from "Color.hlsl", as it converts the NTSC-J primaries too and this setting only moves the white.
static const float3 kD65ToD93GainsBT709 = float3(0.8487, 1.0115, 1.3318);
// The game gamma Dolphin's color correction defaults to, for GameCube output on a CRT
static const float kCRTGamma = 2.35;

// "canvas" is gamma encoded, 1 = paper white (VANILLA_ENCODING_TYPE 1). It's decoded with 2.2, or with "kCRTGamma" if "GameGammaCRT" is set.
float3 DisplayMapCanvas(float3 canvas, float2 uv)
{
   canvas = IsNaN_Strict(canvas) ? 0.0 : canvas;
#if TONEMAP_TYPE <= 0
   // Vanilla: the 8 bit back buffer clipped the frame at 1
   float3 color = saturate(gamma_to_linear(max(0.0, canvas)));
#else
   float3 color = gamma_to_linear(max(0.0, canvas), GCT_DEFAULT, LumaSettings.GameSettings.GameGammaCRT > 0.5 ? kCRTGamma : DefaultGamma) * LumaSettings.GameSettings.Exposure;
   const bool d93White = LumaSettings.GameSettings.WhitePointD93 > 0.5;
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      // The gains keep the relative luminance, and the max channel rolloff keeps the tinted white's channel ratios
      if (d93White)
      {
         color *= kD65ToD93GainsBT709;
      }
      color = GammaCanvasDisplayMap(color, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.HighlightsDesaturation, 1.0);
   }
   else
   {
      color = GammaCanvasDisplayMapSDR(color);
      // SDR has no range above 1 and the per channel rolloff would pull the gained channels back together, so the gains come after
      // it, scaled so the largest is 1. White dims to 0.75 of its relative luminance.
      if (d93White)
      {
         color *= kD65ToD93GainsBT709 / max3(kD65ToD93GainsBT709);
      }
   }
#endif
   return EncodeGammaCanvas(color, uv, LumaSettings.GameSettings.Dithering > 0.5);
}

#endif // LUMA_RE4_DISPLAY_MAP
