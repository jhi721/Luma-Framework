// Yakuza Kiwami ps_focus_blur_pass1 (0x3659FB11, DXIL SM 6.0): one direction of an 11 tap gaussian, c_ps_user[0..1] = the weights from the
// center out. The DoF and the focus blur (the blur over the edges of the view) draw it twice each.
// main.cpp upgrades the focus blur's targets to fp16, so highlights don't clip at 1 where it covers the scene. The vanilla 8-bit ones also
// dropped NaN, which would fill the whole kernel here.

#include "Includes/Common.hlsl"

Texture2D<float4> source : register(t0);

SamplerState source_sampler : register(s0);

cbuffer cb_user : register(b9)
{
   float4 c_ps_user[16] : packoffset(c000.x);
};

float4 Tap(float2 uv)
{
   return YKR_FiniteScene(source.Sample(source_sampler, uv));
}

float4 main(
    linear float4 TEXCOORD : TEXCOORD,
    linear float4 TEXCOORD_1 : TEXCOORD1,
    linear float4 TEXCOORD_2 : TEXCOORD2,
    linear float4 TEXCOORD_3 : TEXCOORD3,
    linear float4 TEXCOORD_4 : TEXCOORD4,
    linear float2 TEXCOORD_5 : TEXCOORD5) : SV_Target
{
   float4 color = Tap(TEXCOORD_2.zw) * c_ps_user[0].x;
   color += (Tap(TEXCOORD_3.xy) + Tap(TEXCOORD_2.xy)) * c_ps_user[0].y;
   color += (Tap(TEXCOORD_3.zw) + Tap(TEXCOORD_1.zw)) * c_ps_user[0].z;
   color += (Tap(TEXCOORD_4.xy) + Tap(TEXCOORD_1.xy)) * c_ps_user[0].w;
   color += (Tap(TEXCOORD_4.zw) + Tap(TEXCOORD.zw)) * c_ps_user[1].x;
   color += (Tap(TEXCOORD_5.xy) + Tap(TEXCOORD.xy)) * c_ps_user[1].y;
   return color;
}
