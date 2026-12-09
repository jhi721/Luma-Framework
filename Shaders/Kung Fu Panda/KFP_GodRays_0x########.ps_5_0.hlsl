// Hashes registered from C++ ("redirected_shader_hashes"): originally 0x75DFA531.
// Kung Fu Panda: god rays (Game.exe VA 0x9354F0, dgVoodoo 2.87.6 -> ps_5_0 0x75DFA531, 2.81.3 -> ps_4_0 0xF66BA3F6). A radial
// blur toward the sun in the 1/4 res bloom target: 6 draws per frame read the same source, each 8 taps along the ray (the VS writes
// the 8 UVs into v5..v12, v5 at the pixel), weights c0.x..c1.w; the first draw blends with SRC_ALPHA, the rest add.
// Vanilla samples each tap once, so the 48 taps show as discrete copies (stripes) along the ray, worse the higher the resolution.
// Each tap is box filtered over its own spacing along the ray instead: same weights, centroid and ray length, no gaps.

#include "../Includes/DgVoodoo.hlsl"

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: [44]/[45] t0's masks
}

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // D3D9 constants at c<N> = cb4[N + 8]: c0.xyzw, c1.xyzw the 8 tap weights
}

Texture2D<float4> t0 : register(t0);
SamplerState s0_s : register(s0);

static const int SUB_TAPS = 4;

void main(DGV_MAIN_SIGNATURE)
{
   const float2 uvs[8] = {v5.xy, v6.xy, v7.xy, v8.xy, v9.xy, v10.xy, v11.xy, v12.xy};
   const float weights[8] = {cb4[8].x, cb4[8].y, cb4[8].z, cb4[8].w, cb4[9].x, cb4[9].y, cb4[9].z, cb4[9].w};

   float4 sum = 0.0;
   [unroll] for (int i = 0; i < 8; i++)
   {
      const float2 step_uv = uvs[min(i + 1, 7)] - uvs[min(i, 6)]; // The last tap reuses the previous spacing
      float4 tap = 0.0;
      [unroll] for (int j = 0; j < SUB_TAPS; j++)
      {
         const float offset = (j + 0.5) / SUB_TAPS - 0.5;
         tap += ApplyDgvMask(t0.Sample(s0_s, uvs[i] + step_uv * offset), cb3[44], cb3[45]);
      }
      sum += tap * (weights[i] / SUB_TAPS);
   }
   // The vanilla UNORM target clamped the output before blending
   o0 = saturate(sum);
}
