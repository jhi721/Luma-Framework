// DOOM (2016), "binkyuvadditive", videos added to the UI or the world. The second hash is the same shader of the game's AMD set.
#include "Includes/Video.hlsl"

cbuffer freqHigh_ubo : register(b1)
{
   float4 UIMult : packoffset(c0);
}

float4 main([[vk::location(0)]] float4 tint : COLOR0, [[vk::location(2)]] float4 uv : TEXCOORD2) : SV_Target0
{
   return float4(saturate(DecodeVideo(uv.xy)) * tint.a * UIMult.x, 0.0);
}
