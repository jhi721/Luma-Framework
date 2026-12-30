// Yakuza: Like a Dragon - fx_ldr_effect: the vignette (_vg) and the chromatic aberration (_ca1/_ca2/_ca3: 3, 5 or 7 taps), after the
// tonemap, on the canvas (gamma encoded, 1 = UI paper white, its fp16 companion, see "RedirectCanvas"). The 7 hashes are listed in main.cpp
// ("redirected_shader_hashes"); Core defines _<HASH> 1. The base permutation (0x90FA725A) is a plain copy and isn't replaced.
// - Vignette: (1 - r^2)^cb9[0].y, r from the UV distance to the center (cb9[0].x scale, cb9[0].z the aspect's share), lerped toward 1 by
//   "VignetteIntensity".
// - Chromatic aberration: the VS makes one UV per tap (NDC scaled and offset per tap: a radial zoom), the PS sums the taps with per channel
//   weights (cb9[1..7].rgb). "ChromaticAberrationIntensity" pulls each tap's UV toward the pixel's (0 = every tap at the pixel).
// Decompiled from the game's shaders (_tools/ylad/hlsl), same slots, samplers and output.
#include "Includes/Common.hlsl"

// clang-format off
#if _F523AAFC || _E77244FA || _201C4509 || _9BC6625B
#define VIGNETTE 1
#else
#define VIGNETTE 0
#endif
#if _A8768A02 || _E77244FA
#define CA_TAPS 3
#elif _44915BAD || _201C4509
#define CA_TAPS 5
#elif _DA565AAF || _9BC6625B
#define CA_TAPS 7
#else
#define CA_TAPS 0
#endif
// clang-format on

Texture2D<float4> t0 : register(t0);
SamplerState s0_s : register(s0);

cbuffer cb9 : register(b9)
{
   float4 cb9[8];
}

cbuffer cb12 : register(b12)
{
   float4 cb12[30];
}

void main(float4 v0 : TEXCOORD0,
#if CA_TAPS >= 3
          float4 v1 : TEXCOORD5,
#endif
#if CA_TAPS >= 5
          float4 v2 : TEXCOORD6,
#endif
#if CA_TAPS >= 7
          float4 v3 : TEXCOORD7,
#endif
          out float4 o0 : SV_Target0)
{
   const float2 uv = v0.xy;
#if CA_TAPS
   const float ca_intensity = LumaSettings.GameSettings.ChromaticAberrationIntensity;
   // Tap order and weights as the game's: v0.zw -> cb9[1], v1.xy -> cb9[2], v1.zw -> cb9[3], v2.xy -> cb9[4] ...
   float3 color = t0.Sample(s0_s, lerp(uv, v0.zw, ca_intensity)).rgb * cb9[1].rgb;
   color += t0.Sample(s0_s, lerp(uv, v1.xy, ca_intensity)).rgb * cb9[2].rgb;
   color += t0.Sample(s0_s, lerp(uv, v1.zw, ca_intensity)).rgb * cb9[3].rgb;
#if CA_TAPS >= 5
   color += t0.Sample(s0_s, lerp(uv, v2.xy, ca_intensity)).rgb * cb9[4].rgb;
   color += t0.Sample(s0_s, lerp(uv, v2.zw, ca_intensity)).rgb * cb9[5].rgb;
#endif
#if CA_TAPS >= 7
   color += t0.Sample(s0_s, lerp(uv, v3.xy, ca_intensity)).rgb * cb9[6].rgb;
   color += t0.Sample(s0_s, lerp(uv, v3.zw, ca_intensity)).rgb * cb9[7].rgb;
#endif
   const float alpha = t0.Sample(s0_s, uv).a;
#else
   const float4 center = t0.Sample(s0_s, uv);
   float3 color = center.rgb;
   const float alpha = center.a;
#endif

#if VIGNETTE
   const float aspect = cb9[0].z * (cb12[29].x * cb12[29].w - 1.0) + 1.0;
   float2 r = 2.0 * cb9[0].x * abs(uv - 0.5);
   r.x *= aspect;
   const float vignette = exp2(max(cb9[0].y, 1e-6) * log2(max(0.0, 1.0 - dot(r, r))));
   color *= lerp(1.0, vignette, LumaSettings.GameSettings.VignetteIntensity);
#endif

   o0 = float4(color, alpha);
}
