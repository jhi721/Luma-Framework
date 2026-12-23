// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "Includes/DisplayMap.hlsl"
// clang-format on

// The Witcher EE: dgVoodoo's present blit (ps_4_0 0x880A17D3), the canvas copied 1:1 into the swapchain after the UI. dgVoodoo only draws it
// into a back buffer of another format than its canvas; else it copies, and "Luma_Witcher_FinishFrame.ps_5_0.hlsl" does the same.
// The game has no tonemap: the fp16 canvas holds the gamma-encoded SDR image (1 = paper white, gamma 2.2 display) with the
// unclipped highlights of the lighting and the glow above 1.

Texture2D<float4> t0 : register(t0); // the canvas

void main(float4 v0 : SV_POSITION0, float2 v1 : TEXCOORD0, out float4 o0 : SV_TARGET0)
{
   uint2 size;
   t0.GetDimensions(size.x, size.y);
   o0 = FinishCanvas(t0.Load(int3(int2(v1), 0)), v0.xy / size);
}
