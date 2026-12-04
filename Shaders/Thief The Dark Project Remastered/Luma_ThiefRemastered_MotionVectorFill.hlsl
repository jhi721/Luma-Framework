// Camera motion for the motion vector pixels no patched draw wrote, which still hold the marker the scene started with (the largest
// float16). The scene depth (D24S8, not reversed) is reprojected from the current frame's camera to the previous one's (RenderView's
// model view times projection, transposed to column vectors in main.cpp). When enabled, it also writes FSR's and Luma TAA's masks from
// what the blended scene draws wrote (see "../Includes/MotionVectorFill.hlsl").
#include "../Includes/MotionVectorFill.hlsl"
#include "Includes/GameCBuffers.hlsl"

cbuffer MotionVectorFill : register(b0)
{
   CB::MotionVectorFillConstants constants;
};

Texture2D<float> depth : register(t0); // R24_UNORM_X8_TYPELESS view of the scene depth
RWTexture2D<float2> motion_vectors : register(u0);
Texture2D<float2> mask_input : register(t1); // x reactive, y transparency & composition
RWTexture2D<float> reactive : register(u1);
RWTexture2D<float> transparency : register(u2);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const uint2 size = uint2(constants.render_size);
   if (any(id.xy >= size))
      return;
   if (constants.reactive_enabled != 0.0)
   {
      const float2 mask = mask_input.Load(int3(id.xy, 0));
      WriteFsrMasks(reactive, transparency, id.xy, mask, constants.reactive_scale, constants.reactive_threshold);
      // KEX's water is additive (ONE / ONE over the canal floor), so it writes no transparency & composition: its reactivity under the
      // threshold goes there instead, else FSR keeps the floor's history under its animated pattern (smearing)
      const float reactivity = mask.x * constants.reactive_scale;
      if (reactivity < constants.reactive_threshold)
      {
         transparency[id.xy] = max(mask.y, reactivity);
      }
   }
   if (IsObjectMotion(motion_vectors[id.xy]))
      return;
   WriteCameraMotion(motion_vectors, id.xy, size, constants.reprojection, constants.jitter_ndc, depth.Load(int3(id.xy, 0)));
}
