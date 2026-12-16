// Yakuza Kiwami ps_down_sample_4x4_with_glare (0x68A0C136, DXIL SM 6.0): the auto exposure meter's first level (960x540 R32), the luma of the
// 4K scene (t0) plus the glow target (t1) x c_ps_user[0].x. The CPU reads its average back, so on the draws main.cpp flags the scene is read as
// the vanilla 8-bit one: the fp16 scene's highlights raised the average, which darkened the exposure.

#include "Includes/Common.hlsl"

Texture2D<float4> scene : register(t0);
Texture2D<float4> glow : register(t1);

SamplerState scene_sampler : register(s0);
SamplerState glow_sampler : register(s1);

cbuffer cb_user : register(b9)
{
   float4 c_ps_user[16] : packoffset(c000.x);
};

float3 SampleLitScene(float2 uv)
{
   return YKR_SampleVanillaScene(scene, scene_sampler, uv).rgb + glow.Sample(glow_sampler, uv).rgb * c_ps_user[0].x;
}

float4 main(
    linear float4 TEXCOORD : TEXCOORD,
    linear float4 TEXCOORD_1 : TEXCOORD1) : SV_Target
{
   const float3 average = (SampleLitScene(TEXCOORD.xy) + SampleLitScene(TEXCOORD.zw) + SampleLitScene(TEXCOORD_1.xy) + SampleLitScene(TEXCOORD_1.zw)) * 0.25;
   return dot(average, float3(0.299, 0.587, 0.114));
}
