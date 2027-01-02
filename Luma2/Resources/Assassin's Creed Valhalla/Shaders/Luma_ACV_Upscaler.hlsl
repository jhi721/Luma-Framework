// Assassin's Creed Valhalla, what Luma draws around an upscaler in place of the game's TAA: "inputs_ps", the upscaler's inputs from the TAA's; "encode_ps",
// the upscaler's image into the TAA's three targets. The TAA runs on the tonemapped image: PQ in HDR, sRGB encoded in SDR. An upscaler gets it linear, 1.0
// being 80 nits, in the primaries it has.
#include "Includes/Common.hlsl"

static const float MAX_LINEAR = HDR10_MaxWhiteNits / sRGB_WhiteLevelNits; // PQ's 10000 nits

// ---- The upscaler's inputs ----

cbuffer UpscalerInputs : register(b0)
{
   // From the NDC (x, y, 1) of a pixel at the far depth to the previous frame's clip space: its x, y and w. Without the jitter. The fourth is for nearer ones,
   // see "GetCameraMotion".
   float4 PreviousClipX : packoffset(c0);
   float4 PreviousClipY : packoffset(c1);
   float4 PreviousClipW : packoffset(c2);
   float4 Size : packoffset(c3); // And 1 / size
   float FarDepth : packoffset(c4.x); // Linear. The sky's, as is all behind it.
   float NearPlane : packoffset(c4.y);
   float InverseFarDepth : packoffset(c4.z); // Of the far depth itself
   float HasMotionVectors : packoffset(c4.w); // 0: the camera's motion everywhere
   float IsPQ : packoffset(c5.x); // 0: sRGB encoded
   float MaxReactive : packoffset(c5.y);
}

Texture2D<float4> ColorMap : register(t0);
Texture2D<float4> MotionVectorMap : register(t1); // R8G8B8A8_UNORM, see "GetObjectMotion"
Texture2D<float> LinearDepthMap : register(t2);
Texture2D<float> ResponsiveMap : register(t3);
Texture2D<float4> DitherMap : register(t4); // The color again where its alpha is 1. Elsewhere it's garbage, or the color with an alpha of 0.

struct UpscalerInputsOutput
{
   float4 color : SV_Target0; // Linear, 1.0 = 80 nits. R16G16B16A16_FLOAT
   float2 motion : SV_Target1; // Previous - current, in pixels, y down
   float depth : SV_Target2; // Of an infinite projection: 1 at the near plane, 0 in the sky
   float reactive : SV_Target3;
};

// What isn't a number would spread through an upscaler's history
float3 DecodeColor(float3 color)
{
   color = (color >= 0.0 && color <= FLT_MAX) ? color : 0.0;
   return IsPQ != 0.0 ? (PQ_to_Linear(color, GCT_SATURATE) * MAX_LINEAR) : min(gamma_sRGB_to_linear(color, GCT_NONE), MAX_LINEAR);
}

// Current - previous UV, y down, without the jitter. Two codes of 12 bits, 2047 being 0: x is r and the high half of g, y is the low half of g and b.
// The game's formula (0xA72D654C) takes them apart with floats, this one with integers.
float2 GetObjectMotion(int2 pixel)
{
   const uint3 bytes = uint3(MotionVectorMap.Load(int3(pixel, 0)).rgb * 255.0 + 0.5);
   const int2 code = int2((bytes.r << 4) | (bytes.g >> 4), ((bytes.g & 15) << 8) | bytes.b);
   const float2 value = clamp((code - 2047) / 2047.0, -1.0, 1.0);
   return sign(value) * 0.2 * sqr(sqr(value));
}

// The same of what stands still, by the camera alone. The sky always needs it: the game leaves it out of its motion vectors, which hold older frames' there.
// `nearness`: 1 / linear depth - 1 / the far depth, 0 for the sky
float2 GetCameraMotion(float2 uv, float nearness)
{
   const float3 position = float3(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 1.0);
   float3 previous = float3(dot(PreviousClipX.xyz, position), dot(PreviousClipY.xyz, position), dot(PreviousClipW.xyz, position));
   previous += float3(PreviousClipX.w, PreviousClipY.w, PreviousClipW.w) * nearness;
   return uv - (previous.xy / previous.z * float2(0.5, -0.5) + 0.5);
}

UpscalerInputsOutput inputs_ps(float4 position : SV_Position)
{
   const int2 pixel = int2(position.xy);
   const float linear_depth = LinearDepthMap.Load(int3(pixel, 0));
   const bool is_sky = linear_depth >= FarDepth;
   const float4 dither = DitherMap.Load(int3(pixel, 0));

   UpscalerInputsOutput output;
   output.color = float4(ApplyFP16StoreRoundingCorrection(DecodeColor(dither.a > 0.5 ? dither.rgb : ColorMap.Load(int3(pixel, 0)).rgb)), 1.0);
   const float nearness = is_sky ? 0.0 : (1.0 / linear_depth - InverseFarDepth);
   output.motion = -((is_sky || HasMotionVectors == 0.0) ? GetCameraMotion(position.xy * Size.zw, nearness) : GetObjectMotion(pixel)) * Size.xy;
   output.motion = all(abs(output.motion) < 65504.0) ? output.motion : 0.0; // A larger one is infinite in its texture
   output.depth = is_sky ? 0.0 : saturate(NearPlane / linear_depth);
   output.reactive = min(ResponsiveMap.Load(int3(pixel, 0)), MaxReactive);
   return output;
}

// ---- The upscaler's output ----

cbuffer UpscalerEncode : register(b0)
{
   float EncodesPQ : packoffset(c0.x); // 0: sRGB
   float NoiseAmplitude : packoffset(c0.y);
   float NoiseSeed : packoffset(c0.z);
}

Texture2D<float4> UpscaledMap : register(t0);

struct TAAOutput
{
   float4 color : SV_Target0;
   float4 history : SV_Target1; // The alpha is a weight: with 1 the game's TAA takes its current pixel alone, if it draws the next frame
   float mask : SV_Target2;
};

// The TAA's own, -0.5 to 0.5
float GetNoise(uint2 pixel)
{
   uint hash = pixel.x * 1664525 + pixel.y + uint(NoiseSeed);
   hash = (hash ^ 61) ^ (hash >> 16);
   hash *= 9;
   hash ^= hash >> 4;
   hash *= 0x27D4EB2D;
   hash ^= hash >> 15;
   return hash / 4294967296.0 - 0.5;
}

TAAOutput encode_ps(float4 position : SV_Position)
{
   float3 color = clamp(UpscaledMap.Load(int3(position.xy, 0)).rgb, 0.0, MAX_LINEAR);
   color = EncodesPQ != 0.0 ? Linear_to_PQ(color / MAX_LINEAR, GCT_NONE) : linear_to_sRGB_gamma(color, GCT_NONE);
   if (NoiseAmplitude > 0.0)
      color += GetNoise(uint2(position.xy)) * NoiseAmplitude;

   TAAOutput output;
   output.color = float4(color, 1.0);
   output.history = output.color;
   output.mask = 0.0;
   return output;
}
