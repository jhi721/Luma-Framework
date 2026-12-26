// Permutation 2211 of the game's uber post process (D3D9 0x77D0E418)
#define DOF_MODE 2
#define TONEMAPPER 2
#define IMAGE_GRAIN 1
#define SEPARATE_TRANSLUCENCY 1

cbuffer PixelConstants : register(b0)
{
   float4 PackedParameters : packoffset(c8);
   float4 MinMaxBlurClamp : packoffset(c9);
   float4 BloomTintAndScreenBlendThreshold : packoffset(c10);
   float4 ImageAdjustments1 : packoffset(c11);
   float4 ImageAdjustments2 : packoffset(c12);
   float4 ImageAdjustments3 : packoffset(c13);
   float4 HalfResMaskRect : packoffset(c14);
   float4 DOFKernelSize : packoffset(c15);
   float4 VignetteSettings : packoffset(c16);
   float4 VignetteColor : packoffset(c17);
}

Texture2D<float4> SceneColor : register(t0);
Texture2D<float4> Bloom : register(t1);
Texture2D<float4> NoiseTexture : register(t2);
Texture2D<float4> BokehLayers : register(t3);
Texture2D<float4> SeparateTranslucency : register(t4);
Texture2D<float4> VignetteTexture : register(t5);
Texture2D<float4> ColorGradingLUT : register(t6);
Texture2D<float4> HalfResolutionScene : register(t7);
SamplerState SceneColorSampler : register(s0);
SamplerState BloomSampler : register(s1);
SamplerState NoiseTextureSampler : register(s2);
SamplerState BokehLayersSampler : register(s3);
SamplerState SeparateTranslucencySampler : register(s4);
SamplerState VignetteTextureSampler : register(s5);
SamplerState ColorGradingLUTSampler : register(s6);
SamplerState HalfResolutionSceneSampler : register(s7);

#include "Includes/Tonemap.hlsl"
