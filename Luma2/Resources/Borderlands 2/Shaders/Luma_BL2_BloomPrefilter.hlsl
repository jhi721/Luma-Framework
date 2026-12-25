// The bright pass of Core's bloom pyramid, drawn at the tonemap (Main.cpp) from the fp16 scene, Karis averaged.
// clang-format off
#include "Includes/Common.hlsl"
// clang-format on

// The game's own ramp: the whole color is kept, over a max channel range of 2 above the area's threshold (Params::threshold, which
// Main.cpp reads from the game's bright pass). That pass reads a scene divided by 4 and multiplies it back, this one the scene itself.
float3 GetBloomSource(float3 color)
{
   // One pixel that isn't finite would spread over the whole kernel
   color = all(abs(color) <= FLT_MAX) ? max(color, 0.0) : 0.0;
   return color * saturate((max3(color) - LumaData.CustomData3) * 0.5);
}

#define LUMA_BLOOM_THRESHOLD_FUNCTION(color) GetBloomSource(color)

#include "Core/Luma_Bloom.hlsl"
