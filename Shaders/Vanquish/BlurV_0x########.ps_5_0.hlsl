// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "../Includes/DgVoodoo.hlsl" // DGV_MAIN_SIGNATURE, ApplyDgvMask
#include "Includes/BloomBlur.hlsl"
// clang-format on

// Vanquish bloom blur "filter02" (V, dgVoodoo 2.87.6 -> ps_5_0 0xCC2E3748, 2.81.3 -> ps_4_0 0x36CCFFDC, without alpha test) and its
// alpha test variants ("shader_hashes_BlurV" in main.cpp): the taps at +-1.5 / +-3.5 texels of 176, times c184
// (cb4[192]). See "Includes/BloomBlur.hlsl".

// dgVoodoo's alpha test variants (see "DgvAlphaTest"), each hash pair being dgVoodoo 2.87.6's ps_5_0 translation and 2.81.3's
// ps_4_0 one. They have the base pass' body in the offline dumps; none was seen in game.
#if _3B0C76B0 || _918D9D54
#define ALPHA_TEST 1
#elif _8D9CA7F2 || _3901D0F8
#define ALPHA_TEST 2
#else
#define ALPHA_TEST 0
#endif

void main(DGV_MAIN_SIGNATURE)
{
   o0 = BloomBlur(v5.xy, float2(0.0, 1.5 / 176.0), float2(0.0, 3.5 / 176.0));
   DgvAlphaTest(o0.a, cb3[8].z, ALPHA_TEST);
}
