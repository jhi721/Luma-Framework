// Converts the game's TAA inputs into what the SR (DLSS/FSR/XeSS/Luma TAA) implementations expect, and writes SMAA T2x's motion vectors.
// Runs inside the TAA dispatch, so the game's TAA_PARAMS (cb10) and its depth (t1) and motion vectors (t3) SRVs are still bound.

#include "../Includes/MotionVectorFill.hlsl" // WriteFsrMasks
#include "Includes/Common.hlsl"

// FSR's and Luma TAA's masks (main.cpp "DrawWithReactiveMask"), from the LumaData custom data set by main.cpp
#define WriteMasksRT        LumaData.CustomData1 // Not 0: the masks are written
#define ReactiveScaleRT     LumaData.CustomData3 // main.cpp "g_sr_reactive_scale"
#define ReactiveThresholdRT LumaData.CustomData4 // main.cpp "g_sr_reactive_threshold"
// The MVs written (main.cpp "g_sr_mv_mode", development builds, 0 otherwise): 0 the game's (object MVs, the camera elsewhere), 1 the
// camera everywhere, 2 object MVs only, 3 none
#define MVModeRT LumaData.CustomData2

// taa CS cb10 (TAA_PARAMS): matReprojection rows take (uv, device depth, 1) to the previous frame's clip position
cbuffer TAA_PARAMS : register(b10)
{
   float4 matReprojection[4];
   uint2 screenSize;
   float2 texelSize;
}

Texture2D<float> Depth : register(t1);                 // D24S8, standard depth (far = 1)
Texture2D<float2> EncodedMotionVectors : register(t3); // G-buffer RT3: saturate((current - previous pixels + 127) / 255), (0, 0) = no object motion
Texture2D<float2> MaskInput : register(t5);            // What the blended draws wrote: x reactive, y transparency & composition (max blended)

RWTexture2D<float2> OutMotionVectors : register(u0); // previous - current, in pixels, y down
RWTexture2D<float> OutDepth : register(u1);          // FSR only (no 24 bit depth format): null for DLSS, which reads Depth itself
RWTexture2D<float> OutReactive : register(u2);       // With WriteMasksRT
RWTexture2D<float> OutTransparency : register(u3);   // With WriteMasksRT

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   if (any(id.xy >= screenSize))
      return;

   const float depth = Depth.Load(int3(id.xy, 0));
   const float2 encoded = EncodedMotionVectors.Load(int3(id.xy, 0));
   const bool object_motion = any(encoded != 0.0);
   float2 motion = 0.0; // current - previous, in pixels
   // Surfaces without object motion vectors (most of the static world) are reprojected with the camera, like the game's TAA does
   if (MVModeRT == 1 || (MVModeRT == 0 && !object_motion))
   {
      const float2 uv = (id.xy + 0.5) * texelSize;
      const float4 position = float4(uv, depth, 1.0);
      const float3 previous_clip = float3(dot(matReprojection[0], position), dot(matReprojection[1], position), dot(matReprojection[3], position));
      const float2 previous_uv = float2(previous_clip.x / previous_clip.z * 0.5 + 0.5, 0.5 - previous_clip.y / previous_clip.z * 0.5);
      // None for a point the previous camera can't project (w <= 0, NaN)
      motion = previous_clip.z > 0.0 ? (uv - previous_uv) * screenSize : 0.0;
   }
   else if (object_motion && MVModeRT != 3)
   {
      motion = encoded * 255.0 - 127.0;
   }
   // A w near 0 overflows the R16G16_FLOAT target to +-Inf, which DLSS spreads through its history (black filling the screen)
   OutMotionVectors[id.xy] = all(abs(motion) < 65504.0) ? -motion : 0.0;
   OutDepth[id.xy] = depth;
   if (WriteMasksRT != 0)
   {
      WriteFsrMasks(OutReactive, OutTransparency, id.xy, MaskInput.Load(int3(id.xy, 0)), ReactiveScaleRT, ReactiveThresholdRT);
   }
}
