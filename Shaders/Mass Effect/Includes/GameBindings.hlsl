#ifndef LUMA_ME1_GAME_BINDINGS
#define LUMA_ME1_GAME_BINDINGS

#include "../../Includes/DgVoodoo.hlsl"
#include "../../Includes/UE3Grade.hlsl" // PowUE3, UE3Grade

// Bindings shared by the replaced passes (tonemap, DoF/bloom gather and blend, Bink video), and nothing else. No
// textures, samplers or b4 row aliases, as their meaning depends on the pass (t0 is the scene in the post passes and the
// Y' plane in Video, cb4[8] is "DoFParams" or a matrix row).

// b3/b4 are dgVoodoo's D3D9 constant mirrors, declared at the original's sizes (CB3[77], CB4[236]).
cbuffer DgVoodooState : register(b3)
{
   float4 DgvConstants[77] : packoffset(c0);
}

cbuffer PixelShaderConstants : register(b4)
{
   float4 PsConstants[236] : packoffset(c0);
}

// dgVoodoo's texture format emulation masks, one (mask, fill) pair per sampler slot: s0 at 44/45, s1 at 46/47, s2 at
// 48/49. Every texture fetch in a translated shader is followed by this pair, and dropping it shifts the color.
#define DgvMaskT0 DgvConstants[44]
#define DgvFillT0 DgvConstants[45]
#define DgvMaskT1 DgvConstants[46]
#define DgvFillT1 DgvConstants[47]
#define DgvMaskT2 DgvConstants[48]
#define DgvFillT2 DgvConstants[49]

// UE3's depth of field blur weight at the linear "depth", as both the gather and the uber grade compute it. The rows are
// passed in, each pass naming them from its own register map: "dofParams" .x focus distance, .y 1/range, .z falloff
// exponent, and "dofMaxBlur" .x max blur near, .y max blur far.
float DoFBlurAmount(float depth, float4 dofParams, float4 dofMaxBlur)
{
   const float signedDistance = depth - dofParams.x;
   const float normalizedDistance = saturate(abs(signedDistance) * dofParams.y);
   const float maxBlur = (signedDistance >= 0.0) ? dofMaxBlur.y : dofMaxBlur.x;
   return min(PowUE3(normalizedDistance.xxx, dofParams.zzz).x, maxBlur);
}

#endif // LUMA_ME1_GAME_BINDINGS
