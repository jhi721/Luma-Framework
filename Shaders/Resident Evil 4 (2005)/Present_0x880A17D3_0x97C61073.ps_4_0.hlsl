// dgVoodoo's present blit (ps_4_0, the same bytecode in every dgVoodoo game and in 2.87.6 and 2.81.3): the D3D9 back buffer copied 1:1
// into the swapchain. The whole frame is display mapped here (see "DisplayMap.hlsl").
// 0x97C61073 is the blit with dgVoodoo's colour adjustment and 256 entry gamma ramp table (cb2), taken while the D3D9 gamma ramp isn't
// identity. Both are dropped: the table is an 8 bit lookup of a saturated frame, which would clip the HDR frame.
// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "Includes/DisplayMap.hlsl"
// clang-format on

Texture2D<float4> t0 : register(t0); // The frame

void main(float4 v0 : SV_POSITION0, float2 v1 : TEXCOORD0, out float4 o0 : SV_TARGET0)
{
   o0 = t0.Load(int3(int2(v1), 0));
   o0.a = saturate(o0.a); // Blends can push the fp16 frame's alpha out of range, which vanilla's UNORM back buffer clipped
   uint2 size;
   t0.GetDimensions(size.x, size.y);
   o0.rgb = DisplayMapCanvas(o0.rgb, v0.xy / size);
}
