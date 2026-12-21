// Persona 4 Golden - "custom_ps_Prim_Flat", the uber shader of the world and characters (decompiled, "UberMain" is unchanged), drawn into
// the scene target.
// The RGBA8 target of the game clamped the blend source, which the fp16 upgrade drops: the lighting goes negative (down to -0.29 in the
// scene) and alpha isn't bounded. "main" restores that clamp (rgb >= 0, alpha in the 0-1 range), but keeps color above 1 for HDR.
// This is a file as "DXBC::ClampOutput0" skips shaders with more than one "ret".
#define cmp
#define asfloatbits(value) asfloat((asuint(value) * 3u) * 0xaaaaaaabu)

cbuffer psConstant : register(b1)
{
   float4 uACA : packoffset(c0);
   float4 uMACA : packoffset(c1);
   float4 uMDC : packoffset(c2);
   float4 uMSC : packoffset(c3);
   float4 uMEC : packoffset(c4);
   float4 uLAC : packoffset(c5);
   float4 uLDC : packoffset(c6);
   float4 uLSC : packoffset(c7);
   float4 uLVEC : packoffset(c8);
   float4 uMK : packoffset(c9);
   float4 uEYE : packoffset(c10);
}

cbuffer psConstant2 : register(b2)
{
   float4 uFogColor : packoffset(c0);
   float4 shadow_color : packoffset(c1);
   float4 uFlag : packoffset(c2);
   float4 uBitsFlag : packoffset(c3);
   float4 uBlendFlag : packoffset(c4);
   float4 uBlendFactor : packoffset(c5);
   float4 uLIGHTTYPE : packoffset(c6);
   float4 uEdgeParam : packoffset(c7);
   float4 uEdgeColor : packoffset(c8);
   float4 uDEBUG_COLOR : packoffset(c9);
}

cbuffer psConstant4 : register(b4)
{
   float4 uDEFCOLOR : packoffset(c0);
}

SamplerState smpAlbedo : register(s0);
SamplerState smpAlbedo2 : register(s1);
SamplerState smpAlbedo3 : register(s2);
SamplerState smpAlbedo4 : register(s3);
SamplerState smpAlbedo_Shadow : register(s4);
Texture2D<float4> texAlbedo : register(t0);
Texture2D<float4> texAlbedo2 : register(t1);
Texture2D<float4> texAlbedo3 : register(t2);
Texture2D<float4> texAlbedo4 : register(t3);
Texture2D<float4> texAlbedo_Shadow : register(t4);

