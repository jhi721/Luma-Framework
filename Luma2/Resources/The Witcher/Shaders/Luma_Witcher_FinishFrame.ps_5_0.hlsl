// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "Includes/DisplayMap.hlsl"
// clang-format on

// The end of a frame dgVoodoo copied into the back buffer (Main.cpp "FinishFrame"), in place of its blit's replacement.

Texture2D<float4> source : register(t0); // A copy of the back buffer

float4 main(float4 position : SV_Position) : SV_Target
{
   uint2 size;
   source.GetDimensions(size.x, size.y);
   return FinishCanvas(source.Load(int3(position.xy, 0)), position.xy / size);
}
