// Permutation 2201 of the game's uber post process (D3D9 0x69CF92AD)
#define DOF_MODE 2
#define TONEMAPPER 2
#define IMAGE_GRAIN 0
#define SEPARATE_TRANSLUCENCY 1

cbuffer PixelConstants : register(b0)
{
   float4 PackedParameters : packoffset(c8);
   float4 MinMaxBlurClamp : packoffset(c9);
   float4 BloomTintAndScreenBlendThreshold : packoffset(c10);
   float4 ImageAdjustments2 : packoffset(c11);
   float4 ImageAdjustments3 : packoffset(c12);
   float4 HalfResMaskRect : packoffset(c13);
   float4 DOFKernelSize : packoffset(c14);
   float4 VignetteSettings : packoffset(c15);
   float4 VignetteColor : packoffset(c16);
}

Texture2D<float4> SceneColor : register(t0);
Texture2D<float4> Bloom : register(t1);
Texture2D<float4> BokehLayers : register(t2);
Texture2D<float4> SeparateTranslucency : register(t3);
Texture2D<float4> VignetteTexture : register(t4);
Texture2D<float4> ColorGradingLUT : register(t5);
Texture2D<float4> HalfResolutionScene : register(t6);
SamplerState SceneColorSampler : register(s0);
SamplerState BloomSampler : register(s1);
SamplerState BokehLayersSampler : register(s2);
SamplerState SeparateTranslucencySampler : register(s3);
SamplerState VignetteTextureSampler : register(s4);
SamplerState ColorGradingLUTSampler : register(s5);
SamplerState HalfResolutionSceneSampler : register(s6);

#include "Includes/Tonemap.hlsl"
