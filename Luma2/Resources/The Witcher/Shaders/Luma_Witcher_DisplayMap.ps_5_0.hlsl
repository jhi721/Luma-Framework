// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "Includes/DisplayMap.hlsl"
// clang-format on

// The HDR display map where the GUI starts (Main.cpp "DrawDisplayMap"), before the HUD, menus and 3D GUI models draw over the scene.

Texture2D<float4> source : register(t0); // A copy of the canvas

float4 main(float4 position : SV_Position) : SV_Target
{
   float4 color = source.Load(int3(position.xy, 0));
   uint2 size;
   source.GetDimensions(size.x, size.y);
   color.rgb = DisplayMapCanvas(color.rgb, position.xy / size, true);
   return color;
}
