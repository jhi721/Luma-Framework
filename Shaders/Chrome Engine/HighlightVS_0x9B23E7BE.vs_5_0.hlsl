// Chrome Engine (Dead Island DE, Riptide DE, Dying Light): the pickup highlight VS 0x9B23E7BE, hand written from its listing. It
// draws the pulsing outline of the item under the crosshair (PS 0xA89B80B3) over the item again, with depth "EQUAL" and the item's
// world in cb3. Items of the camera-cancel template are drawn by the spliced rigid view model VS ("VIEW_MODEL 2" in
// Luma_CE_MotionTemplates.hlsl), which projects relative to the camera (Includes/CameraRelative.hlsl), so the stock world-space
// depth no longer equals theirs. For those meshes main.cpp binds at b10 a copy of the per-view b2 they drew with: this VS then
// projects with the same rows and functions, and both give the same depth bit for bit.
#include "Includes/CameraRelative.hlsl"
#include "Includes/Common.hlsl"
cbuffer cb2 : register(b2)
{
   float4 cb2[14];
}

cbuffer cb3 : register(b3)
{
   float4 cb3[3];
}

// The rigid view model draws' per-view b2, all zero when unbound (row 13: the camera position, w = 1)
cbuffer LumaHighlightView : register(b10)
{
   float4 luma_view[14];
}

void main(
    float4 v0 : POSITION0,
    out float4 o0 : SV_Position0,
    out float3 o1 : TEXCOORD0)
{
   float4 r0;
   r0.x = dot(v0.xyzw, cb3[0].xyzw);
   r0.y = dot(v0.xyzw, cb3[1].xyzw);
   r0.z = dot(v0.xyzw, cb3[2].xyzw);
   r0.w = 1;
   o0.x = dot(r0.xyzw, cb2[0].xyzw);
   o0.y = dot(r0.xyzw, cb2[1].xyzw);
   o0.z = dot(r0.xyzw, cb2[2].xyzw);
   o0.w = dot(r0.xyzw, cb2[3].xyzw);
   o1.x = dot(r0.xyzw, cb2[4].xyzw);
   o1.y = dot(r0.xyzw, cb2[5].xyzw);
   o1.z = dot(r0.xyzw, cb2[6].xyzw);
   if (luma_view[13].w != 0.0)
   {
      o0.xyw = LumaClipRelative(LumaRelativePosition(v0.xyzw, cb3[0], cb3[1], cb3[2], luma_view[13].xyz), luma_view[0], luma_view[1], luma_view[3]);
      o0.z = dot(r0.xyzw, luma_view[2].xyzw);
   }
}
