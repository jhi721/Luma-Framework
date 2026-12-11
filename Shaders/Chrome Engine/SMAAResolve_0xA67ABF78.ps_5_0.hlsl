// Chrome Engine (Dead Island DE, Riptide DE, Dying Light): smaa_resolve.mat, SMAA T2x temporal resolve, on the post-tonemap frame
// (1_RGBA8_SRGB_A current, 1_RGBA8_SRGB_PRV_A history). Blends 50% history unless rejected. Alpha = sqrt(5 |mv|) from smaa_blend
// 0xD88184B1 (velocity weight).
// Luma mirrors both targets as R16G16B16A16_FLOAT: the color blend works on the HDR values as is, but the velocity alpha no longer
// clips at 1 as on RGBA8, which would change the rejection weights. Both alpha reads clamp to emulate the 8 bit targets.
#include "Includes/Common.hlsl"

Texture2D<float4> s_mb : register(t0);       // 1_RG16F_MV
Texture2D<float4> s_current : register(t1);  // neighborhood-blended frame
Texture2D<float4> s_previous : register(t2); // history
SamplerState s_mb_sampler : register(s0);
SamplerState s_current_sampler : register(s1);
SamplerState s_previous_sampler : register(s2);

void main(float4 v0 : SV_POSITION0, float2 uv : TEXCOORD0, out float4 o0 : SV_TARGET0)
{
   float2 prev_uv = uv - s_mb.SampleLevel(s_mb_sampler, uv, 0).xy;
   float2 prev_ndc = prev_uv * 2 - 1;
   float4 previous = s_previous.SampleLevel(s_previous_sampler, prev_uv, 0);
   bool off_screen = max(abs(prev_ndc.x), abs(prev_ndc.y)) >= 1;
   float4 current = s_current.SampleLevel(s_current_sampler, uv, 0);
   current.a = saturate(current.a);
   previous.a = saturate(previous.a);
   float velocity_delta = sqrt(0.2 * abs(current.a * current.a - previous.a * previous.a));
   float weight = 0.5 * max(0, 1 - velocity_delta * 30);
   weight = off_screen ? 0 : weight;
   o0.rgb = lerp(current.rgb, previous.rgb, weight);
   o0.a = current.a;
}
