// Chrome Engine (Dead Island DE, Riptide DE, Dying Light): sun_flares.mat (render_loop.ppfx, game option "Sun Flare"), the sun's
// ghost sprites drawn into the glow (4_RG11B10F_C) after the star rays. Stock shader, but for Sun Flare Intensity on its output (rgb
// and alpha, so 0 draws nothing whatever the blend).
#include "Includes/Common.hlsl"

Texture2D<float4> t2 : register(t2);
Texture2D<float4> t1 : register(t1);
Texture2D<float4> t0 : register(t0);
SamplerState s2_s : register(s2);
SamplerState s1_s : register(s1);
SamplerState s0_s : register(s0);

cbuffer cb0 : register(b0)
{
   float4 cb0[1];
}

void main(float4 v0 : SV_POSITION0, float4 v1 : TEXCOORD0, float4 v2 : TEXCOORD1, out float4 o0 : SV_TARGET0)
{
   float4 r0, r1;
   r0.xyz = t0.Sample(s0_s, v2.zw).xyz;
   r0.xyz = v1.xyz * r0.xyz;
   r0.w = t1.SampleLevel(s1_s, v2.xy, 0).x;
   r0.xyz = r0.xyz * r0.www;
   r1.xy = t2.SampleLevel(s2_s, v2.xy, 0).zw;
   r1.x = saturate(cb0[0].y * r1.x + r1.y);
   r0.w = v1.w;
   o0.xyzw = -r0.xyzw * r1.xxxx + r0.xyzw;
   o0 *= LumaSettings.GameSettings.SunFlareIntensity;
}
