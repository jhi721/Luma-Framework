// Mass Effect 2 (2010) BioSceneEffect / ImageAdjustments material, the vignette material that ends the player chain.
// This pass, not the uber, is the frame's last colour pass: its render target feeds the closing present blit. See
// "Luma_ME2_Tonemap.hlsl".
// [SystemSettings] FilmGrain=True selects vignette + film grain (0xCF0CB35A, 2.81.3 0xEA297C13) over the vignette
// alone (0x277DA7AE, 0xFEC7717C).
#if _CF0CB35A || _EA297C13
#define ME2_MATERIAL_GRAIN 1
#else
#define ME2_MATERIAL_GRAIN 0
#endif
#include "Luma_ME2_Tonemap.hlsl"

void main(DGV_MAIN_SIGNATURE)
{
   // Vanilla writes v10.w into alpha, which the pass's 0x7 write mask then discards; kept for fidelity.
   o0 = float4(RunME2Material(v5.xy, v10.xyw), v10.w);
}
