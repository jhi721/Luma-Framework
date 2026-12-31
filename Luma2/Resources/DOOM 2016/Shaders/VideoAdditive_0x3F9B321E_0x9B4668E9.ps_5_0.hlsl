// DOOM (2016), "binkyuvadditive", videos added to the UI or the world. The second hash is the same shader of the game's AMD set.
#include "Includes/Video.hlsl"

cbuffer freqHigh_ubo : register(b1)
{
   float4 UIMult : packoffset(c0); // The game's shader reads x only. w: Luma's, negative for a video in limited range (Main.cpp).
}

float4 main([[vk::location(0)]] float4 tint : COLOR0, [[vk::location(2)]] float4 uv : TEXCOORD2) : SV_Target0
{
   return float4(DecodeVideo(uv.xy, UIMult.w < 0.0) * tint.a * UIMult.x, 0.0);
}
