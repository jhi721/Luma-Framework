// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "Includes/DisplayMap.hlsl"
// clang-format on
#include "../Includes/DgVoodoo.hlsl"

// The inner clips (root.arc, dgVoodoo 2.87.6): the 4:3 frame (sqrt encoded, fp16 once upgraded) decoded, * CBHDRFactor.y, clamped to
// [0, 1], before FXAA, DOF, TV noise, the bloom add and the color correct. The 3D scene goes above 1 there: the upper bound goes.
// - 0x895EBA03 (faf811924b8b, FXAA3): sqrt out, FXAA3's edge metric (BT.601 weighted sum of the clipped S) in alpha.
// - 0x51E96FED (857a948bd305): sqrt out, t0's alpha.
// - 0xEEBC44D8 (a52e426a7791): t0 * CBHDRFactor.y * tReductionBlendMap's alpha + its decoded color * CBHDRFactor.y, linear out, t0's
//   alpha.
// 0x51E96FED and 0xEEBC44D8 are derived from their SM3 originals and 0x895EBA03's dgVoodoo layout (not loaded in any captured scene).
// dgVoodoo 2.81.3 twins (the Linux zip), same layout: 0x405009A5, 0xE619D68A, 0x67BDFFFD, in the order above.
// RE0 has no outer clip: it draws these again into the output sized canvas, flagged by main.cpp ("LumaData.CustomData1" 1), and that
// instance takes the outer clips' display map instead of the clip.

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: the texture masks, one (and, or) pair per sampler, s0 at 44/45
}

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // The D3D9 PS constants, c<N> at cb4[N + 8]: CBHDRFactor (c1) at 9
}

Texture2D<float4> t0 : register(t0); // tBaseMap
Texture2D<float4> t1 : register(t1); // tReductionBlendMap
SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);

void main(DGV_MAIN_SIGNATURE)
{
   const float4 base = ApplyDgvMask(t0.Sample(s0_s, v5.xy), cb3[44], cb3[45]);
#if _EEBC44D8 || _67BDFFFD
   const float4 reduction = ApplyDgvMask(t1.Sample(s1_s, v5.xy), cb3[46], cb3[47]);
   const float3 scene = base.rgb * cb4[9].y * reduction.a + reduction.rgb * reduction.rgb * cb4[9].y;
#else
   const float3 scene = base.rgb * base.rgb * cb4[9].y;
#endif

   [branch] if (LumaData.CustomData1 == 1)
   {
      uint2 size;
      t0.GetDimensions(size.x, size.y);
      const float3 canvas = DisplayMapScene(scene, v0.xy / size);
#if _EEBC44D8 || _67BDFFFD
      o0.rgb = canvas * canvas;
#else
      o0.rgb = canvas;
#endif
#if _895EBA03 || _405009A5
      o0.a = CanvasEdgeMetric(canvas);
#else
      o0.a = base.a;
#endif
      return;
   }

#if TONEMAP_TYPE <= 0
   const float3 clipped = saturate(scene);
#else
   const float3 clipped = max(scene, 0.0); // Also drops NaN
#endif

#if _EEBC44D8 || _67BDFFFD
   o0.rgb = clipped;
#else
   o0.rgb = sqrt(clipped);
#endif
#if _895EBA03 || _405009A5
   o0.a = dot(saturate(scene), float3(0.299, 0.587, 0.114));
#else
   o0.a = base.a;
#endif
}
