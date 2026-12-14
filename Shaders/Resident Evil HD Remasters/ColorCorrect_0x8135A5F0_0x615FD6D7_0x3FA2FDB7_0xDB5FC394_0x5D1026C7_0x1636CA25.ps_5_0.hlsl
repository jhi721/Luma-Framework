// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "Includes/DisplayMap.hlsl"
// clang-format on
#include "../Includes/DgVoodoo.hlsl"

// The color correct (dgVoodoo 2.87.6), last pass of the 4:3 frame: S (the sqrt encoded frame decoded) through fColorCorrectMatrix
// (c1-c4), then per channel through the 1D tColorCorrectTableMap (1024x1, point sampled at the matrix output), lerped from S by
// fColorCorrectColor.w, sqrt encoded.
// - 0x8135A5F0 (f5194f7727c3, both games): the table stores sqrt, decoded x².
// - 0x615FD6D7 (d00462bf05d3, RE1): the table read as is. Derived from its SM3 original and 0x8135A5F0's dgVoodoo layout (not loaded
//   in any captured scene).
// - 0x3FA2FDB7 (Fusion Fix's DisableColorCorrection, its replacement of f5194f7727c3): outputs the frame as it came in (the grade
//   is computed but unused), so the grade is skipped: the user's choice in Fusion Fix holds whatever "Color Grading Intensity" says.
// The table covers [0, 1] and plateaus at its end value (1): RE1's on its last texel, RE0's already at ~0.76 (texel 782 of 1024,
// flat above, a ~1.4 gain cut hard). So it clipped what the bloom add leaves above that knee. Past each channel's knee (its first
// texel holding the end value) the channel carries on along the slope of the eighth of the table below the knee (wide enough for
// the 8 bit steps); below it the pass is vanilla's.
// dgVoodoo 2.81.3 twins (the Linux zip), same layout: 0xDB5FC394, 0x5D1026C7, 0x1636CA25, in the order above.
// RE0 has no outer clip: there main.cpp flags this pass (its last with the scene alone, "LumaData.CustomData1" 1) and it writes the
// outer clips' display map instead of sqrt.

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
#if _8135A5F0 || _DB5FC394
   return value * value;
#else
   return value;
#endif
}

float3 LoadTable(uint x)
{
   return DecodeTable(ApplyDgvMask(t1.Load(int3(x, 0, 0)), cb3[46], cb3[47]).rgb);
}

// Each channel through its own table position
float3 LoadTable(uint3 x)
{
   return float3(LoadTable(x.r).r, LoadTable(x.g).g, LoadTable(x.b).b);
}

float3 SampleTable(float coord)
{
   return DecodeTable(ApplyDgvMask(t1.Sample(s1_s, coord.xx), cb3[46], cb3[47]).rgb);
}

float3 SampleTable(float3 coords)
{
   return float3(SampleTable(coords.r).r, SampleTable(coords.g).g, SampleTable(coords.b).b);
}

// The graded S to the target: sqrt as vanilla, or RE0's display mapped canvas
float3 EncodeOutput(float3 scene, float2 position)
{
   [branch] if (LumaData.CustomData1 == 1)
   {
      uint2 size;
      t0.GetDimensions(size.x, size.y);
      return DisplayMapScene(scene, position / size);
   }
   return sqrt(scene);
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
   o0.rgb = EncodeOutput(scene, v0.xy);
#else
   // "Color Grading Intensity": 0 leaves the frame as the grade received it
   const float weight = cb4[13].w * LumaSettings.GameSettings.ColorGradingIntensity;
   const float3 coords = scene.g * cb4[10].xyz + scene.r * cb4[9].xyz + scene.b * cb4[11].xyz + cb4[12].xyz;
   float3 graded = SampleTable(coords);

#if TONEMAP_TYPE >= 1
   uint width, height;
   t1.GetDimensions(width, height);
   const float3 end = LoadTable(width - 1);
   // Only a channel that read the end value can be past its knee (coordinates above 1 clamp to the end texel)
   [branch] if (any(graded >= end))
   {
      // Binary search of each channel's knee in the (monotonic) table
      uint3 knee = 0;
      uint3 upper = width - 1;
      [loop] while (any(knee < upper))
      {
         const uint3 middle = (knee + upper) / 2;
         const float3 value = LoadTable(middle);
         knee = (value >= end) ? knee : (middle + 1);
         upper = (value >= end) ? middle : upper;
      }
      const uint3 start = (knee > width / 8) ? (knee - width / 8) : 0;
      const float3 start_value = LoadTable(start);
      // Texel centers "knee - start" texels apart, "(knee - start) / width" apart in the table's coordinate
      const float3 slope = max((end - start_value) * float(width) / max(float3(knee - start), 1.0), 0.0);
      const float3 knee_coords = (float3(knee) + 0.5) / float(width);
      graded = (coords > knee_coords) ? (end + slope * (coords - knee_coords)) : graded;
   }
   o0.rgb = EncodeOutput(max(lerp(scene, graded, weight), 0.0), v0.xy);
#else
   o0.rgb = EncodeOutput(abs(lerp(scene, graded, weight)), v0.xy);
#endif
#endif
}
