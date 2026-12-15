// Chrome Engine: light_spot_shadow_stencil.mat and sun_light_spot_shadow_stencil.mat, a deferred light accumulated into the
// R11G11B10_FLOAT light buffers (o0 specular, o1 diffuse). 0x25517137 Dead Island DE and Riptide DE (3Dmigoto decompile of the
// stock shader), 0x6ECA8248 Dying Light (3Dmigoto decompile from RenoDX's Dying Light mod, MIT, Musa Haji, Carlos Lopez). Vanilla
// saturated the specular term ("mul_sat" on BRDF * N.L, before the light color), clipping highlights at 1: as RenoDX's mod, we
// keep its lower clip and move the upper one to "SCENE_SPECULAR_MAX" (1 in vanilla SDR mode). Everything else is the stock
// shader.
// Kept apart from LightSpotShadow_0x41AB0F2F_0x5B869E40: merged, most of the body would sit in per-variant #if blocks
// (the register allocation differs).
#include "Includes/Common.hlsl"
Texture2D<float4> t4 : register(t4);

Texture2D<float4> t3 : register(t3);

Texture2D<float4> t2 : register(t2);

Texture2D<float4> t1 : register(t1);

Texture2D<float4> t0 : register(t0);

SamplerComparisonState s4_s : register(s4);

SamplerState s3_s : register(s3);

SamplerState s2_s : register(s2);

SamplerState s1_s : register(s1);

SamplerState s0_s : register(s0);

cbuffer cb2 : register(b2)
{
   float4 cb2[10];
}

cbuffer cb0 : register(b0)
{
   float4 cb0[2];
}

// 3Dmigoto declarations
#define cmp -

