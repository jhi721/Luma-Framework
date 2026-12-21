// Writes camera motion to the motion vector pixels no patched draw wrote. These still hold the marker the scene started with (the largest
// float16).
// The scene depth (D24S8, not reversed, copied by main.cpp into an R24G8 texture) is reprojected from the current frame's camera to the
// previous one's (MatViewProj in globalParam, transposed to column vectors in main.cpp).
// If enabled, this also makes the masks for FSR and Luma TAA from what the blended scene draws wrote (see
// "../Includes/MotionVectorFill.hlsl").
#include "../Includes/MotionVectorFill.hlsl"
#include "Includes/GameCBuffers.hlsl"

cbuffer MotionVectorFill : register(b0)
{
   CB::MotionVectorFillConstants constants;
};

Texture2D<float> depth : register(t0); // R24_UNORM_X8_TYPELESS view of the scene depth copy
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
      WriteFsrMasks(reactive, transparency, id.xy, mask_input.Load(int3(id.xy, 0)), constants.reactive_scale, constants.reactive_threshold);
   }
   if (IsObjectMotion(motion_vectors[id.xy]))
      return;
   WriteCameraMotion(motion_vectors, id.xy, size, constants.reprojection, constants.jitter_ndc, depth.Load(int3(id.xy, 0)));
}
