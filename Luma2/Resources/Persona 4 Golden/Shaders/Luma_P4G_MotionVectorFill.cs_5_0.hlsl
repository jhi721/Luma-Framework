// Writes camera motion to the motion vector pixels no patched draw wrote. These still hold the marker the scene started with (the largest
// float16).
// The scene depth (D24S8, not reversed, copied by Main.cpp into an R24G8 texture) is reprojected from the current frame's camera to the
// previous one's (MatViewProj in globalParam, transposed to column vectors in Main.cpp).
// If enabled, this also makes the masks for FSR and Luma TAA from what the blended scene draws wrote (see
// "Includes/Effects/MotionVectorFill.hlsl"). The upscalers and frame generation read the depth from an R32F copy, as not all of them take
// D24S8.

// clang-format off
#include "Includes/GameCBuffers.hlsl"
#include "Includes/Effects/MotionVectorFill.hlsl"
// clang-format on

cbuffer MotionVectorFill : register(b0)
{
   CB::MotionVectorFillConstants constants;
};

Texture2D<float> depth : register(t0); // R24_UNORM_X8_TYPELESS view of the scene depth copy
RWTexture2D<float2> motion_vectors : register(u0);
Texture2D<float2> mask_input : register(t1); // x reactive, y transparency & composition
RWTexture2D<float> reactive : register(u1);
RWTexture2D<float> transparency : register(u2);
RWTexture2D<float> device_depth : register(u3);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const uint2 size = uint2(constants.render_size);
   if (any(id.xy >= size))
      return;
   const float scene_depth = depth.Load(int3(id.xy, 0));
   device_depth[id.xy] = scene_depth;
   if (constants.reactive_enabled != 0.0)
   {
      WriteFsrMasks(reactive, transparency, id.xy, mask_input.Load(int3(id.xy, 0)), constants.reactive_scale, constants.reactive_threshold);
   }
   if (IsObjectMotion(motion_vectors[id.xy]))
      return;
   const float4x4 reprojection = float4x4(constants.reprojection[0], constants.reprojection[1], constants.reprojection[2], constants.reprojection[3]);
   WriteCameraMotion(motion_vectors, id.xy, size, reprojection, constants.jitter_ndc, scene_depth);
}
