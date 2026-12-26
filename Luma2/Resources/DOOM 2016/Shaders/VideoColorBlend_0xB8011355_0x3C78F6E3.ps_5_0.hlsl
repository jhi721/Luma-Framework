// DOOM (2016), "binkyuvcolor2blend", videos blended in a color. The second hash is the same shader of the game's AMD set.
#include "Includes/Video.hlsl"

cbuffer freqHigh_ubo : register(b1)
{
   float4 Color2 : packoffset(c0);
}

float4 main([[vk::location(2)]] float4 uv : TEXCOORD2) : SV_Target0
{
   return float4(saturate(DecodeVideo(uv.xy)) * saturate(Color2.rgb) * Color2.a, 0.0);
}
