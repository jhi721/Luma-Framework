// Chrome Engine (Dead Island DE, Riptide DE, Dying Light): postprocess_*.mat (include/postprocess.ppfx), the 63 permutations of
// the post-tonemap grade, 1_RGBA8_SRGB_B -> _Z1_RGBA8_SRGB_A (sRGB RTV, linear values, 1 = SDR white), after SMAA T2x and object
// motion blur, before film grain and the UI. The material name postprocess__cdnlop.mat flags curves, desaturate, noise, levels,
// overlays and lum_pm (2^6 - 1 = 63; the all-off combination draws nothing). Every variant has the chromatic aberration, the
// luminance-dependent desaturation and the saturation base. The 63 hashes are listed in main.cpp ("redirected_shader_hashes"); Core
// defines _<HASH> 1, and one block per axis lists the 32 hashes with the flag on. Decompiled with 3Dmigoto: 31 of the 63 compile
// bytecode identical, and the 32 NOISE variants differ only by d3dcompiler_47 folding a "- 1" into frac().
// TONEMAP_TYPE >= 1: Luma's fp16 targets carry values above 1. A max-channel wrap scales the frame into [0, 1] above a 0.8 shoulder
// (identity below), the vanilla grade runs on it with its color clamps replaced by max(0) (the weights' and the LUT coordinate's
// clamps stay), then the scale comes back out. One scalar per pixel, so the wrap turns no hue.
// clang-format off
#include "Includes/Common.hlsl"
#include "../Includes/Reinhard.hlsl" // Reinhard::ReinhardPiecewise
#include "../Includes/LUT1DDequantize.hlsl" // SampleLUT1DLinear
// clang-format on

// clang-format off
#if _14C54FA9 || _1C26D023 || _1E2BEF4F || _39A3F00B || _410B9DED || _45D95DCB || _63DC8106 || _68FD4F1B || _781D7B13 || _7D567797 || _7E5BB412 || _80D36EC5 || _81941838 || _82DFF72B || _8B400DBC || _95842366 || _9936601C || _A244B0CA || _A5F8BB77 || _A9A670AF || _AB0FB14A || _AD611F2E || _BA423838 || _C20255E1 || _CA33140A || _CFA02BA5 || _D42BAD58 || _E7DEA83B || _EED943B4 || _F1EA05F4 || _FA0CFB8B || _FABD280A
#define CURVES 1
#else
#define CURVES 0
#endif
#if _0B0A646F || _0C71538E || _1E2BEF4F || _20E0B2F4 || _3A658D75 || _410B9DED || _45D95DCB || _4A4E8044 || _63DC8106 || _781D7B13 || _7A3E3CBF || _7E5BB412 || _81941838 || _82DFF72B || _8339534D || _8B400DBC || _95842366 || _9B298F94 || _9BFD2216 || _A7F82969 || _AD611F2E || _B129A1BD || _BA423838 || _BED7F5DD || _C01379B4 || _C4B23BE8 || _CFA02BA5 || _E7DEA83B || _EED943B4 || _EF643EB6 || _F1EA05F4 || _F6297ACF
#define DESATURATE 1
#else
#define DESATURATE 0
#endif
#if _0B0A646F || _0C71538E || _1C26D023 || _1E2BEF4F || _2DA06C62 || _3A658D75 || _45D95DCB || _4A4E8044 || _7D567797 || _7E5BB412 || _7FEDBB0F || _81941838 || _82DFF72B || _8339534D || _9877146E || _98D07BD4 || _9936601C || _9B298F94 || _A244B0CA || _A5F8BB77 || _AB0FB14A || _AD611F2E || _AEBD6037 || _B97D882D || _C20255E1 || _D84E647F || _E3F2012A || _EED943B4 || _EF643EB6 || _F1EA05F4 || _F6297ACF || _FABD280A
#define NOISE 1
#else
#define NOISE 0
#endif
#if _0B0A646F || _11A7ACC3 || _1C26D023 || _1E2BEF4F || _2DA06C62 || _39A3F00B || _410B9DED || _447BE6E7 || _68FD4F1B || _781D7B13 || _7FEDBB0F || _8036D48E || _81941838 || _8339534D || _8B400DBC || _9936601C || _9B298F94 || _9BFD2216 || _A244B0CA || _A7F82969 || _A9A670AF || _AB0FB14A || _AD611F2E || _B129A1BD || _B97D882D || _C01379B4 || _D8780C7E || _E3F2012A || _E7DEA83B || _F1EA05F4 || _F6297ACF || _FA0CFB8B
#define LEVELS 1
#else
#define LEVELS 0
#endif
#if _0B0A646F || _0C71538E || _0E20499B || _14C54FA9 || _20E0B2F4 || _20E5F06A || _39A3F00B || _3A658D75 || _410B9DED || _447BE6E7 || _45D95DCB || _68FD4F1B || _781D7B13 || _7E5BB412 || _7FEDBB0F || _81941838 || _8339534D || _98D07BD4 || _9936601C || _A5F8BB77 || _AB0FB14A || _AEBD6037 || _B129A1BD || _B97D882D || _BA423838 || _BED7F5DD || _C01379B4 || _C20255E1 || _CFA02BA5 || _D42BAD58 || _D8780C7E || _F1EA05F4
#define OVERLAYS 1
#else
#define OVERLAYS 0
#endif
#if _0B0A646F || _0C71538E || _11A7ACC3 || _14C54FA9 || _1C26D023 || _1E2BEF4F || _20E0B2F4 || _20E5F06A || _39A3F00B || _558F8E60 || _781D7B13 || _7A3E3CBF || _7E5BB412 || _7FEDBB0F || _80D36EC5 || _81941838 || _82DFF72B || _95842366 || _98D07BD4 || _9936601C || _9B298F94 || _9BFD2216 || _A5F8BB77 || _A9A670AF || _B129A1BD || _CFA02BA5 || _D84E647F || _D8780C7E || _E3F2012A || _E7DEA83B || _EF643EB6 || _FABD280A
#define LUM_PM 1
#else
#define LUM_PM 0
#endif
// clang-format on

