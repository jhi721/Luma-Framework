// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "Includes/DisplayMap.hlsl"
// clang-format on

// The Witcher EE: dgVoodoo 2.87.3's present blit (ps_4_0 0x880A17D3), the canvas copied 1:1 into the swapchain after the UI.
// The game has no tonemap: the fp16 canvas holds the gamma-encoded SDR image (1 = paper white, gamma 2.2 display) with the
// unclipped highlights of the lighting and the glow above 1. Every frame goes through this blit whatever post effects the Lua
// chain ran, so the grade and the display map live here (see "DisplayMap.hlsl").

Texture2D<float4> t0 : register(t0); // the canvas

void main(float4 v0 : SV_POSITION0, float2 v1 : TEXCOORD0, out float4 o0 : SV_TARGET0)
{
   o0 = t0.Load(int3(int2(v1), 0));
   o0.a = saturate(o0.a); // additive blends pushed the unclamped canvas alpha up to 5; the unorm swapchain kept it in range
   uint2 size;
   t0.GetDimensions(size.x, size.y);
   o0.rgb = DisplayMapCanvas(o0.rgb, v0.xy / size);
}
