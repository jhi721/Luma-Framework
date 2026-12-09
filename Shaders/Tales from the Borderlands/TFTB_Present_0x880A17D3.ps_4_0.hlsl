// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "Includes/TFTB_DisplayMap.hlsl"
// clang-format on

// dgVoodoo's present blit (ps_4_0, the same bytecode in every dgVoodoo game) copies the frame 1:1 into the swap chain after the UI.
// When "LumaData.CustomData1" != 0 the display map already ran (after the AA slot, or a Bink video covered the frame), so this only
// keeps the fp16 frame in range. Otherwise we map the whole frame here, UI included.
// Adapted from the Kung Fu Panda mod's "KFP_Present".

Texture2D<float4> t0 : register(t0); // The frame

void main(float4 v0 : SV_POSITION0, float2 v1 : TEXCOORD0, out float4 o0 : SV_TARGET0)
{
   o0 = t0.Load(int3(int2(v1), 0));
   o0.a = saturate(o0.a); // The unorm swap chain kept the alpha in range
   [branch] if (LumaData.CustomData1 != 0)
   {
      o0.rgb = IsNaN_Strict(o0.rgb) ? 0.0 : max(o0.rgb, 0.0);
      // SDR: the unorm swap chain clipped the UI drawn after the display map
      o0.rgb = (LumaSettings.DisplayMode == 1) ? o0.rgb : saturate(o0.rgb);
      return;
   }
   uint2 size;
   t0.GetDimensions(size.x, size.y);
   o0.rgb = DisplayMapCanvas(o0.rgb, v0.xy / size);
}