#if TONEMAP_TYPE <= 0
#define CLAMP_COLOR(x) saturate(x)
#else
#define CLAMP_COLOR(x) max(0.0, x)
#endif

// Slots are compacted in the order clr, noise a/b, overlay, curves
#if NOISE && OVERLAYS
#define OVERLAY_T t3
#define OVERLAY_S s3
#define CURVES_T  t4
#define CURVES_S  s4
#elif NOISE
#define CURVES_T t3
#define CURVES_S s3
#elif OVERLAYS
#define OVERLAY_T t1
#define OVERLAY_S s1
#define CURVES_T  t2
#define CURVES_S  s2
#else
#define CURVES_T t1
#define CURVES_S s1
#endif
Texture2D<float4> s_clr : register(t0); // 1_RGBA8_SRGB_B
SamplerState s_clr_sampler : register(s0);
#if NOISE
Texture2D<float4> s_noise_a : register(t1);
Texture2D<float4> s_noise_b : register(t2);
SamplerState s_noise_a_sampler : register(s1);
SamplerState s_noise_b_sampler : register(s2);
#endif
#if OVERLAYS
Texture2D<float4> s_overlay : register(OVERLAY_T); // OVERLAY (overlays_mix.mat), multiplied
SamplerState s_overlay_sampler : register(OVERLAY_S);
#endif
#if CURVES
Texture2D<float4> s_crv : register(CURVES_T); // CURVES 256x1 per-channel LUT (curves.mat)
SamplerState s_crv_sampler : register(CURVES_S);
#if TONEMAP_TYPE >= 1
// CURVES dequantized into float (Luma_CE_Curves.hlsl), or CURVES itself when that didn't run (main.cpp "DequantizeCurves")
Texture2D<float4> s_crv_dequantized : register(t8);
#endif
#endif

