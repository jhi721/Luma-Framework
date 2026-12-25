// DOOM (2016), the tonemap. The second hash is the same shader of the game's AMD set.
// It writes the same color twice. Target 1 is what the final pass reads: it gets Luma's canvas (see "Includes/Common.hlsl"). Target 0
// is the game's view color, which other passes may read, so it keeps the vanilla output.
// "Luma_DOOM_Tonemap.hlsl" draws in its place where it can.
#define COMPUTE 0
#include "Includes/TonemapPass.hlsl"

void main(
   [[vk::location(2)]] float4 texCoord0 : TEXCOORD2, // x: the exposure
   float4 position : SV_Position,
   out float4 target0 : SV_Target0,
   out float4 target1 : SV_Target1)
{
   const float2 uv = position.xy * RenderPositionToViewTexture.zw + RenderPositionToViewTexture.xy;
   float3 vanilla;
   float3 canvas;
   TonemapPass(texCoord0.x, uv, uint2(position.xy), position.xy, vanilla, canvas);
   target0 = float4(vanilla, 1.0);
   target1 = float4(canvas, 1.0);
}
