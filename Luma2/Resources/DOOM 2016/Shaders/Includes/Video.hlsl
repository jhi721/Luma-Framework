#ifndef DOOM_2016_VIDEO_HLSL
#define DOOM_2016_VIDEO_HLSL

#include "Includes/Common.hlsl"

// The game's Bink videos: planes of Y'CbCr to R'G'B'. The game has three such shaders and decodes every video as BT.601 in limited range.
// That's right for its few Bink 1 files only. The Bink 2 ones are in full range, by the matrix that Bink gives with each file: vanilla clips
// their shadows below 16 and their highlights above 235. Main.cpp tells which one it is, in the constants.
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

// As the game: up to 1.16 for what is above white. Without its negative values, which the UI's 8 bit target and the scene's R11G11B10_FLOAT didn't
// keep, but its 16 bit one would.
float3 DecodeLimitedVideo(float2 uv)
{
   const float luma = SAMPLE(LumaPlane, uv).x * 1.16412353515625;
   const float cr = SAMPLE(CrPlane, uv).x;
   const float cb = SAMPLE(CbPlane, uv).x;
   return max(0.0, float3(luma + 1.595794677734375 * cr - 0.870655059814453125, luma - 0.8134765625 * cr - 0.391448974609375 * cb + 0.529705047607421875, luma + 2.017822265625 * cb - 1.081668853759765625));
}

// For the UI and the world
float3 DecodeVideo(float2 uv, bool isLimited)
{
   return isLimited ? DecodeLimitedVideo(uv) : saturate(DecodeVideo(uv));
}

#endif // DOOM_2016_VIDEO_HLSL
