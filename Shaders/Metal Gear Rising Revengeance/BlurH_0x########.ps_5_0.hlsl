// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "../Includes/DgVoodoo.hlsl" // DGV_MAIN_SIGNATURE, ApplyDgvMask
#include "Includes/BloomBlur.hlsl"
// clang-format on

// MGR:R bloom blur "filter01" (H, dgVoodoo 2.87.5 -> ps_5_0 0xBBDF2A11, 2.81.3 -> ps_4_0 0xF3000FB7, without alpha test) and its
// alpha test variants ("shader_hashes_BlurH" in main.cpp): the taps at +-1.5 / +-3.5 texels of 320, the glare colour
// lerp(g_GlareColor1, g_GlareColor2, alpha) (c185 / c186 = cb4[193] / cb4[194]) on rgb, then times c184 (cb4[192]). See
// "Includes/BloomBlur.hlsl".

// dgVoodoo's alpha test variants (see "DgvAlphaTest"), each hash pair being dgVoodoo 2.87.5's ps_5_0 translation and 2.81.3's
// ps_4_0 one. They have the base pass' body in the offline dumps; none was seen in game.
#if _9F72067C || _C382D5B7
#define ALPHA_TEST 1
#elif _07C81AB1 || _696374C5
#define ALPHA_TEST 2
#else
#define ALPHA_TEST 0
#endif

void main(DGV_MAIN_SIGNATURE)
{
   float4 color = BloomBlur(v5.xy, float2(1.5 / 320.0, 0.0), float2(3.5 / 320.0, 0.0));
   color.rgb *= lerp(cb4[193].rgb, cb4[194].rgb, color.a);
   o0 = color * cb4[192];
   DgvAlphaTest(o0.a, cb3[8].z, ALPHA_TEST);
}
