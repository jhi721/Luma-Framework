#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

namespace CB {
// Shared with Main.cpp. Exposure, ColorGradingIntensity, BloomIntensity and VignetteIntensity act on the vanilla output too, Contrast,
// Saturation and Blowout in HDR only.
struct LumaGameSettings
{
   float HDRTonemap; // 0/1. 0 = the vanilla clamped output, on HDR displays too.
   float Exposure; // 1 = vanilla. Multiplies the scene before the grade.
   float Contrast; // 1 = vanilla. Power of BT.709 relative luminance around mid gray, before the display map.
   float Saturation; // 1 = vanilla. Scale of the linear RGB residual from BT.709 relative luminance, before the display map.
   float Blowout; // 1 = vanilla. How much of the tone curve's shoulder's whitening and hue turn is left, 0 = none.
   float ColorGradingIntensity; // 1 = vanilla, 0 = neutral. The colorcorrection* saturation, gamma and scales, not the tone curve.
   float BloomIntensity; // 1 = vanilla, 0 = none.
   float VignetteIntensity; // 1 = vanilla, 0 = none.
   float Dithering; // 0/1. Replaces the vanilla dither while HDRTonemap is on.
   float HideGameplayUI; // 0/1. Not saved.
   float VideoAutoHDREnable; // 0/1
   float VideoAutoHDRBoost; // 0 = none, 1 = the full VIDEO_AUTO_HDR_PEAK_NITS
   float IsVideo; // 0/1. Not a setting: the last frame was a fullscreen video, which the game draws as UI.
   float RCASSharpness; // 0 = off. Replaces the game's sharpening, in the final pass.
};

// Main.cpp's, in the x of the traced composite's "ssrparms2": the game's is "rt_textureLodBias", which the shader has no use for
static const float COMPOSITE_WITHOUT_BLUR = 100.0f; // Ray Reconstruction will run on this frame
static const float COMPOSITE_GAME_BLUR = -100.0f; // Without "Improve Ray Tracing": rays without a hit count as black
// To compare the blur with, only in development
static const float COMPOSITE_ALL_PIXELS = 200.0f; // Luma's, but with the pixels of any surface, and those that no ray was traced for
static const float COMPOSITE_TRACED_PIXELS = 201.0f; // With the pixels of any surface

struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};
} // namespace CB

#endif // LUMA_GAME_CB_STRUCTS
