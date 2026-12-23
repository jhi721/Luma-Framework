// DLAA passes for Yakuza Kiwami, drawn by main.cpp with "DrawFullscreenPassD3D12()" (b0: the target's width and height, then each
// pass' own constants). They also feed FSR, XeSS and Luma TAA, "DLSS" below stands for any of them. The scene (S) it antialiases is the fp16
// one the color correct (ccr) reads: the material curve's gamma encoding, extended above 1 in HDR. DLSS gets it in a linear-like domain (2.2,
// undone exactly after it), with the motion of the characters and world objects where their patched draws wrote it and camera motion elsewhere.

#include "Includes/Effects/MotionVectorFill.hlsl"

// For "gamma_to_linear" and "linear_to_gamma" only: Luma's cbuffers aren't in these passes' root signature, nothing here reads them
#include "Includes/Common.hlsl"

Texture2D<float4> source : register(t0);

// The scene depth (D32S8, standard Z, with the hair) into an R32 copy at the low-res depth draw, for DLSS at the ccr. The game clears a depth in
// between, though it's unclear whether it is this one.
float4 copy_ps(float4 position : SV_Position) : SV_Target
{
   return source.Load(int3(position.xy, 0));
}

Texture2D<float2> object_motion : register(t1);

cbuffer MotionVectorConstants : register(b0)
{
   float2 size;
   // 1 if "object_motion" counts this frame, else t1 is a stand-in
   float use_object_motion;
   float padding;
   // Current clip space to the previous frame's, column vectors, both unjittered
   row_major float4x4 reprojection;
   float2 jitter_ndc;
}

// "source": the depth copy, "object_motion": what the patched prepass draws of the characters and world objects wrote (UV deltas, previous minus
// current, like the camera motion; MOTION_VECTOR_MARKER where nothing was written: the target is cleared to it). Everything else gets the camera
// motion (see "CameraMotion()"). A point the previous camera can't project (w = 0) gets none: DLSS spreads a non finite motion vector through
// its history
float2 motion_vectors_ps(float4 position : SV_Position) : SV_Target
{
   const uint2 pixel = uint2(position.xy);
   const float2 object = object_motion.Load(int3(pixel, 0));
   // A non finite or NaN one gets the camera motion
   const bool is_object = use_object_motion != 0.0 && IsObjectMotion(object);
   const float2 motion = is_object ? object : CameraMotion(pixel, uint2(size), reprojection, jitter_ndc, source.Load(int3(pixel, 0)).x);
   return all(isfinite(motion)) ? motion : 0.0;
}

// For "reactive_mask_ps" ("source" at half resolution)
SamplerState linear_sampler : register(s0);

cbuffer ReactiveMaskConstants : register(b0)
{
   float2 reactive_size;
   float reactive_scale;
}

// "source": an offscreen particle buffer, premultiplied color and transmittance (0 and 1 where nothing drew, so the background stays exactly 0). The
// color counts too: additive particles keep the transmittance. 0.9 at most (FSR-Best-Practices FMSK-4)
float4 reactive_mask_ps(float4 position : SV_Position) : SV_Target
{
   const float4 particles = source.SampleLevel(linear_sampler, position.xy / reactive_size, 0);
   const float coverage = saturate(max(1.0 - particles.a, max3(particles.rgb)));
   return min(coverage * reactive_scale, 0.9);
}

Texture2D<float4> water_scene : register(t1);

cbuffer TransparencyMaskConstants : register(b0)
{
   float2 transparency_size;
   float transparency_scale;
}

// "source": the scene before the water's draws, "water_scene": after them. How much of a pixel's color they changed, for FSR's transparency &
// composition mask and the reactive one of the others: the reflections move unlike the ground, whose motion vectors the pixel has. A non finite pixel gets 0
float4 transparency_mask_ps(float4 position : SV_Position) : SV_Target
{
   const int3 pixel = int3(position.xy, 0);
   const float3 before = source.Load(pixel).rgb;
   const float3 after = water_scene.Load(pixel).rgb;
   // The bias keeps the mask from amplifying the noise near black
   const float change = max3(abs(after - before)) / (max(max3(before), max3(after)) + 0.02);
   return min(saturate(change) * transparency_scale, 0.9);
}

// S into DLSS' input (DLSS ignores the alpha). A non finite pixel of the fp16 scene would spread through DLSS' history: NaN goes to 0 (max),
// infinity and its overflow from the power to fp16's largest value
float4 decode_ps(float4 position : SV_Position) : SV_Target
{
   const float4 color = source.Load(int3(position.xy, 0));
   return float4(min(gamma_to_linear(color.rgb, GCT_POSITIVE), 65504.0), color.a);
}

// DLSS' output back into S, drawn with an RGB write mask: some ccr permutations read S' alpha
float4 encode_ps(float4 position : SV_Position) : SV_Target
{
   return float4(linear_to_gamma(source.Load(int3(position.xy, 0)).rgb, GCT_POSITIVE), 1.0);
}
