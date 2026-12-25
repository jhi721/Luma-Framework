// Permutation 2000 of the game's uber post process (D3D9 0x7CCD8EC4)
#define DOF_MODE 2
#define TONEMAPPER 0
#define IMAGE_GRAIN 0
#define SEPARATE_TRANSLUCENCY 0

cbuffer PixelConstants : register(b0)
{
   float4 PackedParameters : packoffset(c8);
   float4 MinMaxBlurClamp : packoffset(c9);
   float4 BloomTintAndScreenBlendThreshold : packoffset(c10);
   float4 HalfResMaskRect : packoffset(c11);
   float4 DOFKernelSize : packoffset(c12);
   float4 VignetteSettings : packoffset(c13);
   float4 VignetteColor : packoffset(c14);
}

Texture2D<float4> SceneColor : register(t0);
Texture2D<float4> Bloom : register(t1);
Texture2D<float4> BokehLayers : register(t2);
Texture2D<float4> VignetteTexture : register(t3);
Texture2D<float4> ColorGradingLUT : register(t4);
Texture2D<float4> HalfResolutionScene : register(t5);
SamplerState SceneColorSampler : register(s0);
SamplerState BloomSampler : register(s1);
SamplerState BokehLayersSampler : register(s2);
SamplerState VignetteTextureSampler : register(s3);
SamplerState ColorGradingLUTSampler : register(s4);
SamplerState HalfResolutionSceneSampler : register(s5);

#include "Includes/Tonemap.hlsl"
