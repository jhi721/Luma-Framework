// Writes the upscaler's device depth, a sharable R32_FLOAT copy of the scene's D24S8 for the SR bridge. Then the camera motion of the
// texels no patched mesh draw wrote (Core's "Effects::MotionVectors": the sky, the unpatched draws), from the frame camera's reprojection
// (column vectors, see "Includes/Effects/MotionVectorFill.hlsl"). Depth isn't reversed. With "reactive_enabled", it also writes the
// masks of FSR, XeSS and Luma TAA from what the alpha blended draws wrote.

#include "Includes/Effects/MotionVectorFill.hlsl"
#include "Includes/GameCBuffers.hlsl"

cbuffer MotionVectorFill : register(b0)
{
   CB::MotionVectorFillConstants fill;
};

Texture2D<float> depth : register(t0); // The scene depth (its copy if the depth isn't shader readable)
Texture2D<float2> mask_input : register(t1); // x reactive, y transparency & composition
RWTexture2D<float2> motion_vectors : register(u0);
RWTexture2D<float> device_depth : register(u1);
RWTexture2D<float> reactive : register(u2);
RWTexture2D<float> transparency : register(u3);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   uint2 size;
   motion_vectors.GetDimensions(size.x, size.y);
   if (any(id.xy >= size))
      return;
   if (fill.reactive_enabled != 0.0)
   {
      WriteFsrMasks(reactive, transparency, id.xy, mask_input.Load(int3(id.xy, 0)), fill.reactive_scale, fill.reactive_threshold);
   }
   const float scene_depth = depth.Load(int3(id.xy, 0));
   device_depth[id.xy] = scene_depth;
   if (IsObjectMotion(motion_vectors[id.xy]))
      return;
   WriteCameraMotion(motion_vectors, id.xy, size, float4x4(fill.reprojection[0], fill.reprojection[1], fill.reprojection[2], fill.reprojection[3]), fill.jitter_ndc, scene_depth);
}
