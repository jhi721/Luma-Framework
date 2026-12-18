// The upscaler's motion vectors (previous minus current, UV space) and device depth. Per pixel, the first that applies: the float motion a
// patched G-buffer shader wrote (t2, cleared to 65504 = none), as is, if the packed value agrees with it (an unpatched shader drawn over it
// leaves it stale); the game's packed motion vectors (G-buffer 4); the camera's motion from depth. Pixels nothing wrote (sky, clouds,
// water) get the camera's motion. So do packed ones within the packing's rounding of it: the packed steps are 1/12288 x 1/7168 of the
// screen, up to a tenth of a pixel of error at 1440p.
// Then the draws without motion vectors in the G-buffer (glass, sky, sea) composite over that opaque motion (t3, cleared to (0, 0, 0, 1)): xy
// their motion and z their requests for the camera's motion, each weighed by its alpha, w the opaque motion's remaining weight.
// With FSR, Luma TAA or XeSS also their masks, from what the blended draws without motion vectors wrote (t4 -> u2, u3); their views are null
// otherwise (reads 0, writes dropped).

#include "../Includes/MotionVectorFill.hlsl"

// main.cpp "g_sr_reactive_scale" and "g_sr_reactive_threshold"
cbuffer Reactive : register(b0)
{
   float reactive_scale;
   float reactive_threshold;
}

#ifndef DEPTH_MULTISAMPLED
#define DEPTH_MULTISAMPLED 0
#endif

// The game's camera buffer, as "ps_taa" reads it: without the jitter in its matrices. Rows, for column vectors.
cbuffer Camera : register(b12)
{
   float4 projection[4];
   float4 view[4];
   float4 view_projection[4];
   float4 unused[12];
   float4 previous_view_projection[4];
   float4 clip_to_screen;
   float4 render_target_size;
   float4 camera_location;
}

Texture2D<float3> packed_motion_vectors : register(t0);
#if DEPTH_MULTISAMPLED
Texture2DMS<float> scene_depth : register(t1);
#else
Texture2D<float> scene_depth : register(t1);
#endif
Texture2D<float2> float_motion_vectors : register(t2);
Texture2D<float4> blended_motion_vectors : register(t3);
Texture2D<float2> draws_mask : register(t4); // main.cpp "DrawWithReactiveMask": x reactivity, y transparency & composition
RWTexture2D<float2> motion_vectors : register(u0);
RWTexture2D<float> device_depth : register(u1);
RWTexture2D<float> reactive : register(u2);     // FSR's, Luma TAA's and XeSS's (R8)
RWTexture2D<float> transparency : register(u3); // FSR's transparency & composition (R8)

static const float2 MOTION_STEP = 1.0 / float2(12288.0, 7168.0);
// Half a step of rounding and some margin
static const float2 ROUNDING = 0.55 * MOTION_STEP;

// The 11 bits of a R11G11B10 channel: 9 of magnitude, then the sign, then "positive". A written one is never 0 (a zero carries a sign).
uint2 GetMotionBits(float2 value)
{
   const uint2 bits = asuint(value);
   return bits == 0 ? 0 : (((bits >> 23) - 112) << 6) | ((bits >> 17) & 63);
}

// The camera's motion of the point at "depth". Relative to the camera, so the world's translation cancels out before it costs precision. The
// sky (depth 0, the far plane) only turns: it's at infinity, not 1600 m away.
float2 GetCameraMotion(float2 ndc, float depth)
{
   // From clip = projection * view position, times "projection[3].z * depth - projection[2].z"
   const float view_z = projection[2].w;
   const float clip_w = projection[3].z * view_z;
   const float2 view_xy = (ndc * clip_w - float2(projection[0].z, projection[1].z) * view_z) / float2(projection[0].x, projection[1].y);
   const float scale = projection[3].z * depth - projection[2].z;
   // The scale's sign goes: "clip_w" is positive in front of the camera
   const float facing = clip_w < 0.0 ? -1.0 : 1.0;
   const float3 offset = (view_xy.x * view[0].xyz + view_xy.y * view[1].xyz + view_z * view[2].xyz) * facing;
   // The camera's own travel. The current matrix gives 0 but for its rounding (the world's coordinates are large), the same as the previous
   // one's while the camera stands still.
   const float4 location = float4(camera_location.xyz, 1.0);
   const float3 travel = float3(dot(previous_view_projection[0], location), dot(previous_view_projection[1], location), dot(previous_view_projection[3], location)) - float3(dot(view_projection[0], location), dot(view_projection[1], location), dot(view_projection[3], location));
   const float3 previous = float3(dot(previous_view_projection[0].xyz, offset), dot(previous_view_projection[1].xyz, offset), dot(previous_view_projection[3].xyz, offset)) + (depth > 0.0 ? travel * (scale * facing) : 0.0);
   // None for a point behind the previous camera (a cut)
   return previous.z > 0.0 ? (previous.xy / previous.z - ndc) * float2(0.5, -0.5) : 0.0;
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   uint2 size;
   motion_vectors.GetDimensions(size.x, size.y);
   if (any(id.xy >= size))
      return;

#if DEPTH_MULTISAMPLED
   const float depth = scene_depth.Load(id.xy, 0);
#else
   const float depth = scene_depth.Load(int3(id.xy, 0));
#endif
   device_depth[id.xy] = depth;
   WriteFsrMasks(reactive, transparency, id.xy, draws_mask.Load(int3(id.xy, 0)), reactive_scale, reactive_threshold);

   const uint2 bits = GetMotionBits(packed_motion_vectors.Load(int3(id.xy, 0)).xy);
   const float2 magnitude = (bits & 511) * MOTION_STEP;
   const float2 object_motion = (bits & 512) != 0 ? -magnitude : magnitude;

   // Agrees per axis: within the rounding, or past a saturated packed value on its side
   const float2 float_motion = float_motion_vectors.Load(int3(id.xy, 0));
   const bool2 agrees = abs(float_motion - object_motion) <= ROUNDING || ((bits & 511) == 511 && ((bits & 512) != 0 ? float_motion <= object_motion : float_motion >= object_motion));
   const float2 ndc = (id.xy + 0.5) / size * float2(2.0, -2.0) + float2(-1.0, 1.0);
   const float2 camera_motion = GetCameraMotion(ndc, depth);
   float2 opaque_motion;
   if (IsObjectMotion(float_motion) && any(bits != 0) && all(agrees))
   {
      opaque_motion = float_motion;
   }
   else
   {
      const bool is_camera = all(bits == 0) || all(abs(object_motion - camera_motion) <= ROUNDING);
      opaque_motion = is_camera ? camera_motion : object_motion;
   }

   // Untouched pixels keep the opaque motion exactly. A product of a 0 weight could still be a NaN.
   const float4 blended = blended_motion_vectors.Load(int3(id.xy, 0));
   motion_vectors[id.xy] = blended.xy + (blended.z != 0.0 ? blended.z * camera_motion : 0.0) + (blended.w != 0.0 ? blended.w * opaque_motion : 0.0);
}
