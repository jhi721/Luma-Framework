// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "Includes/DisplayMap.hlsl"
// clang-format on
#include "../Includes/DgVoodoo.hlsl"

// The outer clips (root.arc, dgVoodoo 2.87.6), one per AA option: the fp16 output sized scene S (linear in the game's 2.0 power
// encoding) to the RGBA8 canvas as sqrt(saturate(S)), where vanilla lost every value above 1. They become the display map.
// - 0xA80B1DD8 (e5c75346a3a1, FXAA3) and 0xE300448D (5a0c85cfacf3, FXAA): S from t0. FXAA3's edge metric in alpha, or t0's alpha.
// - 0xA6203791 (23410222abd0) and 0x0D0C90FA (bfa60348a6cb): t0 (0x0D0C90FA: * CBHDRFactor.y) * tReductionBlendMap's alpha + its
//   decoded color * CBHDRFactor.y, edge metric in alpha. Derived from their SM3 originals and 0xA80B1DD8's dgVoodoo layout (not
//   loaded in any captured scene).
//   0x0D0C90FA writes S itself instead of sqrt(S) (consumer unknown): it writes the display mapped canvas squared, which a later
//   sqrt encode (as every other post pass does) turns back into this canvas.
// dgVoodoo 2.81.3 twins (the Linux zip), same layout: 0x95EBDF34, 0x8C64DD78, 0xA966CB54, 0xD78EF51D, in the order above.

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
#if _A6203791 || _A966CB54 || _0D0C90FA || _D78EF51D
   const float4 reduction = ApplyDgvMask(t1.Sample(s1_s, v5.xy), cb3[46], cb3[47]);
#if _0D0C90FA || _D78EF51D
   const float3 scene = base.rgb * cb4[9].y * reduction.a + reduction.rgb * reduction.rgb * cb4[9].y;
#else
   const float3 scene = base.rgb * reduction.a + reduction.rgb * reduction.rgb * cb4[9].y;
#endif
#else
   const float3 scene = base.rgb;
#endif

   uint2 size;
   t0.GetDimensions(size.x, size.y);
   const float3 canvas = DisplayMapScene(scene, v0.xy / size);
#if _0D0C90FA || _D78EF51D
   o0.rgb = canvas * canvas;
#else
   o0.rgb = canvas;
#endif
#if _E300448D || _8C64DD78
   o0.a = base.a;
#else
   o0.a = CanvasEdgeMetric(canvas);
#endif
}
