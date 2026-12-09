// Mass Effect (2007) UE3 UberPostProcessBlend, the final color pass, replaced for HDR. It's the only permutation of this
// pass in the menu and gameplay shader dump (constant fingerprint audit, dgVoodoo 2.87.3). See "Luma_ME1_Tonemap.hlsl".
#include "Luma_ME1_Tonemap.hlsl"

// All 13 interpolators declared in order, as linkage is by register (see "Luma_ME1_Tonemap.hlsl").
void main(DGV_MAIN_SIGNATURE)
{
   // The original writes alpha -0.0, which the game never reads. We write the scene depth instead: the copy pass
   // 0x1E37D75B carries it into scene A for the SMAA predication CS, whose mask measured all zero with -0.0.
   float sceneDepth;
   const float3 graded = RunME1Tonemap(v5.xy, v6.xy, sceneDepth);
   o0 = float4(graded, sceneDepth);
}
