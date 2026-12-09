// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "Includes/TFTB_DisplayMap.hlsl"
// clang-format on

// The HDR display map after the AA slot, before the UI (see "TFTB_DisplayMap.hlsl")

Texture2D<float4> source : register(t0); // The frame (the AA slot drew it here, or a copy)

float4 main(float4 position : SV_Position) : SV_Target
{
   float4 color = source.Load(int3(position.xy, 0));
   uint2 size;
   source.GetDimensions(size.x, size.y);
   color.rgb = DisplayMapCanvas(color.rgb, position.xy / size);
   return color;
}
