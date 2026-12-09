// Mirror's Edge - Bink movie pass (Y'CbCr -> R'G'B', D3D9 Q131073; dgVoodoo 2.87.5 -> ps_5_0 0xE41621CF, 2.81.3 -> ps_4_0
// 0x7EBF990A) and its alpha variant (D3D9 Q-1826684928; 0xB19ED21F, 0xC430F4E0). Same hash and body as BL2's
// (Video_0xE41621CF there).
// The Y'CbCr -> R'G'B' matrix is PsConstants[8..10], PsConstants[11] = (constant column, -, -, alpha). dgVoodoo dropped the SM3
// saturate (the UNORM canvas clamped for free), so it is restored before the light AutoHDR.
// clang-format off
#include "Includes/Common.hlsl"
#include "Includes/GameBindings.hlsl" // DgvConstants, PsConstants, DgVoodoo.hlsl
// clang-format on

// The alpha variant: alpha from a 4th plane (t3) times PsConstants[11].w
#if _B19ED21F || _C430F4E0
#define BINK_ALPHA 1
#else
#define BINK_ALPHA 0
#endif

Texture2D<float4> t0 : register(t0); // Y'
Texture2D<float4> t1 : register(t1); // Cb/Cr
Texture2D<float4> t2 : register(t2); // Cr/Cb
#if BINK_ALPHA
Texture2D<float4> t3 : register(t3); // alpha
#endif
SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);
SamplerState s2_s : register(s2);
#if BINK_ALPHA
SamplerState s3_s : register(s3);
#endif

void main(DGV_MAIN_SIGNATURE)
{
   const float luma = ApplyDgvMask(t0.Sample(s0_s, v5.xy), DgvConstants[44], DgvConstants[45]).x; // Y'
   const float cb = ApplyDgvMask(t1.Sample(s1_s, v5.xy), DgvConstants[46], DgvConstants[47]).x;
   const float cr = ApplyDgvMask(t2.Sample(s2_s, v5.xy), DgvConstants[48], DgvConstants[49]).x;
   const float4 ycbcr = float4(luma, cb, cr, PsConstants[11].x);
   float3 color = saturate(float3(dot(PsConstants[8], ycbcr), dot(PsConstants[9], ycbcr), dot(PsConstants[10], ycbcr)));
#if BINK_ALPHA
   o0.w = ApplyDgvMask(t3.Sample(s3_s, v5.xy), DgvConstants[50], DgvConstants[51]).x * PsConstants[11].w;
#else
   o0.w = PsConstants[11].w;
#endif

   color = gamma_to_linear(color);
   // PumboAutoHDR also no-ops in SDR output (peak == paper white)
   color = VideoAutoHDR(color, LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
   o0.xyz = linear_to_gamma(color * GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true));
}
