// The scene color holds the game's S in its 2.0 power encoding ("DecodeScene"), fp16 and unclamped once upgraded, while the
// upscalers' HDR mode takes linear light: decoded before them, encoded back after. RE4 2005's "Luma_RE4_SRGamma.hlsl" with the
// game's 2.0 power.

#include "Includes/Common.hlsl"

Texture2D<float4> source : register(t0);

float4 decode_ps(float4 position : SV_Position) : SV_Target
{
   return float4(DecodeScene(source.Load(int3(position.xy, 0)).rgb), 1.0);
}

float4 encode_ps(float4 position : SV_Position) : SV_Target
{
   return float4(EncodeScene(source.Load(int3(position.xy, 0)).rgb), 1.0);
}
