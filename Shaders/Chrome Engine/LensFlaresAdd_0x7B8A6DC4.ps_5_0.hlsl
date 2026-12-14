// Chrome Engine (Dead Island DE, Riptide DE, Dying Light): glow_lens_flares_add.mat (render_loop.ppfx, the last glow pass), the lens
// flares (4_RG11B10F_B, from glow_lens_flares_0..7) into the glow (4_RG11B10F_C), weighted in alpha by the lens dirt and the radial
// mask. Lens Flare Intensity scales that weight. With Luma's HDR lighting (see SCENE_SPECULAR_MAX) the flares' source holds far
// brighter highlights than vanilla: their color rolls off to 8 like RenoDX's Dying Light mod (its "Clamp Lens Flare").
#include "Includes/Common.hlsl"

Texture2D<float4> t2 : register(t2);
Texture2D<float4> t1 : register(t1);
Texture2D<float4> t0 : register(t0);
SamplerState s2_s : register(s2);
SamplerState s1_s : register(s1);
SamplerState s0_s : register(s0);

void main(float4 v0 : SV_POSITION0, float4 v1 : TEXCOORD0, float2 v2 : TEXCOORD1, out float4 o0 : SV_TARGET0)
{
   const float lens_dirt = t0.Sample(s0_s, v1.xy).y;
   const float radial_mask = t1.Sample(s1_s, v1.zw).y;
   o0.w = saturate(radial_mask + lens_dirt) * LumaSettings.GameSettings.LensFlareIntensity;
   o0.xyz = t2.Sample(s2_s, v2.xy).xyz;
#if TONEMAP_TYPE >= 1
   o0.xyz = NeutwoBT709(o0.xyz, 8.0);
#endif
}
