// Thief: The Dark Project Remastered - DarkBloom: 4-tap downsample of the scene canvas (gamma encoded) into the half resolution bloom
// source, threshold, then a saturation lerp around the shader's own weighted sum.

Texture2D<float4> tBloomTex : register(t0);
SamplerState sampler_tBloomTex : register(s0);

cbuffer PostProcess_DarkBloom : register(b0)
{
   float uBloomThreshold;
   float uBloomSaturation;
   float2 uBloomTexelOffset;
}

float4 main(float4 pos : SV_POSITION, float2 uv : OUT_TEXCOORD) : SV_TARGET
{
   // Luma: each tap is clipped as the vanilla UNORM scene was: the fp16 scene carries additive particles (flames) above 1
   float4 sum = saturate(tBloomTex.SampleLevel(sampler_tBloomTex, uv - uBloomTexelOffset, 0));
   sum += saturate(tBloomTex.SampleLevel(sampler_tBloomTex, uv + uBloomTexelOffset * float2(1.0, -1.0), 0));
   sum += saturate(tBloomTex.SampleLevel(sampler_tBloomTex, uv + uBloomTexelOffset * float2(-1.0, 1.0), 0));
   sum += saturate(tBloomTex.SampleLevel(sampler_tBloomTex, uv + uBloomTexelOffset, 0));

   const float3 color = max(sum.rgb * 0.25 - uBloomThreshold, 0.0);
   // Y' (luma): the weights apply to gamma encoded values
   const float luma = dot(color, float3(0.2125, 0.7154, 0.0721));
   return float4(lerp(luma, color, uBloomSaturation), sum.a * 0.25);
}