void UberMain(
    float4 v0 : COLOR0,
    float4 v1 : NORMAL0,
    float2 in_v2_xy : TEXCOORD0,
    float2 in_v2_zw : TEXCOORD1,
    float4 v3 : TEXCOORD2,
    float4 v4 : TEXCOORD3,
    float2 in_v5_xy : TEXCOORD4,
    float2 in_v5_zw : TEXCOORD6,
    float4 v6 : TEXCOORD5,
    float4 v7 : TEXCOORD7,
    out float4 o0 : SV_TARGET0)
{
   float4 v2 = 0;
   v2.xy = in_v2_xy;
   v2.zw = in_v2_zw;
   float4 v5 = 0;
   v5.xy = in_v5_xy;
   v5.zw = in_v5_zw;
   float4 r5, r6, r7;
   uint4 r0, r1, r2, r3, r4;

   r0.x = cmp(uLIGHTTYPE.x != 0.0) ? ~0u : 0u;
   if (r0.x != 0)
   {
      r0.x = cmp(0.0 != uDEFCOLOR.x) ? ~0u : 0u;
      r0.yzw = asuint((float3)(uACA.xyz * v0.xyz));
      r0.yzw = (uint3)(r0.xxx ? r0.yzw : asuint(uACA.xyz));
      r1.xyz = asuint((float3)(uMACA.xyz * asfloat(r0.yzw)));
      r2.w = asuint((float)(uMACA.w * uACA.w));
      r1.w = cmp(1.0 < uLIGHTTYPE.x) ? ~0u : 0u;
      if (r1.w != 0)
      {
         r1.w = asuint((float)(dot(v1.xyz, v1.xyz)));
         r1.w = asuint((float)(rsqrt(asfloat(r1.w))));
         r3.xyz = asuint((float3)(v1.xyz * asfloat(r1.www)));
         r4.xyz = asuint((float3)(float3(1.0, 1.0, 1.0) + -uLAC.xyz));
         r4.xyz = asuint((float3)(v0.xyz * asfloat(r4.xyz) + uLAC.xyz));
         r4.xyz = asuint((float3)(uMACA.xyz * asfloat(r4.xyz)));
         r5.xyz = uLAC.xyz * uMACA.xyz;
         r4.xyz = (uint3)(r0.xxx ? r4.xyz : asuint(r5.xyz));
         r1.w = asuint((float)(dot(asfloat(r3.xyz), uLVEC.xyz)));
         r5.xyz = uLDC.xyz * uMDC.xyz;
         r3.w = asuint((float)(max(0.0, asfloat(r1.w))));
         r4.w = cmp(uLIGHTTYPE.x >= 3.0) ? ~0u : 0u;
         r6.xyz = uEYE.xyz + -v6.xyz;
         r5.w = dot(r6.xyz, r6.xyz);
         r5.w = rsqrt(r5.w);
         r6.xyz = r6.xyz * r5.www + uLVEC.xyz;
         r1.w = cmp(asfloat(r1.w) >= 0.0) ? ~0u : 0u;
         r1.w = asuint((float)(r1.w ? 1.0 : 0.0));
         r7.xyz = uMSC.xyz * asfloat(r1.www);
         r7.xyz = uLSC.xyz * r7.xyz;
         r1.w = asuint((float)(dot(r6.xyz, asfloat(r3.xyz))));
         r1.w = asuint((float)(max(0.0, asfloat(r1.w))));
         r1.w = asuint((float)(log2(asfloat(r1.w))));
         r1.w = asuint((float)(10.0 * asfloat(r1.w)));
         r1.w = asuint((float)(exp2(asfloat(r1.w))));
         r3.xyz = asuint((float3)(r7.xyz * asfloat(r1.www)));
         r3.xyz = asuint((float3)(uMK.xxx * asfloat(r3.xyz)));
         r3.xyz = asuint((float3)(float3(0.00249999994, 0.00249999994, 0.00249999994) * asfloat(r3.xyz)));
         r3.xyz = (uint3)(asint(r3.xyz) & asint(r4.www));
         r4.xyz = asuint((float3)(r5.xyz * asfloat(r3.www) + asfloat(r4.xyz)));
         r3.xyz = asuint((float3)(asfloat(r4.xyz) + asfloat(r3.xyz)));
      }
      else
      {
         r3.xyz = asuint((float3)(float3(0.0, 0.0, 0.0)));
      }
      r0.yzw = asuint((float3)(asfloat(r0.yzw) * uMACA.xyz + uMEC.xyz));
      r0.yzw = asuint((float3)(asfloat(r0.yzw) + asfloat(r3.xyz)));
      r1.xyz = asuint((float3)(asfloat(r1.xyz) * v0.xyz + uMEC.xyz));
      r1.xyz = asuint((float3)(asfloat(r1.xyz) + asfloat(r3.xyz)));
      r1.w = asuint((float)(v0.w * asfloat(r2.w)));
      r2.xyz = (uint3)(r0.xxx ? r1.xyz : r0.yzw);
      r0.xyzw = (uint4)(r0.xxxx ? r1.xyzw : r2.xyzw);
   }
   else
   {
      r1.x = asuint((float)(uMACA.x + uMACA.y));
      r1.x = asuint((float)(uMACA.z + asfloat(r1.x)));
      r1.y = asuint((float)(uMACA.w * v0.w));
      r2.w = asuint((float)(uACA.w * asfloat(r1.y)));
      r1.x = cmp(0.0 != asfloat(r1.x)) ? ~0u : 0u;
      r2.xyz = asuint((float3)(v0.xyz));
      r3.xyz = asuint((float3)(uMACA.xyz));
      r3.w = asuint(r2.w);
      r0.xyzw = (uint4)(r1.xxxx ? r2.xyzw : r3.xyzw);
   }
   r1.x = asuint((float)(dot(v1.xyz, v1.xyz)));
   r1.y = asuint((float)(sqrt(asfloat(r1.x))));
   r1.y = cmp(asfloat(r1.y) == 0.0) ? ~0u : 0u;
   r1.zw = asuint((float2)(v7.xy / v7.ww));
   r1.z = asuint((float)(texAlbedo_Shadow.Sample(smpAlbedo_Shadow, asfloat(r1.zw)).x));
   if (r1.y != 0)
   {
      o0.xyzw = float4(0.0, 1.0, 0.0, 1.0);
      return;
   }
   r1.y = asuint((float)(min(uFlag.x, v5.z)));
   r1.w = cmp(0.0 == asfloat(r1.y)) ? ~0u : 0u;
   if (r1.w != 0)
   {
      r1.w = cmp(asfloat(r0.w) < 0.00100000005) ? ~0u : 0u;
      if (r1.w != 0)
         discard;
      r1.w = cmp(v5.x >= 0.0) ? ~0u : 0u;
      r2.xyz = asuint((float3)(-uFogColor.xyz + asfloat(r0.xyz)));
      r2.xyz = asuint((float3)(v5.xxx * asfloat(r2.xyz) + uFogColor.xyz));
      o0.xyz = asfloatbits(r1.www ? r2.xyz : r0.xyz);
      o0.w = asfloat(r0.w);
      return;
   }
   r2.xyzw = asuint((float4)(texAlbedo.Sample(smpAlbedo, v2.xy).xyzw));
   r3.xyz = cmp(float3(1.0, 2.0, 3.0) < asfloat(r1.yyy)) ? ~0u : 0u;
   if (r3.x != 0)
   {
      r1.y = cmp(1.0 == uBlendFlag.x) ? ~0u : 0u;
      r4.xyzw = asuint((float4)(texAlbedo2.Sample(smpAlbedo2, v2.zw).xyzw));
      r1.w = asuint((float)(uBlendFactor.x * asfloat(r4.w)));
      r5.xyz = asfloat(r4.xyz) * asfloat(r1.www) + asfloat(r2.xyz);
      r5.w = uBlendFactor.x * asfloat(r4.w) + asfloat(r2.w);
      r4.xyz = asuint((float3)(asfloat(r4.xyz) + -asfloat(r2.xyz)));
      r4.w = asuint((float)(1.0));
      r4.xyzw = asuint((float4)(asfloat(r4.xyzw) * asfloat(r1.wwww) + asfloat(r2.xyzw)));
      r2.xyzw = (uint4)(r1.yyyy ? asuint(r5.xyzw) : r4.xyzw);
   }
   if (r3.y != 0)
   {
      r1.y = cmp(1.0 == uBlendFlag.y) ? ~0u : 0u;
      r4.xyzw = asuint((float4)(texAlbedo3.Sample(smpAlbedo3, v3.xy).xyzw));
      r1.w = asuint((float)(uBlendFactor.y * asfloat(r4.w)));
      r5.xyz = asfloat(r4.xyz) * asfloat(r1.www) + asfloat(r2.xyz);
      r5.w = uBlendFactor.y * asfloat(r4.w) + asfloat(r2.w);
      r4.xyz = asuint((float3)(asfloat(r4.xyz) + -asfloat(r2.xyz)));
      r4.w = asuint((float)(1.0));
      r4.xyzw = asuint((float4)(asfloat(r4.xyzw) * asfloat(r1.wwww) + asfloat(r2.xyzw)));
      r2.xyzw = (uint4)(r1.yyyy ? asuint(r5.xyzw) : r4.xyzw);
   }
   if (r3.z != 0)
   {
      r1.y = cmp(1.0 == uBlendFlag.z) ? ~0u : 0u;
      r3.xyzw = asuint((float4)(texAlbedo4.Sample(smpAlbedo4, v4.xy).xyzw));
      r1.w = asuint((float)(uBlendFactor.z * asfloat(r3.w)));
      r4.xyz = asuint((float3)(asfloat(r3.xyz) * asfloat(r1.www) + asfloat(r2.xyz)));
      r4.w = asuint((float)(uBlendFactor.z * asfloat(r3.w) + asfloat(r2.w)));
      r3.xyz = asuint((float3)(asfloat(r3.xyz) + -asfloat(r2.xyz)));
      r3.w = asuint((float)(1.0));
      r3.xyzw = asuint((float4)(asfloat(r3.xyzw) * asfloat(r1.wwww) + asfloat(r2.xyzw)));
      r2.xyzw = (uint4)(r1.yyyy ? r4.xyzw : r3.xyzw);
   }
   r0.xyzw = asuint((float4)(asfloat(r2.xyzw) * asfloat(r0.xyzw)));
   r1.y = cmp(uLIGHTTYPE.y != 0.0) ? ~0u : 0u;
   if (r1.y != 0)
   {
      r1.y = asuint((float)(rsqrt(asfloat(r1.x))));
      r1.y = asuint((float)(v1.y * asfloat(r1.y)));
      r1.z = asuint((float)(1.0 + -asfloat(r1.z)));
      r1.z = asuint((float)(max(0.0, asfloat(r1.z))));
      r1.z = asuint((float)(v6.w * asfloat(r1.z)));
      r1.y = cmp(asfloat(r1.y) < 0.100000001) ? ~0u : 0u;
      r1.w = cmp(1.0 == uLIGHTTYPE.z) ? ~0u : 0u;
      r1.y = (uint)(asint(r1.w) & asint(r1.y));
      r1.y = (uint)(r1.y ? asuint(1065353216) : r1.z);
      r2.xyz = asuint((float3)(float3(1.0, 1.0, 1.0) + -shadow_color.xyz));
      r3.xyz = asuint((float3)(float3(1.0, 1.0, 1.0) + -asfloat(r2.xyz)));
      r1.yzw = asuint((float3)(asfloat(r1.yyy) * asfloat(r3.xyz) + asfloat(r2.xyz)));
      r0.xyz = asuint((float3)(asfloat(r1.yzw) * asfloat(r0.xyz)));
   }
   r1.y = cmp(asfloat(r0.w) < 0.00100000005) ? ~0u : 0u;
   if (r1.y != 0)
      discard;
   r1.y = cmp(0.0 != uBitsFlag.y) ? ~0u : 0u;
   r2.xyz = asuint((float3)(uEYE.xyz + -v6.xyz));
   r1.z = asuint((float)(dot(asfloat(r2.xyz), asfloat(r2.xyz))));
   r1.z = asuint((float)(rsqrt(asfloat(r1.z))));
   r2.xyz = asuint((float3)(asfloat(r2.xyz) * asfloat(r1.zzz)));
   r1.x = asuint((float)(rsqrt(asfloat(r1.x))));
   r3.xyz = asuint((float3)(v1.xyz * asfloat(r1.xxx)));
   r1.z = asuint((float)(dot(asfloat(r3.xyz), asfloat(r2.xyz))));
   r1.z = asuint((float)(min(0.0, asfloat(r1.z))));
   r4.xyz = asuint((float3)(v1.xyz * asfloat(r1.xxx) + -asfloat(r2.xyz)));
   r1.xzw = asuint((float3)(-asfloat(r1.zzz) * asfloat(r4.xyz) + asfloat(r2.xyz)));
   r1.x = asuint((float)(dot(asfloat(r1.xzw), asfloat(r3.xyz))));
   r1.x = asuint((float)(1.0 + -asfloat(r1.x)));
   r1.x = asuint((float)(min(uEdgeParam.y, asfloat(r1.x))));
   r1.x = asuint((float)(asfloat(r1.x) / uEdgeParam.y));
   r1.x = asuint((float)(log2(asfloat(r1.x))));
   r1.x = asuint((float)(uEdgeParam.z * asfloat(r1.x)));
   r1.x = asuint((float)(exp2(asfloat(r1.x))));
   r1.x = asuint((float)(saturate(uEdgeParam.x * asfloat(r1.x))));
   r1.xzw = asuint((float3)(uEdgeColor.xyz * asfloat(r1.xxx) + asfloat(r0.xyz)));
   r0.xyz = (uint3)(r1.yyy ? r1.xzw : r0.xyz);
   r1.x = cmp(v5.x >= 0.0) ? ~0u : 0u;
   r1.yzw = asuint((float3)(-uFogColor.xyz + asfloat(r0.xyz)));
   r1.yzw = asuint((float3)(v5.xxx * asfloat(r1.yzw) + uFogColor.xyz));
   o0.xyz = asfloatbits(r1.xxx ? r1.yzw : r0.xyz);
   o0.w = asfloat(r0.w);
}
void main(
    float4 v0 : COLOR0,
    float4 v1 : NORMAL0,
    float2 in_v2_xy : TEXCOORD0,
    float2 in_v2_zw : TEXCOORD1,
    float4 v3 : TEXCOORD2,
    float4 v4 : TEXCOORD3,
    float2 in_v5_xy : TEXCOORD4,
    float2 in_v5_zw : TEXCOORD6,
    float4 v6 : TEXCOORD5,
    float4 v7 : TEXCOORD7,
    out float4 o0 : SV_TARGET0)
{
   UberMain(v0, v1, in_v2_xy, in_v2_zw, v3, v4, in_v5_xy, in_v5_zw, v6, v7, o0);
   o0.rgb = max(o0.rgb, 0.0);
   o0.a = saturate(o0.a);
}
