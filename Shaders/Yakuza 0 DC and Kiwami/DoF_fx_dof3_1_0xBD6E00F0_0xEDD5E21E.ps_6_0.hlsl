// Yakuza Kiwami fx_dof3_1 (0xBD6E00F0, DXIL SM 6.0): the DoF's light blur layer (1024x768), 5 taps of the downsampled scene (t0), each plus its
// excess above the threshold c_ps_user[0].z x the gain c_ps_user[0].w.
// main.cpp upgrades both 1024x768 targets to fp16, so highlights don't clip at 1 in this layer. As in fx_dof0 (0x585BA5D7), only the excess
// reads the scene as vanilla stored it.

#include "Includes/Common.hlsl"

Texture2D<float4> scene : register(t0);

SamplerState scene_sampler : register(s0);

cbuffer cb_user : register(b9)
{
   float4 c_ps_user[16] : packoffset(c000.x);
};

float3 SampleWithExcess(float2 uv)
{
   const float4 color = YKR_FiniteScene(scene.Sample(scene_sampler, uv));
   return color.rgb + saturate(YKR_VanillaScene(color).rgb - c_ps_user[0].z) * c_ps_user[0].w;
}

float4 main(
    linear float2 TEXCOORD : TEXCOORD,
    linear float4 TEXCOORD_1 : TEXCOORD1,
    linear float4 TEXCOORD_2 : TEXCOORD2,
    noperspective float4 SV_Position : SV_Position) : SV_Target
{
   const float3 corners = SampleWithExcess(TEXCOORD_1.xy) + SampleWithExcess(TEXCOORD_1.zw) + SampleWithExcess(TEXCOORD_2.xy) + SampleWithExcess(TEXCOORD_2.zw);
   return float4((corners * 4.0 + SampleWithExcess(TEXCOORD)) / 17.0, 1.0);
}
