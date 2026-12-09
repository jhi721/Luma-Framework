// The upscalers' depth and the camera motion of the texels no patched mesh draw wrote (Core's "SceneMotionVectors": the sky, the
// unpatched draws), from the scene's hardware depth (D24) and the frame camera's reprojection. With "reactive_enabled", FSR's and Luma
// TAA's masks from what the alpha blended draws wrote, split as Bayonetta's (Luma_Bayonetta_MotionVectorFill.hlsl). Adapted from the Dead
// Space Trilogy mod's Luma_DS_MotionVectorFill.hlsl.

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
RWTexture2D<float> previous_additive : register(u4); // The additive draws' mask of the previous frame, replaced here

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   uint2 size;
   motion_vectors.GetDimensions(size.x, size.y);
   if (any(id.xy >= size))
      return;
   if (fill.reactive_enabled != 0.0)
   {
      // The additive draws write y = 0, so x > y is theirs: x = m/(1+m) * a stays under ~0.15 on this gamma encoded LDR scene's
      // particles (item sparkles), which a threshold drops, so scaled and capped at 0.9 without one. The alpha blended draws (x = y = a)
      // only over the threshold: a continuous mask shakes whole sprites. The previous frame's additive part is kept, as the upscaler's
      // history still holds a particle that went out.
      const float2 mask = mask_input.Load(int3(id.xy, 0));
      const float current_additive = (mask.x > mask.y ? mask.x : 0.0);
      const float additive = min(max(current_additive, previous_additive[id.xy]) * fill.reactive_scale, 0.9);
      previous_additive[id.xy] = current_additive;
      const float alpha_blended = (mask.y < fill.reactive_threshold ? 0.0 : 0.9);
      reactive[id.xy] = max(additive, alpha_blended);
      transparency[id.xy] = mask.y;
   }
   const float z = depth.Load(int3(id.xy, 0));
   device_depth[id.xy] = saturate(z * fill.depth_scale);
   if (IsObjectMotion(motion_vectors[id.xy]))
      return;
   WriteCameraMotion(motion_vectors, id.xy, size, fill.reprojection, fill.jitter_ndc, z);
}
