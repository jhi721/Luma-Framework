// Chrome Engine (Dead Island DE, Riptide DE, Dying Light): glow_lens_flares_0..7.mat (one PS), the 8 lens flare ghosts drawn from the
// blurred bright source (16_RG11B10F_A) into 4_RG11B10F_B. With Luma's HDR lighting (see SCENE_SPECULAR_MAX) that source holds far
// brighter highlights than vanilla: it rolls off to 8 like RenoDX's Dying Light mod (its "Clamp Lens Flare"). Otherwise stock.
#include "Includes/Common.hlsl"

Texture2D<float4> t0 : register(t0);
SamplerState s0_s : register(s0);

cbuffer cb0 : register(b0)
{
   float4 cb0[1];
}

void main(float4 v0 : SV_POSITION0, float4 v1 : TEXCOORD0, out float4 o0 : SV_TARGET0)
{
   float4 r0, r1;
   r0.xy = v1.zw * v1.zw;
   r0.xy = -r0.xy * r0.xy + float2(1, 1);
   r0.x = r0.x * r0.y;
   if (r0.x < 0)
      discard;
   r1.xyzw = t0.Sample(s0_s, v1.xy).xyzw;
#if TONEMAP_TYPE >= 1
   r1.xyz = NeutwoBT709(r1.xyz, 8.0);
#endif
   r0.xyz = r1.xyz * r0.xxx;
   o0.w = r1.w;
   o0.xyz = cb0[0].xyz * r0.xyz;
}
