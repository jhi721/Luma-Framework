// Chrome Engine: glow_extract.mat (render_loop.ppfx), the first pass of the glow: 4_RG11B10F_A (the scene, quarter size) * exposure
// -> 4_RG11B10F_C, then blurred by glow_star_ray_h and three glow_star_ray_v passes (linear), and read by the tonemap as its glow.
// 0x852EAC13 Dead Island DE and Riptide DE: (c * exposure)^1.4 where the RGB mean is above 1, else 0. 0x9648C271 Dying Light:
// (c * exposure)^2 / 16. Bloom Intensity scales the result, which the blurs carry through linearly (RenoDX's DL mod scales each star
// ray pass instead, the cube of its slider). The sun rays, sun star, sun and lens flares join the glow later and are not scaled.
// HDR lets the scene's specular reach "SCENE_SPECULAR_MAX" (10, vanilla 1), which the power would turn into a glow up to 100 times
// vanilla's: the exposed color is rolled off towards 4 by luminance first (as RenoDX's DL mod): within 3% of it up to 1.
#include "Includes/Common.hlsl"

Texture2D<float4> s_clr : register(t0);      // 4_RG11B10F_A
Texture2D<float4> s_exposure : register(t1); // LUM_16x16_A texel (0, 0): exposure multiplier from avg.mat
SamplerState s_clr_sampler : register(s0);
SamplerState s_exposure_sampler : register(s1);

void main(float4 v0 : SV_POSITION0, float2 uv : TEXCOORD0, out float4 o0 : SV_TARGET0)
{
   const float exposure = s_exposure.SampleLevel(s_exposure_sampler, float2(0, 0), 0).x;
   const float4 scene = s_clr.Sample(s_clr_sampler, uv);
   const float3 color = scene.rgb * exposure;
#if TONEMAP_TYPE >= 1
   const float3 glow_color = NeutwoBT709(color, 4.0);
#else
   const float3 glow_color = color;
#endif
   o0.a = scene.a;
#if _852EAC13
   // The threshold stays on the exposed color, so the same pixels glow as in vanilla
   o0.rgb = dot(color, 1.0 / 3.0) > 1.0 ? exp2(1.4 * log2(glow_color)) : 0.0;
#else // _9648C271
   o0.rgb = glow_color * glow_color * 0.0625;
#endif
   o0.rgb *= LumaSettings.GameSettings.BloomIntensity;
}
