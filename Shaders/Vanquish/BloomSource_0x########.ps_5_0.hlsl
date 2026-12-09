// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "../Includes/DgVoodoo.hlsl" // DGV_MAIN_SIGNATURE, ApplyDgvMask
// clang-format on

// Vanquish bloom source "filter05" (shader.dat, dgVoodoo 2.87.6 -> ps_5_0 0x8B6A8D61, 2.81.3 -> ps_4_0 0x29FE50C2, the same hashes
// and math as Bayonetta's) and its alpha test variants ("shader_hashes_BloomSource" in main.cpp): the scene into the fixed size
// 320x176 bloom target, then each level into the next. rgb * 2 and alpha = (a * c184.x + Y' - c184.y) * c184.w (c184 = cb4[192]),
// the threshold the gather pass weighs the bloom by. Transcribed from the translated disassembly. Vanilla reads one bilinear tap per
// target texel: 4x reduction at 720p, 12x at 4K, where small highlights flicker and drop out of the bloom.
// In Luma Bloom's chain (main.cpp "DrawBloomPass", LumaData.CustomData1 1) it averages the outputs of every source texel under the
// target texel. Each tap is clamped as the 8-bit scene stored it: the scene is fp16 and HDR now (alpha above 1 from additive draws),
// and the bloom stays vanilla bounded.

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: [44]/[45] t0's masks
}

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // D3D9 constants at c<N> = cb4[N + 8]
}

Texture2D<float4> t0 : register(t0); // scene
SamplerState s0_s : register(s0);

// dgVoodoo's alpha test variants (see "DgvAlphaTest"), each hash pair being dgVoodoo 2.87.6's ps_5_0 translation and 2.81.3's
// ps_4_0 one. They have the base pass' body in the offline dumps; none was seen in game.
#if _AD095D6B || _2A79AB5C
#define ALPHA_TEST 1
#elif _9C312037 || _2F68CC26
#define ALPHA_TEST 2
#else
#define ALPHA_TEST 0
#endif

// The vanilla output of one source sample, clamped as the 8-bit target stores it
float4 BloomSource(float4 sample)
{
   const float4 scene = saturate(ApplyDgvMask(sample, cb3[44], cb3[45]));
   return saturate(float4(scene.rgb + scene.rgb, (scene.a * cb4[192].x + dot(scene.rgb, kLumaWeights) - cb4[192].y) * cb4[192].w));
}

void main(DGV_MAIN_SIGNATURE)
{
   [branch] if (LumaData.CustomData1 == 1)
   {
      float2 size;
      t0.GetDimensions(size.x, size.y);
      // The source texels under one target texel (4 x 4.1 from the 4K scene into Luma Bloom's 960x528), one tap each. The mean of
      // the clamped outputs, not the output of the mean: the threshold's floor at 0 would let a dark part cancel a bright one.
      const float2 footprint = float2(abs(ddx(v5.x)), abs(ddy(v5.y))) * size;
      const int2 taps = clamp(int2(ceil(footprint)), 1, 16);
      const float2 step = footprint / (taps * size);
      const float2 first = v5.xy - 0.5 * (taps - 1) * step;
      float4 sum = 0.0;
      for (int y = 0; y < taps.y; y++)
      {
         for (int x = 0; x < taps.x; x++)
         {
            sum += BloomSource(t0.SampleLevel(s0_s, first + float2(x, y) * step, 0.0));
         }
      }
      o0 = sum / (taps.x * taps.y);
   }
   else
   {
      o0 = BloomSource(t0.Sample(s0_s, v5.xy));
   }
   DgvAlphaTest(o0.a, cb3[8].z, ALPHA_TEST);
}
