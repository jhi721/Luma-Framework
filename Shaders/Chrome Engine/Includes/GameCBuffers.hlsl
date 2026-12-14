#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
// This include is needed to allow reading shader types from c++.
#include "../../../Source/Core/includes/shader_types.h"
#endif

// Mirrors c++ name spaces.
namespace CB
{
// User controls, drawn in "DrawImGuiSettings" (main.cpp)
struct LumaGameSettings
{
   float Exposure;                     // 1 = vanilla. Multiplier on the linear scene at the end of the tonemap, SDR output too.
   float Contrast;                     // 1 = vanilla. Power around mid gray on BT.709 relative luminance, at the end of the tonemap, HDR only.
   float Saturation;                   // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance ("Saturation()"), at the end of the tonemap, HDR only.
   float HighlightsDesaturation;       // 0 = off. MacLeod-Boynton purity weight of the hue reference's whitening, in the HDR display map.
   float Dithering;                    // 0/1. Output dither against banding (8 bit SDR, 10 bit PQ HDR), at the final copy.
   float VideoAutoHDREnable;           // 0/1. PumboAutoHDR on the Bink videos.
   float VideoAutoHDRBoost;            // 0..1. Video peak = lerp(80, 250, boost) nits relative to the game paper white, at most the display peak.
   float FilmGrainIntensity;           // 1 = vanilla, 0 = off. Scales the postprocess noise term (game option "Film Grain").
   float ChromaticAberrationIntensity; // 1 = vanilla, 0 = off. Scales the postprocess aberration weight (game option "Chromatic Aberration").
   float BloomIntensity;               // 1 = vanilla, 0 = off. Scales the glow extract, the source of the star ray glow (not the sun or lens flares).
   float SunFlareIntensity;            // 1 = vanilla, 0 = off. Scales sun_flares.mat (game option "Sun Flare").
   float LensFlareIntensity;           // 1 = vanilla, 0 = off. Scales the lens flares' (and lens dirt's) weight in glow_lens_flares_add.mat.
   float AutoExposureClamp;            // 0/1. Neutwo roll-off to 10 of each metered luminance sample in avg.mat, TONEMAP_TYPE >= 1 only.
   float ImprovedSun;                  // 0/1. Dying Light's sky_clouds.mat: soft edged, larger sun disc, moved onto its star and flares (RenoDX).
   float BoostSky;                     // 0/1. Dying Light's sky_clouds.mat: brighter, more saturated sky (RenoDX's grade).
   float ColorGradingIntensity;        // 1 = vanilla, 0 = off. Blend toward the post grade's per channel curves LUT (curves.mat), RenoDX's "Scene Grading".
};

// Define the game specific cbuffer (instance/pass) data here
struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};
} // namespace CB

#endif // LUMA_GAME_CB_STRUCTS