// The engine packs only the parameters a permutation uses: scalars first, then vectors in block order
#define VECTORS_BASE    (NOISE ? 4 : 3)
#define LUM_PM_BASE     VECTORS_BASE
#define DESATURATE_BASE (LUM_PM_BASE + (LUM_PM ? 2 : 0))
#define LEVELS_BASE     (DESATURATE_BASE + (DESATURATE ? 4 : 0))
cbuffer CONST : register(b0)
{
   // cb0[0]: x = desaturation amount, y, z = luminance mask scale/bias (f_pp_desaturate_lum_mask(_min/_max)),
   //         w = aberration enable (i_pp_OculusEnable off)
   // cb0[1]: xyz = saturation luminance weights, w = f_pp_saturation
   // cb0[2]: x = f_pp_chromatic_aberration_scale; NOISE: y, z = noise amount scale/bias (f_pp_noise), w = noise time
   //         (f_pp_noise_speed * TIME), cb0[3].x = f_pp_noise_color; LUM_PM: next scalar = f_pp_lum_pm
   // LUM_PM: v_pp_lum_pm_weights * f_pp_lum_pm_weights_factor, v_pp_lum_pm_factors
   // DESATURATE: v_pp_desaturate_factor_lum, _factor_mask, _tint__weight (w = weight), _tint_masked
   // LEVELS: in scale, in bias (in black/white), out scale, out bias (out black/white), in gamma
   float4 cb0[15];
}
#if NOISE
#define LUM_PM_AMOUNT cb0[3].y
#else
#define LUM_PM_AMOUNT cb0[2].y
#endif