void main(
    float4 v0 : SV_POSITION0,
    float4 v1 : TEXCOORD0,
#if _25517137
    float3 v2 : TEXCOORD1,
    float3 v3 : TEXCOORD2,
#else // _6ECA8248
    float4 v2 : TEXCOORD1,
    float4 v3 : TEXCOORD2,
#endif
    float4 v4 : TEXCOORD3,
    float4 v5 : TEXCOORD4,
    float4 v6 : TEXCOORD5,
    float4 v7 : TEXCOORD6,
    out float3 o0 : SV_TARGET0,
    out float3 o1 : SV_TARGET1)
{
   float4 r0, r1, r2, r3, r4, r5, r6, r7, r8, r9;
   uint4 bitmask, uiDest;
   float4 fDest;

   r0.xy = v0.xy * cb2[7].xy + cb2[7].zw;
   r0.z = t2.SampleLevel(s3_s, r0.xy, 0).x;
   r0.zw = r0.zz * cb2[8].xy + cb2[8].zw;
   r0.z = r0.z / -r0.w;
   r1.xy = v0.xy * cb2[9].xy + cb2[9].zw;
   r1.xy = r1.xy * abs(r0.zz);
   r1.z = -abs(r0.z);
   r1.w = 1;
   r2.x = dot(r1.xyzw, v4.xyzw);
   r2.y = dot(r1.xyzw, v5.xyzw);
#if _25517137
   r0.z = dot(r1.xyzw, v7.xyzw);
   r3.xy = saturate(r0.zz * float2(1, 0) + float2(0, 0.5));
   r0.w = t3.SampleLevel(s0_s, r3.xy, 0).w;
   r0.w = r0.w * r0.w;
   r0.w = r0.w * r0.w;
   r3.xy = r2.xy / r0.zz;
   r3.xy = r3.xy * float2(0.5, 0.5) + float2(0.5, 0.5);
   r3.xyz = t3.SampleLevel(s0_s, r3.xy, 0).xyz;
#else // _6ECA8248
   r3.x = dot(r1.xyzw, v7.xyzw);
   r3.y = 0.5;
   r0.z = t3.SampleLevel(s0_s, r3.xy, 0).w;
   r0.z = r0.z * r0.z;
   r0.z = r0.z * r0.z;
   r3.yz = r2.xy / r3.xx;
   r3.yz = r3.yz * float2(0.5, 0.5) + float2(0.5, 0.5);
   r3.yzw = t3.SampleLevel(s0_s, r3.yz, 0).xyz;
#endif
   r4.xyzw = t0.SampleLevel(s1_s, r0.xy, 0).xyzw;
   r4.xyzw = r4.xyzw * float4(2, 2, 2, 2) + float4(-1, -1, -1, -1);
#if _25517137
   r2.w = dot(r4.xyz, r4.xyz);
   r2.w = rsqrt(r2.w);
   r4.xyz = r4.xyz * r2.www;
#else // _6ECA8248
   r0.w = dot(r4.xyz, r4.xyz);
   r0.w = rsqrt(r0.w);
   r4.xyz = r4.xyz * r0.www;
#endif
   r5.xyz = v2.xyz + -r1.xyz;
#if _25517137
   r2.w = dot(r5.xyz, r5.xyz);
   r2.w = rsqrt(r2.w);
   r6.xyz = r5.xyz * r2.www;
#else // _6ECA8248
   r0.w = dot(r5.xyz, r5.xyz);
   r0.w = rsqrt(r0.w);
   r6.xyz = r5.xyz * r0.www;
#endif
   r7.w = dot(r6.xyz, r4.xyz);
#if _25517137
   r3.w = saturate(r7.w);
#else // _6ECA8248
   r2.w = saturate(r7.w);
#endif
   r5.w = cmp(r4.w < 0);
#if _25517137
   r3.w = r5.w ? r7.w : r3.w;
   r5.w = abs(r3.w) * r0.w;
#else // _6ECA8248
   r2.w = r5.w ? r7.w : r2.w;
   r5.w = abs(r2.w) * r0.z;
#endif
   r5.w = min(1, r5.w);
#if _25517137
   r5.w = saturate(dot(r3.xyz, r5.www));
#else // _6ECA8248
   r5.w = saturate(dot(r3.yzw, r5.www));
#endif
   r5.w = cmp(0 < r5.w);
   if (r5.w != 0)
   {
      r2.z = dot(r1.xyzw, v6.xyzw);
#if _25517137
      r3.xyz = v3.xyz * r3.xyz;
      r3.xyz = r3.xyz * r0.www;
      r2.xyz = r2.xyz / r0.zzz;
#else // _6ECA8248
      r3.yzw = v3.xyz * r3.yzw;
      r3.yzw = r3.yzw * r0.zzz;
      r2.xyz = r2.xyz / r3.xxx;
#endif
      r2.xy = r2.xy * v1.xy + v1.zw;
#if _25517137
      r0.w = cmp(r3.w < 0);
      r8.xyz = r0.www ? -r4.xyz : r4.xyz;
#else // _6ECA8248
      r0.z = cmp(r2.w < 0);
      r8.xyz = r0.zzz ? -r4.xyz : r4.xyz;
#endif
      r9.x = dot(r8.xyz, v4.xyz);
      r9.y = dot(r8.xyz, v5.xyz);
      r9.z = dot(r8.xyz, v6.xyz);
#if _25517137
      r0.w = dot(r9.xyz, r9.xyz);
      r0.w = rsqrt(r0.w);
      r8.xyz = r9.xyz * r0.www;
      r0.w = dot(cb0[0].xy, cb0[0].xy);
      r9.x = sqrt(r0.w);
      r0.z = 262140 * abs(r0.z);
#else // _6ECA8248
      r0.z = dot(r9.xyz, r9.xyz);
      r0.z = rsqrt(r0.z);
      r8.xyz = r9.xyz * r0.zzz;
      r0.z = dot(cb0[0].xy, cb0[0].xy);
      r9.x = sqrt(r0.z);
      r0.z = 262140 * abs(r3.x);
#endif
      r9.z = 2.82842708 / r0.z;
      r9.y = -r9.x;
      r2.xyz = r8.xyz * r9.xyz + r2.xyz;
      r8.xyzw = cb0[0].xyxy * float4(-0.5, -0.5, 0.5, -0.5) + r2.xyxy;
      r0.z = cb0[1].x * r2.z + cb0[1].y;
#if _25517137
      r0.w = t4.SampleCmpLevelZero(s4_s, r8.xy, r0.z).x;
      r0.w = cb0[1].x * r0.w + cb0[1].y;
      r1.w = t4.SampleCmpLevelZero(s4_s, r8.zw, r0.z).x;
      r1.w = cb0[1].x * r1.w + cb0[1].y;
      r1.w = 0.25 * r1.w;
      r0.w = r0.w * 0.25 + r1.w;
      r8.xyzw = cb0[0].xyxy * float4(0.5, 0.5, -0.5, 0.5) + r2.xyxy;
#endif
      r1.w = t4.SampleCmpLevelZero(s4_s, r8.xy, r0.z).x;
      r1.w = cb0[1].x * r1.w + cb0[1].y;
#if _25517137
      r0.w = r1.w * 0.25 + r0.w;
#else // _6ECA8248
      r2.z = t4.SampleCmpLevelZero(s4_s, r8.zw, r0.z).x;
      r2.z = cb0[1].x * r2.z + cb0[1].y;
      r2.z = 0.25 * r2.z;
      r1.w = r1.w * 0.25 + r2.z;
      r8.xyzw = cb0[0].xyxy * float4(0.5, 0.5, -0.5, 0.5) + r2.xyxy;
      r2.x = t4.SampleCmpLevelZero(s4_s, r8.xy, r0.z).x;
      r2.x = cb0[1].x * r2.x + cb0[1].y;
      r1.w = r2.x * 0.25 + r1.w;
#endif
      r0.z = t4.SampleCmpLevelZero(s4_s, r8.zw, r0.z).x;
      r0.z = cb0[1].x * r0.z + cb0[1].y;
#if _25517137
      r0.z = saturate(r0.z * 0.25 + r0.w);
      r0.w = r0.z * -2 + 3;
#else // _6ECA8248
      r0.z = saturate(r0.z * 0.25 + r1.w);
      r1.w = r0.z * -2 + 3;
#endif
      r0.z = r0.z * r0.z;
#if _25517137
      r0.z = r0.w * r0.z;
      r2.xyz = r3.xyz * r0.zzz;
      r0.xyzw = t1.SampleLevel(s2_s, r0.xy, 0).xyzw;
      r0.w = r0.w * r0.w;
      r1.w = dot(-r1.xyz, -r1.xyz);
      r1.w = rsqrt(r1.w);
      r1.xyz = -r1.xyz * r1.www;
#else // _6ECA8248
      r0.z = r1.w * r0.z;
      r2.xyz = r3.yzw * r0.zzz;
      r3.xyzw = t1.SampleLevel(s2_s, r0.xy, 0).xyzw;
      r0.x = r3.w * r3.w;
      r0.y = dot(-r1.xyz, -r1.xyz);
      r0.y = rsqrt(r0.y);
      r1.xyz = -r1.xyz * r0.yyy;
#endif
      r7.z = saturate(dot(r4.xyz, r1.xyz));
#if _25517137
      r1.xyz = r5.xyz * r2.www + r1.xyz;
      r1.w = dot(r1.xyz, r1.xyz);
      r1.w = rsqrt(r1.w);
      r1.xyz = r1.xyz * r1.www;
      r7.x = dot(r4.xyz, r1.xyz);
      r7.y = dot(r6.xyz, r1.xyz);
#else // _6ECA8248
      r0.yzw = r5.xyz * r0.www + r1.xyz;
      r1.x = dot(r0.yzw, r0.yzw);
      r1.x = rsqrt(r1.x);
      r0.yzw = r1.xxx * r0.yzw;
      r7.x = dot(r4.xyz, r0.yzw);
      r7.y = dot(r6.xyz, r0.yzw);
#endif
      r1.xyzw = max(float4(0.00999999978, 0.00999999978, 0.00999999978, 0.00999999978), r7.xyzw);
#if _25517137
      r1.y = -8.65616989 * r1.y;
      r1.y = exp2(r1.y);
      r3.xyz = float3(1, 1, 1) + -r0.xyz;
      r0.xyz = saturate(r3.xyz * r1.yyy + r0.xyz);
#else // _6ECA8248
      r0.y = -8.65616989 * r1.y;
      r0.y = exp2(r0.y);
      r4.xyz = float3(1, 1, 1) + -r3.xyz;
      r0.yzw = saturate(r4.xyz * r0.yyy + r3.xyz);
#endif
      r1.y = cmp(-1 >= r4.w);
#if _25517137
      r0.xyz = r1.yyy ? float3(0, 0, 0) : r0.xyz;
      r2.w = r0.w * 0.997500002 + 0.00249999994;
      r3.x = r2.w * r2.w;
#else // _6ECA8248
      r0.yzw = r1.yyy ? float3(0, 0, 0) : r0.yzw;
      r3.x = r0.x * 0.997500002 + 0.00249999994;
      r3.y = r3.x * r3.x;
#endif
      r1.x = r1.x * r1.x;
#if _25517137
      r3.y = r2.w * r2.w + -1;
      r1.x = r1.x * r3.y + 1;
#else // _6ECA8248
      r3.z = r3.x * r3.x + -1;
      r1.x = r1.x * r3.z + 1;
#endif
      r1.x = r1.x * r1.x;
      r1.x = 4 * r1.x;
#if _25517137
      r3.yz = r2.ww * float2(0.797884583, -0.797884583) + float2(0, 1);
      r1.zw = r1.zw * r3.zz + r3.yy;
#else // _6ECA8248
      r3.xz = r3.xx * float2(0.797884583, -0.797884583) + float2(0, 1);
      r1.zw = r1.zw * r3.zz + r3.xx;
#endif
      r1.z = r1.z * r1.w;
      r1.x = r1.x * r1.z;
#if _25517137
      r1.x = r3.x / r1.x;
      r1.xzw = r1.xxx * r0.xyz;
      r2.w = cmp(0 < r3.w);
      r0.xyz = r2.www ? r0.xyz : 0;
      r1.xzw = clamp(r1.xzw * r3.www, 0.0, SCENE_SPECULAR_MAX);
#else // _6ECA8248
      r1.x = r3.y / r1.x;
      r1.xzw = r1.xxx * r0.yzw;
      r3.x = cmp(0 < r2.w);
      r0.yzw = r3.xxx ? r0.yzw : 0;
      r1.xzw = clamp(r1.xzw * r2.www, 0.0, SCENE_SPECULAR_MAX);
#endif
      o0.xyz = r1.xzw * r2.xyz;
#if _25517137
      r1.x = saturate(r3.w * 0.5 + 0.5);
#else // _6ECA8248
      r1.x = saturate(r2.w * 0.5 + 0.5);
#endif
      r1.x = r1.x * r1.x;
#if _25517137
      r1.z = sqrt(abs(r3.w));
      r1.z = r1.z + -abs(r3.w);
      r0.w = r0.w * r1.z + abs(r3.w);
      r0.w = r1.y ? r1.x : r0.w;
      r0.xyz = -r0.xyz * r0.www + r0.www;
#else // _6ECA8248
      r1.z = sqrt(abs(r2.w));
      r1.z = r1.z + -abs(r2.w);
      r0.x = r0.x * r1.z + abs(r2.w);
      r0.x = r1.y ? r1.x : r0.x;
      r0.xyz = -r0.yzw * r0.xxx + r0.xxx;
#endif
      o1.xyz = r0.xyz * r2.xyz;
   }
   else
   {
      o0.xyz = float3(0, 0, 0);
      o1.xyz = float3(0, 0, 0);
   }
   return;
}
