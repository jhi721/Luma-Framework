// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
// clang-format on
#include "../Includes/DgVoodoo.hlsl"

// The bloom add (blob bb552d83f7b2, both games; dgVoodoo 2.87.6 -> 0xB3BE6CDC, 2.81.3 -> 0xCCA85351, same layout): the sqrt encoded
// bloom (t0, 720x540) decoded (x²), scaled by c1, plus the decoded frame (t1), sqrt encoded again. Transcribed from the translated
// disassembly; only "Bloom Intensity" scales the bloom term.

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo's texture format emulation masks, one (and, or) pair per sampler, s0 at 44/45
}

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // The D3D9 PS constants, c<N> at cb4[N + 8]: c1 (the bloom's scale) at 9
}

Texture2D<float4> t0 : register(t0); // The bloom
Texture2D<float4> t1 : register(t1); // The frame
SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);

void main(DGV_MAIN_SIGNATURE)
{
   const float3 bloom = ApplyDgvMask(t0.Sample(s0_s, v5.xy), cb3[44], cb3[45]).rgb;
   const float3 frame = ApplyDgvMask(t1.Sample(s1_s, v5.xy), cb3[46], cb3[47]).rgb;
   const float3 sum = bloom * bloom * cb4[9].rgb * LumaSettings.GameSettings.BloomIntensity + frame * frame;
   // dgVoodoo's sqrt is 1 / rsq(|x|)
   o0 = float4(sqrt(abs(sum)), 1.0);
}
