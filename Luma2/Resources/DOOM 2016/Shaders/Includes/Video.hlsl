#ifndef DOOM_2016_VIDEO_HLSL
#define DOOM_2016_VIDEO_HLSL

#include "Includes/Common.hlsl"

// The game's Bink videos: planes of Y'CbCr to R'G'B'. The game has three such shaders and decodes every video as BT.601 in limited range.
// That's right for its few Bink 1 files only. The Bink 2 ones are in full range, by the matrix that Bink gives with each file: vanilla clips
// their shadows below 16 and their highlights above 235. Ours are for those, Main.cpp leaves the others to the game's shaders.
GAME_TEXTURE(LumaPlane, 2) // Y'
GAME_TEXTURE(CrPlane, 3)
GAME_TEXTURE(CbPlane, 4)

float3 DecodeVideo(float2 uv)
{
   const float luma = SAMPLE(LumaPlane, uv).x;
   const float cr = SAMPLE(CrPlane, uv).x - 128.0 / 255.0;
   const float cb = SAMPLE(CbPlane, uv).x - 128.0 / 255.0;
   return float3(luma + 1.402 * cr, luma - 0.344136 * cb - 0.714136 * cr, luma + 1.772 * cb);
}

#endif // DOOM_2016_VIDEO_HLSL
