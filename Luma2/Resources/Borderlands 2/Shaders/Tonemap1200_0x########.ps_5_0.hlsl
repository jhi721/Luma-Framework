// Permutation 1200 of the game's uber post process (D3D9 0xDB42A7B8)
#define DOF_MODE 1
#define TONEMAPPER 2
#define IMAGE_GRAIN 0
#define SEPARATE_TRANSLUCENCY 0

cbuffer PixelConstants : register(b0)
{
   float4 PackedParameters : packoffset(c8);
   float4 MinMaxBlurClamp : packoffset(c9);
   float4 BloomTintAndScreenBlendThreshold : packoffset(c10);
   float4 ImageAdjustments2 : packoffset(c11);
   float4 ImageAdjustments3 : packoffset(c12);
   float4 DOFKernelSize : packoffset(c13);
   float4 VignetteSettings : packoffset(c14);
   float4 VignetteColor : packoffset(c15);
}

Texture2D<float4> SceneColor : register(t0);
Texture2D<float4> Bloom : register(t1);
Texture2D<float4> VignetteTexture : register(t2);
Texture2D<float4> ColorGradingLUT : register(t3);
SamplerState SceneColorSampler : register(s0);
SamplerState BloomSampler : register(s1);
SamplerState VignetteTextureSampler : register(s2);
SamplerState ColorGradingLUTSampler : register(s3);

#include "Includes/Tonemap.hlsl"
