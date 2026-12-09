// Mass Effect 2 (2010) UE3 UberPostProcessBlend. See "Luma_ME2_Tonemap.hlsl".
// The filmic permutation (0xDB1022A7, 2.81.3 0x9EE2F5B0), the live gameplay one, runs the Hejl-Burgess-Dawson curve
// before the grade. The tonemap-less one (0x88CBF48C, 0xD95F610B), seen live in the early menu scene, has no curve at
// all, so the grade's own saturate is its only compression.
#if _DB1022A7 || _9EE2F5B0
#define ME2_UBER_FILMIC 1
#else
#define ME2_UBER_FILMIC 0
#endif
#include "Luma_ME2_Tonemap.hlsl"

void main(DGV_MAIN_SIGNATURE)
{
   // Alpha stays at the vanilla 0: SMAA predication reads the game's own fp16 scene, captured at this draw's t0, so
   // nothing needs depth here, and an Unreal-unit depth in an fp16 canvas alpha is a side channel no blend expects.
   o0 = float4(RunME2Uber(v5.xy, v6.xy), 0.0);
}
