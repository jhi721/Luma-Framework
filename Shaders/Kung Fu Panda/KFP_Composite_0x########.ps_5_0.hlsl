// Hashes registered from C++ ("redirected_shader_hashes"): originally 0x677D201F.
// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
// clang-format on
#include "Includes/KFP_Bloom.hlsl"

// Kung Fu Panda: the bloom composite (gameplay; Game.exe VA 0x92FB00, dgVoodoo 2.87.6 -> ps_5_0 0x677D201F, 2.81.3 -> ps_4_0
// 0xE53AD8BE), transcribed from the translation: scene + bloom * 1.5, the bloom B-spline filtered ("SampleBloom"). Gamma encoded canvas
// in and out (1 = paper white): the fp16 mirror keeps the colour above 1, alpha (the post's glow mask, + bloom * 1.5) is clamped as the
// UNORM back buffer did.

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: [44]/[45] t0's masks, [46]/[47] t1's
}

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // D3D9 constants at c<N> = cb4[N + 8]: c0/c1 the two taps' offsets
}

Texture2D<float4> t0 : register(t0); // The scene copy
Texture2D<float4> t1 : register(t1); // The bloom
SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);

void main(DGV_MAIN_SIGNATURE)
{
   const float4 scene = ApplyDgvMask(t0.Sample(s0_s, v5.xy + cb4[8].xy), cb3[44], cb3[45]);
   const float4 bloom = ApplyDgvMask(t1.Sample(s1_s, v5.xy + cb4[9].xy), cb3[46], cb3[47]);
   const float3 color = SampleBloom(t1, s1_s, v5.xy + cb4[9].xy, cb3[46], cb3[47]) * 1.5 + scene.rgb;
   o0 = float4(max(color, 0.0), saturate(bloom.a * 1.5 + scene.a));
}
