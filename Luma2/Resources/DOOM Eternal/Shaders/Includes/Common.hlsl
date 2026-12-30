#ifndef DOOM_ETERNAL_COMMON_HLSL
#define DOOM_ETERNAL_COMMON_HLSL

// clang-format off
#include "Includes/GameCBuffers.hlsl"
#include "Includes/Core/Common.hlsl"
#include "Includes/Settings.hlsl"
#include "Includes/Color/GammaCanvas.hlsl"
// clang-format on

// The canvas, from the post process to the final pass: the game's sRGB code values, which its 8 bit swapchain sent to displays that decode them
// as gamma 2.2. So a canvas value to the power of 2.2 is the light shown, linear BT.709, 1 = Game Paper White. Luma's goes above 1.

// The canvas' alpha where Luma's display map wrote it. The game's image has none, so it reads as 1: that one is clipped at 1, as the game did.
static const float EXTENDED_CANVAS_ALPHA = 2.0;

// The game's "tonemapflags", "augmenthighlightflags" and packed colors: integers in floats
uint GetFlags(float value)
{
   return asuint(value);
}

// The game's weights, only used where it uses them: luminance of a linear color, luma of an encoded one
static const float3 BT709Weights = float3(0.2126, 0.7152, 0.0722);

// What takes a canvas value to the UI's, where 1 is UI Paper White
float GetSceneWhite()
{
   return linear_to_gamma1(GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true), GCT_POSITIVE);
}

#endif // DOOM_ETERNAL_COMMON_HLSL
