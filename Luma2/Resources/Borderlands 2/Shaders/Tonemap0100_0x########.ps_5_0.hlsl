// Permutation 0100 of the game's uber post process (D3D9 0xFE44E8EA)
#define DOF_MODE 0
#define TONEMAPPER 1
#define IMAGE_GRAIN 0
#define SEPARATE_TRANSLUCENCY 0

cbuffer PixelConstants : register(b0)
{
   float4 BloomTintAndScreenBlendThreshold : packoffset(c8);
   float4 ImageAdjustments2 : packoffset(c9);
   float4 HalfResMaskRect : packoffset(c10);
   float4 DOFKernelSize : packoffset(c11);
   float4 VignetteSettings : packoffset(c12);
   float4 VignetteColor : packoffset(c13);
}

Texture2D<float4> SceneColor : register(t0);
Texture2D<float4> Bloom : register(t1);
Texture2D<float4> VignetteTexture : register(t2);
Texture2D<float4> ColorGradingLUT : register(t3);
Texture2D<float4> HalfResolutionScene : register(t4);
SamplerState SceneColorSampler : register(s0);
SamplerState BloomSampler : register(s1);
SamplerState VignetteTextureSampler : register(s2);
SamplerState ColorGradingLUTSampler : register(s3);
SamplerState HalfResolutionSceneSampler : register(s4);

#include "Includes/Tonemap.hlsl"
