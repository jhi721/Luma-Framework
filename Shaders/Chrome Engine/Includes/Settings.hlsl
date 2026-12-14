#ifndef SRC_GAME_SETTINGS_HLSL
#define SRC_GAME_SETTINGS_HLSL

// Include this after the global "Settings.hlsl" file

// 0 = vanilla SDR (clipped like the 8 bit targets), 1 = Luma HDR (the extended vanilla grade, display mapped at the final copy).
// Mirrored in C++ ("shader_defines_data"), which overrides it.
#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

// The deferred lights' specular term (BRDF * N.L, before the light color) was saturated into the R11G11B10_FLOAT light buffer,
// which clipped sun glints and wet or metal highlights at 1. In HDR it can reach this value instead (the one RenoDX's Dying Light mod
// rolls off to): unbounded GGX peaks at the minimum roughness run into the thousands, and the bloom extract amplifies them.
// Vanilla SDR keeps the stock saturate (fxc folds the clamp back into "mul_sat"). Mirrored in C++ ("SCENE_SPECULAR_MAX", the scalar
// specular patch), which is gated at shader creation, so switching TONEMAP_TYPE needs a game restart for the water.
#if TONEMAP_TYPE == 0
#define SCENE_SPECULAR_MAX 1.0
#else
#define SCENE_SPECULAR_MAX 10.0
#endif

// RenoDX's Neutwo (tonemap/neutwo.hlsl, Carlos Lopez, MIT): p x / sqrt(x^2 + p^2), a roll-off toward the peak p, near identity well
// below it. The HDR roll-offs ported from RenoDX's Dying Light mod (lens flares, exposure metering) use it.
float Neutwo(float x, float peak)
{
   return peak * x * rsqrt(mad(x, x, peak * peak));
}

// Scales the color by the Neutwo roll-off of its BT.709 relative luminance (linear input), RenoDX's "neutwo::BT709()"
float3 NeutwoBT709(float3 color, float peak)
{
   const float luminance = GetLuminance(color, CS_BT709);
   return luminance != 0.0 ? (color * (Neutwo(luminance, peak) / luminance)) : color;
}

#endif // SRC_GAME_SETTINGS_HLSL
