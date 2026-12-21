// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "Includes/DisplayMap.hlsl"
// clang-format on

// The Witcher EE: dgVoodoo 2.87.3's present blit (ps_4_0 0x880A17D3), the canvas copied 1:1 into the swapchain after the UI.
// The game has no tonemap: the fp16 canvas holds the gamma-encoded SDR image (1 = paper white, gamma 2.2 display) with the
// unclipped highlights of the lighting and the glow above 1. The display map normally ran where the GUI started (LumaData.CustomData1
// != 0, main.cpp "DrawDisplayMap"): then this only keeps the frame in range. Frames without a world (main menu, loading screens,
// videos) are mapped here whole.

Texture2D<float4> t0 : register(t0); // the canvas

void main(float4 v0 : SV_POSITION0, float2 v1 : TEXCOORD0, out float4 o0 : SV_TARGET0)
{
   o0 = t0.Load(int3(int2(v1), 0));
   o0.a = saturate(o0.a); // additive blends pushed the unclamped canvas alpha up to 5; the unorm swapchain kept it in range
   [branch] if (LumaData.CustomData1 != 0)
   {
      o0.rgb = IsNaN_Strict(o0.rgb) ? 0.0 : max(o0.rgb, 0.0);
      // SDR: the unorm swapchain clipped the GUI drawn over the mapped scene
      if (LumaSettings.DisplayMode != 1)
      {
         o0.rgb = saturate(o0.rgb);
      }
      return;
   }
   uint2 size;
   t0.GetDimensions(size.x, size.y);
   o0.rgb = DisplayMapCanvas(o0.rgb, v0.xy / size);
}
