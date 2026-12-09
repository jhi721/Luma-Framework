// The scene is dgVoodoo's back buffer as its fp16 mirror, gamma 2.2 encoded (1 = paper white, the values above it kept by the mirror),
// while the upscalers' HDR mode takes linear light: decoded before them, encoded back after. Mirrored, so negative values survive the
// round trip. Dead Space Trilogy's "Luma_DS_SRGamma.hlsl".

#include "../Includes/Color.hlsl"

Texture2D<float4> source : register(t0);

float4 decode_ps(float4 position : SV_Position) : SV_Target
{
   return float4(gamma_to_linear(source.Load(int3(position.xy, 0)).rgb, GCT_MIRROR), 1.0);
}

float4 encode_ps(float4 position : SV_Position) : SV_Target
{
   return float4(linear_to_gamma(source.Load(int3(position.xy, 0)).rgb, GCT_MIRROR), 1.0);
}