#if NOISE
void main(float4 v0 : SV_POSITION0, float4 noise_uv : TEXCOORD0, float4 aberration_uv : TEXCOORD1, float4 vignette_uv : TEXCOORD2, out float4 o0 : SV_TARGET0)
#else
void main(float4 v0 : SV_POSITION0, float4 aberration_uv : TEXCOORD0, float4 vignette_uv : TEXCOORD1, out float4 o0 : SV_TARGET0)
#endif
{
   // aberration_uv: xy = red tap, zw = blue tap; vignette_uv: xy = position from the center (-1..1), zw = uv
#if NOISE
   float4 noise = (s_noise_a.Sample(s_noise_a_sampler, noise_uv.xy) * 2 - 1) + (s_noise_b.Sample(s_noise_b_sampler, noise_uv.zw) * 2 - 1);
   noise = frac(noise + cb0[2].w) * 2 - 1;
   noise = 1 - saturate(abs(noise) * 5 - 1); // triangle shape, not a color clamp
   noise = noise * cb0[2].y + cb0[2].z;
   noise.rgb = cb0[3].x * (noise.rgb - noise.a) + noise.a; // colored vs monochrome noise
#endif

   float2 radial = 1 - abs(vignette_uv.xy) * abs(vignette_uv.xy);
   float aberration = saturate(1 - radial.x * radial.y) * cb0[2].x * cb0[0].w * LumaSettings.GameSettings.ChromaticAberrationIntensity;
   float2 red_blue;
   red_blue.x = s_clr.SampleLevel(s_clr_sampler, aberration_uv.xy, 0).x;
   red_blue.y = s_clr.SampleLevel(s_clr_sampler, aberration_uv.zw, 0).z;
   float4 color = s_clr.SampleLevel(s_clr_sampler, vignette_uv.zw, 0);
   color.xz = aberration * (red_blue - color.xz) + color.xz;
   o0.a = color.a;

#if NOISE
   // Noise scaled by the 4th root of the clamped relative luminance (a weight: stays clamped), signed square, added
   noise.rgb *= sqrt(sqrt(saturate(dot(float3(0.2125, 0.7154, 0.0721), color.rgb))));
   float3 noise_sq = noise.rgb * noise.rgb;
   noise.rgb = (noise.rgb >= 0) ? noise_sq : -noise_sq;
   color.rgb = CLAMP_COLOR(noise.rgb * LumaSettings.GameSettings.FilmGrainIntensity + color.rgb);
#endif

#if TONEMAP_TYPE >= 1
   static const float kWrapShoulder = 0.8;
   const float max_channel = max3(color.rgb);
   const float wrap_scale = (max_channel > kWrapShoulder) ? (Reinhard::ReinhardPiecewise(max_channel, 1.0, kWrapShoulder) / max_channel) : 1.0;
   color.rgb *= wrap_scale;
#endif

   // Luminance-dependent desaturation toward relative luminance (weight clamped, color not)
   float luminance = dot(float3(0.2125, 0.7154, 0.0721), color.rgb);
   color.rgb = (saturate(luminance * cb0[0].y + cb0[0].z) * cb0[0].x) * (luminance - color.rgb) + color.rgb;
   // Saturation: lerp from the weighted sum
   color.rgb = CLAMP_COLOR(color.rgb * cb0[1].w + dot(color.rgb, cb0[1].xyz));

#if DESATURATE
   float3 tint = saturate(dot(color.rgb, cb0[DESATURATE_BASE].xyz)) * cb0[DESATURATE_BASE + 2].xyz;
   float3 tint_masked = color.rgb * cb0[DESATURATE_BASE + 3].xyz - tint;
   tint = CLAMP_COLOR(saturate(dot(color.rgb, cb0[DESATURATE_BASE + 1].xyz)) * tint_masked + tint);
   color.rgb = CLAMP_COLOR(color.rgb * cb0[DESATURATE_BASE + 2].w + tint);
#endif

#if CURVES
   // Per-channel curve LUT indexed in gamma 2.2 (texel centers: 255/256 scale, 0.5/256 offset), decoded back. The coordinate stays
   // in the LUT (vanilla's color was already clamped here). The curves are the scene grade curves.mat blends from the engine's curve
   // sets (drawn every frame while f_pp_curves is on): Color Grading Intensity fades them out (as RenoDX's DL "Scene Grading"), the other
   // grade steps stay.
   float3 curve;
#if TONEMAP_TYPE >= 1
   // HDR shows the 8 bit steps of the stored curve and of the filter's weights as bands: the dequantized copy, with float weights
   const float3 curve_coordinate = pow(saturate(color.rgb), 1 / 2.2);
   curve.r = SampleLUT1DLinear(s_crv_dequantized, curve_coordinate.r, 0);
   curve.g = SampleLUT1DLinear(s_crv_dequantized, curve_coordinate.g, 1);
   curve.b = SampleLUT1DLinear(s_crv_dequantized, curve_coordinate.b, 2);
#else
   float3 curve_uv = pow(saturate(color.rgb), 1 / 2.2) * (255.0 / 256.0) + (0.5 / 256.0);
   curve.r = s_crv.Sample(s_crv_sampler, curve_uv.r).x;
   curve.g = s_crv.Sample(s_crv_sampler, curve_uv.g).y;
   curve.b = s_crv.Sample(s_crv_sampler, curve_uv.b).z;
#endif
   color.rgb = lerp(color.rgb, pow(abs(curve), 2.2), LumaSettings.GameSettings.ColorGradingIntensity);
#endif

#if LEVELS
   color.rgb = CLAMP_COLOR(color.rgb * cb0[LEVELS_BASE].xyz + cb0[LEVELS_BASE + 1].xyz);
   color.rgb = pow(color.rgb, cb0[LEVELS_BASE + 4].xyz);
   color.rgb = CLAMP_COLOR(color.rgb * cb0[LEVELS_BASE + 2].xyz + cb0[LEVELS_BASE + 3].xyz);
#endif

#if LUM_PM
   float3 lum_pm = CLAMP_COLOR(color.rgb * dot(cb0[LUM_PM_BASE].xyz, color.rgb) * cb0[LUM_PM_BASE + 1].xyz);
   color.rgb = CLAMP_COLOR(LUM_PM_AMOUNT * (lum_pm - color.rgb) + color.rgb);
#endif

#if OVERLAYS
   color.rgb *= s_overlay.SampleLevel(s_overlay_sampler, vignette_uv.zw, 0).rgb;
#endif

#if TONEMAP_TYPE >= 1
   color.rgb /= wrap_scale;
#endif
   o0.rgb = color.rgb;
}
