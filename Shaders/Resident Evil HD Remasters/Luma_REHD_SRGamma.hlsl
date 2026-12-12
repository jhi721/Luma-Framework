// The scene color holds the game's S in its 2.0 power encoding (the materials write sqrt, every post pass decodes x²),
// fp16 and unclamped once upgraded, while the upscalers' HDR mode takes linear light: decoded before them, encoded
// back after. Mirrored, so negative values survive the round trip. RE4 2005's "Luma_RE4_SRGamma.hlsl" with the game's 2.0 power.

Texture2D<float4> source : register(t0);

float4 decode_ps(float4 position : SV_Position) : SV_Target
{
   const float3 color = source.Load(int3(position.xy, 0)).rgb;
   return float4(color * abs(color), 1.0);
}

float4 encode_ps(float4 position : SV_Position) : SV_Target
{
   const float3 color = source.Load(int3(position.xy, 0)).rgb;
   return float4(sign(color) * sqrt(abs(color)), 1.0);
}
