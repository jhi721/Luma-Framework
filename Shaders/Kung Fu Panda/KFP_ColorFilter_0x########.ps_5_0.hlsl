// Hashes registered from C++ ("redirected_shader_hashes"): originally 0x454374D9.
// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
// clang-format on
#include "Includes/KFP_Bloom.hlsl"

// Kung Fu Panda: the bloom composite merged with the ColorFilter grade (cutscenes; Game.exe VA 0x930E08, dgVoodoo 2.87.6 -> ps_5_0
// 0x454374D9, 2.81.3 -> ps_4_0 0xF88DE566), transcribed from the translation, the bloom B-spline filtered ("SampleBloom"). Gamma
// encoded canvas in and out (1 = paper white). The fp16 mirror keeps what goes above 1; negatives are clipped as the UNORM target did
// (the offset can go below 0). "Color Grading Intensity" fades the grade (saturation, tint, offset, fade) toward the plain scene +
// bloom. Alpha 0, as vanilla.

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: [44]/[45] t0's masks, [46]/[47] t1's
}

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // D3D9 constants at c<N> = cb4[N + 8]
}

Texture2D<float4> t0 : register(t0); // The scene copy
Texture2D<float4> t1 : register(t1); // The bloom
SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);

// c0/c1 the two taps' offsets, c2 ColorFilterFade (rgb colour, w amount), c3 ColorFilterTint (rgb tint, w saturation),
// c4 ColorFilterParams (x offset)
static const float4 fade = cb4[10];
static const float4 tint = cb4[11];
static const float4 params = cb4[12];

void main(DGV_MAIN_SIGNATURE)
{
   const float3 scene = ApplyDgvMask(t0.Sample(s0_s, v5.xy + cb4[8].xy), cb3[44], cb3[45]).rgb;
   const float3 bloom = SampleBloom(t1, s1_s, v5.xy + cb4[9].xy, cb3[46], cb3[47]);
   const float3 composite = bloom * 1.5 + scene;
   const float average = dot(composite, 0.33333);
   float3 graded = lerp(average, composite, tint.w) * tint.rgb + params.x;
   graded = lerp(graded, fade.rgb, fade.w);
   o0 = float4(max(lerp(composite, graded, LumaSettings.GameSettings.ColorGradingIntensity), 0.0), 0.0);
}
