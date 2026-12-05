// SMAA T2x on the HDR scene, before the bloom prefilter and the tonemap read it (main.cpp "DrawSMAAT2xOnScene"). Under T2x the
// game's TAA output is its input (see "DrawSRInPlaceOfTAA"), so the bloom threshold would otherwise see the unresolved, jittered
// frame and bloom more than after the TAA. "encode_cs" writes the scene for SMAA as gamma code of a max-channel Reinhard after the
// tonemap's exposure (the edge thresholds then see roughly what the display shows, and the resolve blends compressed highlights);
// "decode_cs" inverts it from the T2x resolve into the scene. Both run in the prefilter's or the tonemap's state, whose cb10 is HDR_PARAMS.

#include "Includes/Common.hlsl"

cbuffer CB_CUSTOM : register(b10)
{
   float4 cb10[3]; // HDR_PARAMS
}

#define KeyValue cb10[2].w

StructuredBuffer<float> LuminanceOutput : register(t0); // [0] = adapted log2 luminance
Texture2D<float4> Source : register(t1);                // encode: the scene; decode: the T2x resolve (gamma)
Texture2D<float4> EncodedScene : register(t2);          // decode: encode_cs' output, for the scene's alpha
RWTexture2D<float4> Output : register(u0);

// The tonemap's exposure (Luma_SRTTR_Tonemap.hlsl), floored so a zero key value decodes to black rather than NaN
float SceneExposure()
{
   return max(KeyValue / (exp2(LuminanceOutput[0]) + 6.103515625e-05), 1e-6);
}

[numthreads(8, 8, 1)] void encode_cs(uint3 id : SV_DispatchThreadID) {
   const float4 scene = Source.Load(int3(id.xy, 0));
   // The [0, 5000] clamp of the game's TAA output, which T2x replaces (max drops NaN)
   const float3 color = min(max(scene.rgb, 0.0), 5000.0) * SceneExposure();
   Output[id.xy] = float4(linear_to_gamma(color / (1.0 + max3(color)), GCT_MIRROR), scene.a);
}

    [numthreads(8, 8, 1)] void decode_cs(uint3 id : SV_DispatchThreadID)
{
   const float3 compressed = gamma_to_linear(Source.Load(int3(id.xy, 0)).rgb, GCT_MIRROR);
   // fp16 rounds the brightest values to 1: cap the expansion there
   const float3 color = compressed / max(1.0 - max3(compressed), 1.0 / 2048.0);
   Output[id.xy] = float4(color / SceneExposure(), EncodedScene.Load(int3(id.xy, 0)).a);
}
