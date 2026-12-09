// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "../Includes/DgVoodoo.hlsl" // DGV_MAIN_SIGNATURE, ApplyDgvMask
#include "Includes/BloomBlur.hlsl"
// clang-format on

// Bayonetta bloom blurs "filter01" (H, dgVoodoo 2.87.5 -> ps_5_0 0xCE62BA4B, 2.81.3 -> ps_4_0 0x4B605EEB) and "filter02" (V,
// 0x91CC01D3, 0xA5207DF1). See Includes/BloomBlur.hlsl.
void main(DGV_MAIN_SIGNATURE)
{
#if _91CC01D3 || _A5207DF1
   o0 = BloomBlur(v5.xy, float2(0.0, 1.0));
#else
   o0 = BloomBlur(v5.xy, float2(1.0, 0.0));
#endif
}
