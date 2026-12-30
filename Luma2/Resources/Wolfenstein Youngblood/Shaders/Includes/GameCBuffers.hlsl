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
static const float COMPOSITE_GAME_BLUR = -100.0f; // To compare with, only in development: rays without a hit count as black
static const float COMPOSITE_CHANGES = 200.0f; // Plus the bits of what the blur does on top
static const uint COMPOSITE_SKIP_SKY = 1; // Leaves out the pixels that no ray was traced for
static const uint COMPOSITE_SAME_SURFACE = 2; // And those of another normal or smoothness

struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};
} // namespace CB

#endif // LUMA_GAME_CB_STRUCTS
