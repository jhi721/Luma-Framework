// Medal of Honor: Airborne Bink movie pass (Y'CbCr to R'G'B', VS 0x4A36949B): the vanilla clamp, plus a light AutoHDR
// in HDR.
//
// The game's pre-rendered movies (EA and Danger Close logos, mission FMVs) decode to three planes (Y' t0, Cb t1, Cr t2),
// and one fullscreen quad converts them straight onto the canvas, without the scene passes (UberPostProcessBlend
// 0xB9548800, FGammaCorrection 0x52B868E0). So in HDR a movie would sit flat at paper white while everything else has
// highlights: we restore the vanilla clamp, then apply a light PumboAutoHDR, as the BL2/TPS port does
// ("Video_0xE41621CF").
//
// The only permutation: its limited range BT.601 constants have no other hit in the dumps, and it draws only movies.
//
// The body is transcribed from dgVoodoo's ps_5_0 translation of 0x1AAC12AD. The cb3 and/or pairs are dgVoodoo's texture
// format emulation (mask and fill), kept exactly through "ApplyDgvMask". Two details differ from BL2 and both matter: the
// tint and alpha come from the vertex color (v2), not a cbuffer row, and vanilla saturates in only one of the two gamma
// branches (see below).

// clang-format off
#include "Includes/Common.hlsl"       // game-local: pulls GameCBuffers (LumaGameSettings VideoAutoHDR* fields) + shared Common
#include "Includes/GameBindings.hlsl" // b3/b4, the dgVoodoo masks, ApplyDgvMask
// clang-format on

Texture2D<float4> t0 : register(t0); // Y' plane
Texture2D<float4> t1 : register(t1); // Cb plane
Texture2D<float4> t2 : register(t2); // Cr plane

SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);
SamplerState s2_s : register(s2);

// Only COLOR0 (v2, centroid: the tint and alpha) and TEXCOORD0 (v5.xy, the movie UV) are read.
void main(DGV_MAIN_SIGNATURE)
{
   // The planes through dgVoodoo's masks, as in the original. All three share v5.xy.
   float3 yuv;
   yuv.x = ApplyDgvMask(t0.Sample(s0_s, v5.xy), DgvMaskT0, DgvFillT0).x - 0.0625; // Y', limited range (16/256)
   yuv.y = ApplyDgvMask(t1.Sample(s1_s, v5.xy), DgvMaskT1, DgvFillT1).x - 0.5;    // Cb
   yuv.z = ApplyDgvMask(t2.Sample(s2_s, v5.xy), DgvMaskT2, DgvFillT2).x - 0.5;    // Cr

   // Y'CbCr to R'G'B', BT.601 limited range, with the original's literals. Green is the only three term row.
   float3 rgb;
   rgb.r = dot(float2(1.164383, 1.596027), yuv.xz);
   rgb.g = dot(float3(1.164383, -0.391762, -0.812968), yuv.xyz);
   rgb.b = dot(float2(1.164383, 2.017232), yuv.xy);

   rgb *= v2.xyz; // The vertex color's tint, which carries the movie fades

   // The original's gamma branch: the pow is skipped when the exponent is exactly 1
   const float gammaExp = PsConstants[8].x;
   rgb = (gammaExp == 1.0) ? rgb : pow(saturate(rgb), gammaExp);

   // The vanilla clamp: the original saturates only in the pow branch, and the 8 bit unorm canvas clipped the other's
   // overshoot. Luma's fp16 canvas clips nothing.
   rgb = saturate(rgb);

   float3 lin = gamma_to_linear(rgb);
   // A light AutoHDR, off = flat SDR at paper white. PumboAutoHDR does nothing in SDR (peak = paper white), so there's
   // no display branch.
   lin = VideoAutoHDR(lin, LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);

   // The scene passes' pre-scale, so movies land at the game's paper white. The canvas is gamma space, and the
   // composition decodes it at present.
   o0.rgb = linear_to_gamma(lin * GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true));
   o0.w = v2.w; // Vanilla alpha, from the vertex color
}
