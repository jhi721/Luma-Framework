// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "../Includes/DgVoodoo.hlsl" // DGV_MAIN_SIGNATURE, ApplyDgvMask
#include "Includes/BloomBlur.hlsl"
// clang-format on

// Vanquish bloom blur "filter01" (H, dgVoodoo 2.87.6 -> ps_5_0 0x55E02134, 2.81.3 -> ps_4_0 0xE4C43DF5, without alpha test) and its
// alpha test variants ("shader_hashes_BlurH" in main.cpp): the taps at +-1.5 / +-3.5 texels of 320, times c184
// (cb4[192]). See "Includes/BloomBlur.hlsl".

// dgVoodoo's alpha test variants (see "DgvAlphaTest"), each hash pair being dgVoodoo 2.87.6's ps_5_0 translation and 2.81.3's
// ps_4_0 one. They have the base pass' body in the offline dumps; none was seen in game.
#if _383F18C2 || _C51AC86F
#define ALPHA_TEST 1
#elif _CCB5D7CF || _92DAACE5
#define ALPHA_TEST 2
#else
#define ALPHA_TEST 0
#endif

void main(DGV_MAIN_SIGNATURE)
{
   o0 = BloomBlur(v5.xy, float2(1.5 / 320.0, 0.0), float2(3.5 / 320.0, 0.0));
   DgvAlphaTest(o0.a, cb3[8].z, ALPHA_TEST);
}
