// Yakuza Kiwami ps_glow_pass0 (0x88B980FC, DXIL SM 6.0): the glow's level 0 (1024x512, 8-bit), the downsampled scene (t1) x c_ps_user[2] (rgb, then
// the alpha weight in w) plus, with c_bool & 8, the 4K scene (t0) above the stage's threshold c_ps_user[0] x its gain c_ps_user[1] (both with the
// alpha weight in x, then rgb). The output's alpha is the luma's.
// On the draws main.cpp flags, t0 is read as the vanilla 8-bit scene: a threshold of 0.976 x 16 adds 0.38 at most there, the fp16 scene saturated it.
// The game's one bilinear tap reads 2x2 of the 3.75x4.2 scene texels under each target texel at 4K, so the jitter made small highlights flicker:
// 4 taps cover them all, thresholded before they are averaged to keep the mean.

#include "Includes/Common.hlsl"

Texture2D<float4> scene : register(t0);
Texture2D<float4> scene_downsampled : register(t1);

SamplerState scene_sampler : register(s0);
SamplerState scene_downsampled_sampler : register(s1);

cbuffer cb_user : register(b9)
{
   float4 c_ps_user[16] : packoffset(c000.x);
};

cbuffer cb13 : register(b13)
{
   uint c_bool : packoffset(c000.x);
};

static const float3 kGlowLuma = float3(0.298912, 0.586611, 0.114478);

float4 ThresholdGlow(float2 uv)
{
   const float3 color = YKR_SampleVanillaScene(scene, scene_sampler, uv).rgb;
   const float4 excess = saturate(float4(dot(color, kGlowLuma), color) - c_ps_user[0]);
   return saturate(excess * c_ps_user[1]);
}

float4 main(
    linear float2 TEXCOORD : TEXCOORD) : SV_Target
{
   const float3 base = scene_downsampled.Sample(scene_downsampled_sampler, TEXCOORD).rgb;
   float4 glow = float4(dot(base, kGlowLuma), base) * c_ps_user[2].wxyz;
   // A quarter of a target texel
   const float2 offset = float2(ddx(TEXCOORD.x), ddy(TEXCOORD.y)) * 0.25;
   if ((c_bool & 8u) != 0u)
   {
      if (LumaData.CustomData1 != 0u)
      {
         glow += 0.25 * (ThresholdGlow(TEXCOORD - offset) + ThresholdGlow(TEXCOORD + float2(offset.x, -offset.y)) + ThresholdGlow(TEXCOORD + float2(-offset.x, offset.y)) + ThresholdGlow(TEXCOORD + offset));
      }
      else
      {
         glow += ThresholdGlow(TEXCOORD);
      }
   }
   // The focus blur upgrades this target to fp16 (see ps_focus_blur_pass1 0x3659FB11), the glow keeps the 8-bit one's clamp
   return saturate(glow.yzwx);
}
