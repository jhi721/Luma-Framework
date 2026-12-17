#include "Includes/Common.hlsl"

// Dark Souls Remastered - depth of field composite (linear scene, R11G11B10, before motion blur, bloom and the tonemap). It blends the
// sharp scene and three increasingly blurred copies by the circle of confusion. Luma scales the latter by "DoFStrength" (1 = vanilla).

cbuffer _Globals : register(b0)
{
   float4 DL_FREG_007 : packoffset(c7);  // Radial blur: x start radius, y falloff, z strength
   float4 DL_FREG_008 : packoffset(c8);  // Depth linearization (x, y)
   float4 DL_FREG_009 : packoffset(c9);  // Far blur: x start, y end, z strength
   float4 DL_FREG_012 : packoffset(c12); // Screen size (xy)
   float4 DL_FREG_066 : packoffset(c66); // Layer weights: scale
   float4 DL_FREG_067 : packoffset(c67); // Layer weights: bias
}

SamplerState gSMP_0Sampler_s : register(s0);
SamplerState gSMP_1Sampler_s : register(s1);
SamplerState gSMP_2Sampler_s : register(s2);
SamplerState gSMP_3Sampler_s : register(s3);
SamplerState gSMP_4Sampler_s : register(s4);
SamplerState gSMP_5Sampler_s : register(s5);
Texture2D<float4> gSMP_0 : register(t0); // The sharp scene
Texture2D<float4> gSMP_1 : register(t1); // The blurred copies, from the sharpest
Texture2D<float4> gSMP_2 : register(t2);
Texture2D<float4> gSMP_3 : register(t3);
Texture2D<float4> gSMP_4 : register(t4); // a: a circle of confusion computed by an earlier pass
Texture2D<float4> gSMP_5 : register(t5); // Device depth

void main(float4 v0 : SV_Position0, float4 v1 : TEXCOORD0, float4 v2 : TEXCOORD1, out float4 o0 : SV_Target0)
{
   const float device_depth = gSMP_5.Sample(gSMP_5Sampler_s, v1.xy).x;
   const float depth = DL_FREG_008.x / (device_depth * (DL_FREG_008.x - DL_FREG_008.y) + DL_FREG_008.y);
   const float2 far_range = DL_FREG_009.xy / DL_FREG_008.yy;
   const float far_coc = saturate(saturate((depth - far_range.x) / (far_range.y - far_range.x)) * DL_FREG_009.z);

   const float2 centered = (v1.xy - 0.5) * DL_FREG_012.xy;
   const float radial_coc = saturate((sqrt(dot(centered, centered)) - DL_FREG_007.x) * DL_FREG_007.y) * DL_FREG_007.z;

   float coc = max(gSMP_4.Sample(gSMP_4Sampler_s, v1.xy).w, radial_coc + far_coc);
   // Luma: after every term, so 0 leaves only the sharp scene. The weights below saturate, so above 1 it can't pass the widest blur.
   coc *= LumaSettings.GameSettings.DoFStrength;

   float4 weights = saturate(coc * DL_FREG_066 + DL_FREG_067);
   weights.yzw -= weights.xyz;
   o0 = gSMP_0.Sample(gSMP_0Sampler_s, v1.xy) * weights.x;
   o0 += gSMP_1.Sample(gSMP_1Sampler_s, v1.xy) * weights.y;
   o0 += gSMP_2.Sample(gSMP_2Sampler_s, v1.xy) * weights.z;
   o0 += gSMP_3.Sample(gSMP_3Sampler_s, v1.xy) * weights.w;
}
