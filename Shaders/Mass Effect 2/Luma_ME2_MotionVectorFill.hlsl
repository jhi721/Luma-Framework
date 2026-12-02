// The upscalers' inputs from the scene's alpha, where UE3 writes the linear view depth (65504 for the sky): the device
// depth, the camera motion (from the vc4 view projection, turned into column vectors on the CPU) and, when enabled, the
// reactive masks (see "Includes/MotionVectorFill.hlsl"). The game has no depth view to read, and its depth isn't reversed.

#include "../Includes/MotionVectorFill.hlsl"
#include "Includes/GameCBuffers.hlsl"

cbuffer MotionVectorFill : register(b0)
{
   CB::MotionVectorFillConstants fill;
};

Texture2D<float4> scene : register(t0);
RWTexture2D<float2> motion_vectors : register(u0);
RWTexture2D<float> device_depth : register(u1);
Texture2D<float2> mask_input : register(t1); // x reactive, y transparency & composition (both max blended)
RWTexture2D<float> reactive : register(u2);
RWTexture2D<float> transparency : register(u3);
RWTexture2D<float> previous_additive : register(u4); // The additive draws' mask of the previous frame, replaced here

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   uint2 size;
   motion_vectors.GetDimensions(size.x, size.y);
   if (any(id.xy >= size))
      return;
   const float4 color = scene.Load(int3(id.xy, 0));
   if (fill.reactive_enabled != 0.0)
   {
      // Split as in "Luma_ME1_MotionVectorFill.hlsl". The additive draws write y = 0, so x > y is theirs. They take no
      // threshold, only the scale and the 0.9 cap: faint additive draws (ME1's holograms measured x = m/(1+m) * a of
      // 0.05-0.4) would fall under one. The alpha blended draws (x = y = a: smoke, glass) count only above the threshold,
      // as a continuous mask shakes whole sprites. We keep the previous frame's additive part, as the upscaler's history
      // still holds a glow that went out.
      const float2 mask = mask_input.Load(int3(id.xy, 0));
      const float current_additive = (mask.x > mask.y ? mask.x : 0.0);
      const float additive = min(max(current_additive, previous_additive[id.xy]) * fill.reactive_scale, 0.9);
      previous_additive[id.xy] = current_additive;
      const float alpha_blended = (mask.y < fill.reactive_threshold ? 0.0 : 0.9);
      reactive[id.xy] = max(additive, alpha_blended);
      transparency[id.xy] = mask.y;
   }
   // max() also drops a NaN, and a cleared (0) alpha lands on the near plane
   const float depth = saturate(fill.depth_from_view.x + fill.depth_from_view.y / max(color.a, 1e-4));
   device_depth[id.xy] = depth;
   if (IsObjectMotion(motion_vectors[id.xy]))
      return;
   WriteCameraMotion(motion_vectors, id.xy, size, fill.reprojection, fill.jitter_ndc, depth);
}
