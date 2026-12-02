// Medal of Honor: Airborne UE3 UberPostProcessBlend final color pass (VS 0x3C98E35B), the only permutation of this pass
// in the dump (constant fingerprint audit). The HDR replacement is in "Luma_MOHA_Tonemap.hlsl".
#include "Luma_MOHA_Tonemap.hlsl"

void main(DGV_MAIN_SIGNATURE)
{
   // The original writes alpha -0.0. The canvas' alpha is never read: the HUD blends with srcAlpha=zero/destAlpha=one,
   // and the final copy into the scRGB swapchain ignores it.
   o0 = float4(RunMOHATonemap(v5.xy, v6.xy), -0.0);
}
