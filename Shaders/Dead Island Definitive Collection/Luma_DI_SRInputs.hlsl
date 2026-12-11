// The upscalers' inputs the game doesn't render, at the tonemap 0xA6EC1DEC right before the upscaler (main.cpp "DrawUpscaler"), the
// mask writes of the draws without motion vectors of their own (main.cpp "DrawWithReactiveMask"), and the upscaler's output written
// back into the scene.

#include "../Includes/MotionVectorFill.hlsl"
#include "Includes/Common.hlsl"

// "exposure_cs": the tonemap's t1 (LUM_16x16_A), whose texel (0, 0).x multiplies the scene before the curve
// (Tonemap_0xA6EC1DEC.ps_5_0.hlsl), into the upscalers' 1x1 exposure (DLSS-Best-Practices EXP-1, FSR-Best-Practices FIN-4)
Texture2D<float4> tonemap_exposure : register(t0);
RWTexture2D<float> exposure : register(u0);

// "masks_cs": FSR's, XeSS's and Luma TAA's masks from what the water, glass and particle draws wrote (x reactivity, y transparency &
// composition, max blended), at the motion vectors' size
#define ReactiveScaleRT     LumaData.CustomData3
#define ReactiveThresholdRT LumaData.CustomData4
Texture2D<float2> draws_mask : register(t1);
RWTexture2D<float> reactive : register(u1);     // R8
RWTexture2D<float> transparency : register(u2); // R8

// "reactive_constant_ps": the mask of a draw with blending off (opaque water): a constant reactivity where it draws, no transparency
// & composition. Its target is main.cpp's "REACTIVE_SLOT".
#define ConstantReactiveRT LumaData.CustomData3

// False for 0, negative, NaN and Inf: NaN fails every ordered compare. Only on a computed or loaded value: fxc keeps these compares
// there, but without /Gis it assumes a raw constant-buffer read finite and deletes them.
bool IsFinitePositive(float x)
{
   return x > 0.0 && x <= FLT_MAX;
}

[numthreads(1, 1, 1)] void exposure_cs() {
   const float value = tonemap_exposure.Load(int3(0, 0, 0)).x;
   // The upscalers divide by it: 0, NaN or Inf would turn their output to NaN
   exposure[uint2(0, 0)] = IsFinitePositive(value) ? value : 1.0;
}

    [numthreads(8, 8, 1)] void masks_cs(uint3 id : SV_DispatchThreadID)
{
   uint2 size;
   reactive.GetDimensions(size.x, size.y);
   if (any(id.xy >= size))
      return;
   WriteFsrMasks(reactive, transparency, id.xy, draws_mask.Load(int3(id.xy, 0)), ReactiveScaleRT, ReactiveThresholdRT);
}

float2 reactive_constant_ps() : SV_Target7
{
   return float2(ConstantReactiveRT, 0.0);
}

// "scene_write_back_ps": the upscaler's linear output back into the scene (1_RG11B10F_A, R11G11B10_FLOAT) before the scene's post
// passes (main.cpp "SHADER_HASHES_SCENE_POST_FIRST"). The format rounds each channel to its own float step (6 mantissa bits in R and
// G, 5 in B), which bands smooth gradients and tints them yellow or blue: a triangular dither of one step per channel goes in first.
// It can't store negatives.
Texture2D<float3> upscaled : register(t0);

float4 scene_write_back_ps(float4 pos : SV_Position) : SV_Target
{
   float2 size;
   upscaled.GetDimensions(size.x, size.y);
   const float3 color = max(upscaled.Load(int3(pos.xy, 0)), 0.0);
   // One step: 2^(exponent - mantissa bits); below the smallest normal (2^-14) the denormals share that exponent's step. The
   // format's max (65024) bounds the exponent, so an Inf input stays Inf instead of becoming Inf * 0.
   const float3 mantissa_bits = float3(6.0, 6.0, 5.0);
   const float3 quantization_step = exp2(floor(log2(clamp(color, exp2(-14.0), 65024.0))) - mantissa_bits);
   const float2 uv = pos.xy / size;
   const float time = frac(LumaSettings.FrameIndex / 1337.7331) + 0.5;
   const float3 noise = NRand3(uv, time) + NRand3(uv + 0.5789, time) - 1.0;
   return float4(max(color + noise * quantization_step, 0.0), 1.0);
}
