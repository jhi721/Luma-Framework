// Complete motion vectors for SMAA T2x (and the upscalers): the camera motion of the scene depth, the game's object motion vectors
// where they exist. Runs at the TAA resolve 0xBC8A0BAF (main.cpp "FillMotionVectors") with its $Globals (PS cb0) bound at CS b0.
// Output: previous minus current, UV space, y down (Luma's convention), at the scene's size. For the upscalers also the device depth
// (u1), and while FSR or Luma TAA runs their masks from what the particles wrote (t2 -> u2, u3); their slots are null otherwise
// (writes dropped, reads 0).

#include "../Includes/MotionVectorFill.hlsl"
#include "Includes/Common.hlsl"
// After "Common.hlsl" (LumaData)
#include "Includes/ResolveGlobals.hlsl"

// 0 full (object motion vectors, the camera elsewhere), 1 the camera everywhere, 2 object motion vectors only, 3 none
#define MVModeRT LumaData.CustomData1
// The masks' scale and threshold, two halves
#define ReactiveScaleRT     f16tof32(LumaData.CustomData2 & 0xFFFF)
#define ReactiveThresholdRT f16tof32(LumaData.CustomData2 >> 16)

Texture2D<float> scene_depth : register(t0);            // R24 scene depth, forward Z
Texture2D<float2> object_motion_vectors : register(t1); // Current minus previous UV with y negated where x < 1, else the (1, 1) sentinel
Texture2D<float2> draws_mask : register(t2);            // The particles' (main.cpp "DrawWithReactiveMask"): x reactivity, y transparency & composition
RWTexture2D<float2> motion_vectors : register(u0);
RWTexture2D<float> device_depth : register(u1); // R32F copy of the scene depth (FSR and XeSS can't read the R24G8 typeless one)
RWTexture2D<float> reactive : register(u2);     // FSR's and Luma TAA's (R8)
RWTexture2D<float> transparency : register(u3); // FSR's transparency & composition (R8)

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   uint2 size;
   motion_vectors.GetDimensions(size.x, size.y);
   if (any(id.xy >= size))
      return;

   const float depth = scene_depth.Load(int3(id.xy, 0));
   device_depth[id.xy] = depth;
   WriteFsrMasks(reactive, transparency, id.xy, draws_mask.Load(int3(id.xy, 0)), ReactiveScaleRT, ReactiveThresholdRT);

   const float2 object_motion = object_motion_vectors.Load(int3(id.xy, 0));
   const bool object_pixel = object_motion.x < 1.0;
   float2 motion = 0.0;
   if (MVModeRT == 1 || (MVModeRT == 0 && !object_pixel))
   {
      // The post-divide delta folds into the matrix: x / w + d = (x + d * w) / w
      const float4x4 translate = float4x4(1.0, 0.0, 0.0, camera_delta.x, 0.0, 1.0, 0.0, camera_delta.y, 0.0, 0.0, 1.0, camera_delta.z, 0.0, 0.0, 0.0, 1.0);
      const float4x4 reprojection = mul(mul(previous_view_clip, translate), inverse_view_clip);
      const float2 ndc = (id.xy + 0.5) / size * float2(2.0, -2.0) + float2(-1.0, 1.0) - JitterRT;
      // None for a point the previous camera can't project (w <= 0, NaN)
      const bool in_front = dot(reprojection[3], float4(ndc, depth, 1.0)) > 0.0;
      motion = in_front ? CameraMotion(id.xy, size, reprojection, JitterRT, depth) : 0.0;
   }
   else if (object_pixel && MVModeRT != 3)
   {
      motion = float2(-object_motion.x, object_motion.y);
   }
   motion_vectors[id.xy] = IsObjectMotion(motion) ? motion : 0.0;
}
