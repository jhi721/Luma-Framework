// The canvas: the gamma encoded image from the tonemap to the present, where 1 = UI paper white. The UI blends onto it as in vanilla.
#ifndef LUMA_YLAD_CANVAS
#define LUMA_YLAD_CANVAS

// Include after the game's "Common.hlsl"
#include "../../Includes/Color.hlsl"

// 1 = extended tonemap (HDR display map, or a rolloff to 1 on SDR displays), 0 = vanilla clamped SDR.
#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

bool IsHdr()
{
   return TONEMAP_TYPE >= 1 && LumaSettings.DisplayMode == 1;
}

// The present (ps_render_fb) decodes the canvas with a 2.2 power and encodes it as sRGB, so a display that decodes 2.2 showed this curve of
// the decoded canvas, darker near black. It's the identity from 1 up.
float3 CanvasToDisplay(float3 canvasLinear)
{
   return select(canvasLinear < 1.0, gamma_to_linear(linear_to_sRGB_gamma(canvasLinear, GCT_POSITIVE)), canvasLinear);
}

float3 DisplayToCanvas(float3 displayLinear)
{
   return select(displayLinear < 1.0, gamma_sRGB_to_linear(linear_to_gamma(displayLinear, GCT_POSITIVE)), displayLinear);
}

float GetCanvasPreScale()
{
   return GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true);
}

// Display light (linear BT.709, 1 = game paper white) to the canvas, so that the present gives that light back
float3 EncodeCanvas(float3 displayLinear)
{
   const float3 canvas = linear_to_gamma(DisplayToCanvas(max(0.0, displayLinear * GetCanvasPreScale())));
   return select(IsNaN_Strict(canvas), 0.0, canvas); // A NaN in the canvas reads back black
}

// A movie frame's display light to the canvas, with Video AutoHDR's highlights on HDR displays
float3 EncodeMovie(float3 displayLinear)
{
   return EncodeCanvas(VideoAutoHDR(displayLinear, IsHdr() && LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits));
}

// The game's HSL lightness power on linear BT.709 in [0,1] ("exponent" 1 = identity): hue and the HSL saturation coordinate stay, so the
// distance from the lightness scales with the RGB range that saturation spans at the new one
float3 ApplyHSLLightnessPower(float3 color, float exponent)
{
   const float hslLightness = (max3(color) + min3(color)) * 0.5;
   const float newHSLLightness = pow(hslLightness, exponent);
   return newHSLLightness + (color - hslLightness) * ((1.0 - abs(2.0 * newHSLLightness - 1.0)) / max(1.0 - abs(2.0 * hslLightness - 1.0), 1e-7));
}

#endif // LUMA_YLAD_CANVAS
