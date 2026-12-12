// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
// clang-format on
#include "../Includes/DgVoodoo.hlsl"

// The color correct (dgVoodoo 2.87.6), last pass of the 4:3 frame: S (the sqrt encoded frame decoded) through fColorCorrectMatrix
// (c1-c4), then per channel through the 1D tColorCorrectTableMap (1024x1, point sampled at the matrix output), lerped from S by
// fColorCorrectColor.w, sqrt encoded.
// - 0x8135A5F0 (f5194f7727c3, both games): the table stores sqrt, decoded x².
// - 0x615FD6D7 (d00462bf05d3, RE1): the table read as is. Derived from its SM3 original and 0x8135A5F0's dgVoodoo layout (not loaded
//   in any captured scene).
// - 0x3FA2FDB7 (Fusion Fix's DisableColorCorrection, its replacement of f5194f7727c3): 0x8135A5F0 without the lerp, the graded
//   color as is (weight 1).
// The table covers [0, 1] and maps 1 to 1, so it clipped what the bloom add leaves above 1. Above 1 each channel carries on
// along the table's end slope, measured from its last eighth (wide enough for the 8 bit steps); below it the pass is vanilla's.
// dgVoodoo 2.81.3 twins (the Linux zip), same layout: 0xDB5FC394, 0x5D1026C7, 0x1636CA25, in the order above.

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: the texture masks, one (and, or) pair per sampler, s0 at 44/45
}

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // The D3D9 PS constants, c<N> at cb4[N + 8]: the matrix rows at 9-12, fColorCorrectColor at 13
}

Texture2D<float4> t0 : register(t0); // tBaseMap
Texture2D<float4> t1 : register(t1); // tColorCorrectTableMap
SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);

float3 DecodeTable(float3 value)
{
#if _8135A5F0 || _DB5FC394 || _3FA2FDB7 || _1636CA25
   return value * value;
#else
   return value;
#endif
}

float3 LoadTable(uint x)
{
   return DecodeTable(ApplyDgvMask(t1.Load(int3(x, 0, 0)), cb3[46], cb3[47]).rgb);
}

void main(DGV_MAIN_SIGNATURE)
{
   const float4 frame = ApplyDgvMask(t0.Sample(s0_s, v5.xy), cb3[44], cb3[45]);
   o0.a = frame.a;
#if TONEMAP_TYPE >= 1
   const float3 scene = IsNaN_Strict(frame.rgb) ? 0.0 : (frame.rgb * frame.rgb);
#else
   const float3 scene = frame.rgb * frame.rgb;
#endif
#if _3FA2FDB7 || _1636CA25
   const float weight = 1.0;
#else
   const float weight = cb4[13].w;
#endif
   const float3 coords = scene.g * cb4[10].xyz + scene.r * cb4[9].xyz + scene.b * cb4[11].xyz + cb4[12].xyz;
   float3 graded;
   graded.r = DecodeTable(ApplyDgvMask(t1.Sample(s1_s, coords.rr), cb3[46], cb3[47]).rgb).r;
   graded.g = DecodeTable(ApplyDgvMask(t1.Sample(s1_s, coords.gg), cb3[46], cb3[47]).rgb).g;
   graded.b = DecodeTable(ApplyDgvMask(t1.Sample(s1_s, coords.bb), cb3[46], cb3[47]).rgb).b;

#if TONEMAP_TYPE >= 1
   [branch] if (any(coords > 1.0))
   {
      uint width, height;
      t1.GetDimensions(width, height);
      const uint span = max(width / 8, 1);
      const float3 end = LoadTable(width - 1);
      // Texel centers "span" texels apart, "span / width" apart in the table's coordinate
      const float3 slope = max((end - LoadTable(width - 1 - span)) * (float(width) / span), 0.0);
      graded = (coords > 1.0) ? (end + slope * (coords - 1.0)) : graded;
   }
   o0.rgb = sqrt(max(lerp(scene, graded, weight), 0.0));
#else
   o0.rgb = sqrt(abs(lerp(scene, graded, weight)));
#endif
}
