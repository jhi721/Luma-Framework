// The upscalers' depth and the camera motion of the texels no patched mesh draw wrote (Core's "SceneMotionVectors": the pre-rendered
// background, the unpatched draws), from the scene's hardware depth (dgVoodoo's D24S8, standard, the background's through oDepth) and
// the frame camera's reprojection. With "reactive_enabled", FSR's and Luma TAA's masks from what the alpha blended draws wrote (see
// "../Includes/MotionVectorFill.hlsl"). RE4 2005's.

#include "../Includes/MotionVectorFill.hlsl"
#include "Includes/GameCBuffers.hlsl"

cbuffer MotionVectorFill : register(b0)
{
   CB::MotionVectorFillConstants fill;
};

Texture2D<float> depth : register(t0);       // R24_UNORM_X8_TYPELESS view of the scene depth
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
   const float z = depth.Load(int3(id.xy, 0));
   device_depth[id.xy] = z;
   // RE0's target border outside the room's region: never shown, but SMAA T2x reads the whole target
   if (any(id.xy >= uint2(fill.viewport_size)))
   {
      motion_vectors[id.xy] = 0.0;
      return;
   }
   // The patched draws and the camera motion are UV deltas of the viewport; the upscalers and SMAA T2x read them in the target's UV
   // (RE0's viewport is the room's region of its target). Only the last fill scales: the one before the blended draws leaves its
   // camera motion to it.
   const float2 scale = fill.to_target_uv != 0.0 ? fill.viewport_size / float2(size) : 1.0;
   const float2 motion = motion_vectors[id.xy];
   if (IsObjectMotion(motion))
   {
      motion_vectors[id.xy] = motion * scale;
      return;
   }
   const float2 camera_motion = CameraMotion(id.xy, uint2(fill.viewport_size), fill.reprojection, fill.jitter_ndc, z);
   // A point the previous camera can't project (w near 0, after a cut) gets none
   motion_vectors[id.xy] = IsObjectMotion(camera_motion) ? camera_motion * scale : 0.0;
}
