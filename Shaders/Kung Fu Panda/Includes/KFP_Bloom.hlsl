#ifndef KFP_BLOOM_HLSL
#define KFP_BLOOM_HLSL

#include "../../Includes/DgVoodoo.hlsl"

// A uniform cubic B-spline in 4 bilinear fetches (Sigg & Hadwiger, "Fast Third-Order Texture Filtering"; Luma's "Bloom.hlsl" upsample).
// Its weights are never negative: no ringing, and no negatives from the non negative bloom. "linear_sampler" must filter linearly.
float3 SampleBloomBSpline(Texture2D<float4> bloom, SamplerState linear_sampler, float2 uv, float4 mask, float4 fill)
{
   float2 size;
   bloom.GetDimensions(size.x, size.y);
   const float2 texel = uv * size - 0.5;
   const float2 index = floor(texel);
   const float2 fraction = texel - index;
   const float2 one_minus = 1.0 - fraction;
   const float2 w0 = one_minus * one_minus * one_minus / 6.0;
   const float2 w1 = 2.0 / 3.0 - 0.5 * fraction * fraction * (2.0 - fraction);
   const float2 w2 = 2.0 / 3.0 - 0.5 * one_minus * one_minus * (2.0 - one_minus);
   const float2 w3 = fraction * fraction * fraction / 6.0;
   const float2 g0 = w0 + w1;
   const float2 g1 = w2 + w3;
   const float2 uv0 = (index + w1 / g0 - 0.5) / size;
   const float2 uv1 = (index + w3 / g1 + 1.5) / size;

   const float3 tap00 = ApplyDgvMask(bloom.SampleLevel(linear_sampler, float2(uv0.x, uv0.y), 0.0), mask, fill).rgb;
   const float3 tap10 = ApplyDgvMask(bloom.SampleLevel(linear_sampler, float2(uv1.x, uv0.y), 0.0), mask, fill).rgb;
   const float3 tap01 = ApplyDgvMask(bloom.SampleLevel(linear_sampler, float2(uv0.x, uv1.y), 0.0), mask, fill).rgb;
   const float3 tap11 = ApplyDgvMask(bloom.SampleLevel(linear_sampler, float2(uv1.x, uv1.y), 0.0), mask, fill).rgb;
   const float3 row0 = lerp(tap10, tap00, g0.x);
   const float3 row1 = lerp(tap11, tap01, g0.x);
   return lerp(row1, row0, g0.y);
}

// The bloom (1/4 res) where the composites read it, B-spline filtered (vanilla's one bilinear fetch showed the target's blocks at 4K).
// Saturated as the UNORM bloom target was (the glow sprites blend into it additively), then scaled by "Bloom Intensity". Needs the
// game-local "Common.hlsl" ("LumaSettings") included first.
float3 SampleBloom(Texture2D<float4> bloom, SamplerState linear_sampler, float2 uv, float4 mask, float4 fill)
{
   return saturate(SampleBloomBSpline(bloom, linear_sampler, uv, mask, fill)) * LumaSettings.GameSettings.BloomIntensity;
}

#endif // KFP_BLOOM_HLSL
