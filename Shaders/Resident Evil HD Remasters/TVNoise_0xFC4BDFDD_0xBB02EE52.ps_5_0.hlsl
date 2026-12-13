// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
// clang-format on
#include "../Includes/DgVoodoo.hlsl"

// The TV noise (blob 449c7f75d88d, both games; dgVoodoo 2.87.6 -> 0xFC4BDFDD, 2.81.3 -> 0xBB02EE52, same layout), transcribed from the
// translated disassembly: the frame read with a per line horizontal jitter (t0 at (c3.w, v5.w)), wrapped into the c6 rect (c5 outside
// it), through the BT.601 Y / color difference matrix (on the decoded frame, x², as vanilla, so not video Y'CbCr), grain from t0 added
// to Y (c1.x) and the color differences (c1.y), back to RGB, darkened by the t1 mask (c2.w).
// "Film Grain Intensity" scales the two grain amplitudes only: Fusion Fix's DisableNoise (0x3CAA4EC5, not keyed here) drops the same
// two terms and keeps the jitter and the mask.

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo's texture format emulation masks, one (and, or) pair per sampler, s0 at 44/45
}

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // The D3D9 PS constants, c<N> at cb4[N + 8]: c1..c6 at 9..14
}

Texture2D<float4> t0 : register(t0); // Noise
Texture2D<float4> t1 : register(t1); // Mask
Texture2D<float4> t2 : register(t2); // The frame
SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);
SamplerState s2_s : register(s2);

void main(DGV_MAIN_SIGNATURE)
{
   const float line_noise = ApplyDgvMask(t0.Sample(s0_s, float2(cb4[11].w, v5.w)), cb3[44], cb3[45]).x - 0.5;
   const float2 uv = float2(line_noise * cb4[11].x * 2.0 + v5.x, cb4[11].y + v5.y);
   const float2 cell = frac(uv * float2(DgVoodooRcp(cb4[12].x), DgVoodooRcp(cb4[12].y)));
   const float2 position = cell * cb4[12].xy;
   const float2 remainder = 1.0 - position;
   const bool inside = position.x >= 0.0 && position.y >= 0.0 && remainder.x >= 0.0 && remainder.y >= 0.0;
   const float2 frame_uv = position * (cb4[14].zw - cb4[14].xy) + cb4[14].xy;
   const float3 frame = ApplyDgvMask(t2.Sample(s2_s, frame_uv), cb3[48], cb3[49]).rgb;
   const float3 color = inside ? (frame * frame) : cb4[13].rgb;

   // The Y grain at the c1.z scale (its red), the color difference grain at the c1.w scale (its green and blue)
   const float grain_scale = 1.0 + cb4[11].z;
   const float y_grain = (ApplyDgvMask(t0.Sample(s0_s, v5.zw * cb4[9].z + cb4[10].xy), cb3[44], cb3[45]).x - 0.5) * grain_scale;
   const float2 cbcr_grain = (ApplyDgvMask(t0.Sample(s0_s, v5.zw * cb4[9].w + cb4[10].xy), cb3[44], cb3[45]).yz - 0.5) * grain_scale;
   const float2 grain_amplitude = cb4[9].xy * LumaSettings.GameSettings.FilmGrainIntensity;
   const float y = dot(color, float3(0.299, 0.587, 0.114)) + grain_amplitude.x * y_grain;
   const float cb = dot(color, float3(-0.169, -0.331, 0.5)) + grain_amplitude.y * cbcr_grain.x;
   const float cr = dot(color, float3(0.5, -0.419, -0.081)) + grain_amplitude.y * cbcr_grain.y;
   float3 rgb;
   rgb.r = y + cr * 1.402;
   rgb.g = y - cb * 0.344 - cr * 0.714;
   rgb.b = y + cb * 1.772;

   const float mask = ApplyDgvMask(t1.Sample(s1_s, v5.zw * DgVoodooRcp(cb4[10].z)), cb3[46], cb3[47]).x;
   rgb *= 1.0 - (1.0 - mask) * cb4[10].w;
   // dgVoodoo's sqrt is 1 / rsq(|x|)
   o0 = float4(sqrt(abs(rgb)), 1.0);
}
