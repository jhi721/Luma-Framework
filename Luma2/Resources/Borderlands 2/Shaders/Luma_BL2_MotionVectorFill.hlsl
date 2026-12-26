// The upscalers' inputs from the view depth in the scene's alpha: the device depth, which isn't reversed, the camera's motion where no draw wrote its
// own, and with WRITE_MASKS the reactive masks. DXVK draws upside down in Vulkan's clip space, so it is D3D's here.

#include "Includes/Effects/MotionVectorFill.hlsl"
#include "Includes/GameCBuffers.hlsl"
#include "Includes/SceneDepth.hlsl"

cbuffer MotionVectorFill : register(b0)
{
   CB::MotionVectorFillConstants fill;
};

Texture2D<float4> scene : register(t0);
RWTexture2D<float2> motion_vectors : register(u0);
RWTexture2D<float> device_depth : register(u1);
#if WRITE_MASKS
Texture2D<float2> mask_draws : register(t1); // x reactive, y transparency & composition
RWTexture2D<float> reactive : register(u2);
RWTexture2D<float> transparency : register(u3);
#endif

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   uint2 size;
   motion_vectors.GetDimensions(size.x, size.y);
   if (any(id.xy >= size))
      return;
#if WRITE_MASKS
   WriteFsrMasks(reactive, transparency, id.xy, mask_draws.Load(int3(id.xy, 0)), fill.reactive_scale, fill.reactive_threshold);
#endif
   // max() also drops a NaN; a cleared (0) alpha lands on the near plane
   const float depth = saturate(fill.depth_from_view.x + fill.depth_from_view.y / max(DecodeSceneDepth(scene.Load(int3(id.xy, 0)).a), 1e-4));
   device_depth[id.xy] = depth;
   if (IsObjectMotion(motion_vectors[id.xy]))
      return;
   WriteCameraMotion(motion_vectors, id.xy, size, float4x4(fill.reprojection[0], fill.reprojection[1], fill.reprojection[2], fill.reprojection[3]), fill.jitter_ndc, depth);
}
