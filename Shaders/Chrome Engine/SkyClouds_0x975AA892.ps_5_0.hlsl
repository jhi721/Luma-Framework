// Chrome Engine, Dying Light only: sky_clouds.mat, the sky (scattering + clouds + sun disc) into the R11G11B10_FLOAT scene (o0) and
// the clouds' transmittance (o1). 3Dmigoto decompile and both options from RenoDX's Dying Light mod (MIT, Musa Haji, Carlos Lopez):
// - Improved Sun: the vanilla sun is a hard edged disc (a cosine threshold) off its star and flares; it moves onto them (a fixed
//   offset of the sun direction, the scattering's too), grows a soft edge and is 4x brighter, unless Boost Sky brightens it.
// - Boost Sky: RenoDX's "UserColorGrading(sky, 1, 1.075, 1, 1, 1.6, 0.25)" (highlights 1.075, OKLab chroma x1.6, chroma fading out
//   toward 100 relative luminance), blended in by the per channel sky value (full from 1 up).
// Both off: the stock shader.
#include "../Includes/Oklab.hlsl"
#include "Includes/Common.hlsl"

Texture2D<float4> t0 : register(t0);
SamplerState s0_s : register(s0);

cbuffer cb0 : register(b0)
{
   float4 cb0[7];
}

static const float SUN_THRESHOLD = 0.999985337; // Vanilla: cosine of the disc radius
static const float SUN_SOFTNESS = 0.00025;
static const float3 SUN_DIRECTION_OFFSET = float3(0.0, -0.0125, 0.0185);
static const float MID_GRAY = 0.18;

float3 BoostSky(float3 color)
{
   // RenoDX's highlights curve (colorgrade.hlsl version 4, highlights > 1) on BT.709 relative luminance, around mid gray
   const float highlights = 1.075;
   const float luminance = GetLuminance(color, CS_BT709);
   float t = luminance > MID_GRAY ? saturate(log2(luminance / MID_GRAY) / log2(1.0 / MID_GRAY)) : 0.0;
   t = t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
   const float highlighted_luminance = lerp(luminance, MID_GRAY * pow(luminance / MID_GRAY, highlights), t);
   color *= luminance != 0.0 ? (highlighted_luminance / luminance) : 1.0;

   float3 oklab = Oklab::linear_srgb_to_oklab(color);
   oklab.yz *= 1.0 - saturate(pow(luminance / 100.0, 1.0 - 0.25)); // Dechroma 0.25
   oklab.yz *= 1.6;                                                // OKLab chroma (RenoDX's "saturation")
   color = Oklab::oklab_to_linear_srgb(oklab);
   return AP1_To_BT709(max(0.0, BT709_To_AP1(color)));
}

void main(float4 v0 : SV_POSITION0, float4 v1 : TEXCOORD0, float2 v2 : TEXCOORD1, out float4 o0 : SV_TARGET0, out float4 o1 : SV_TARGET1)
{
   float4 r0, r1, r2, r3;
   r0.x = dot(v1.xyz, v1.xyz);
   r0.x = rsqrt(r0.x);
   r0.xyz = v1.xyz * r0.xxx;

   const bool improved_sun = LumaSettings.GameSettings.ImprovedSun != 0.0;
   const bool boost_sky = LumaSettings.GameSettings.BoostSky != 0.0;
   const float3 sun_direction = improved_sun ? normalize(cb0[0].xyz + SUN_DIRECTION_OFFSET) : cb0[0].xyz;
   r0.x = dot(r0.xyz, sun_direction);
   r0.z = saturate(r0.x);
   if (improved_sun)
   {
      r0.x = smoothstep(SUN_THRESHOLD - SUN_SOFTNESS, SUN_THRESHOLD, r0.x) * cb0[0].w * (boost_sky ? 1.0 : 4.0);
   }
   else
   {
      r0.x = SUN_THRESHOLD < r0.x ? cb0[0].w : 0;
   }

   r0.w = cb0[5].w * r0.z + cb0[6].x;
   r0.z = r0.z * r0.z;
   r0.z = r0.z * 0.238732412 + 0.238732412;
   r0.w = sqrt(r0.w);
   r1.x = r0.w * r0.w;
   r0.w = r1.x * r0.w;
   r1.xyz = cb0[5].xyz / r0.www;
   r1.xyz = cb0[4].xyz * r0.zzz + r1.xyz;
   r0.z = 12742000 * r0.y;
   r0.zw = r0.zz * r0.zz + float2(2.34537435e+11, 1.17247558e+11);
   r0.zw = sqrt(r0.zw);
   r0.yz = -r0.yy * float2(12742000, 12742000) + r0.zw;
   r0.y = 0.5 * r0.y;
   r0.z = r0.z * 0.5 + -r0.y;
   r2.xyzw = t0.Sample(s0_s, v2.xy).xyzw; // Clouds
   r3.xyzw = cb0[1].xyzw * r2.xyzw;
   r2.xyzw = -r2.wwww * cb0[1].wwww + float4(1, 1, 1, 1);
   r0.y = r3.w * r0.z + r0.y;
   r3.xyz = r3.xyz * r3.www;
   r0.yzw = cb0[3].xyz * r0.yyy;
   r0.yzw = exp2(r0.yzw);
   r1.xyz = -r1.xyz * r0.yzw + r1.xyz;
   r0.yzw = saturate(r3.xyz * cb0[2].xyz + r0.yzw);
   r0.yzw = r3.xyz * r0.yzw + r1.xyz;
   r1.x = r2.w * r2.w;
   o1.xyzw = r2.xyzw;
   r0.x = r1.x * r0.x;
   r0.xyz = r0.yzw * r0.xxx + r0.yzw;
   o0.xyz = cb0[2].www * r0.xyz;
   o0.w = 0;

   if (boost_sky)
   {
      o0.rgb = max(0.0, lerp(o0.rgb, BoostSky(o0.rgb), saturate(o0.rgb)));
   }
}
