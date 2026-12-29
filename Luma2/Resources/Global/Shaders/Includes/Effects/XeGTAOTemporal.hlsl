// An AO history for XeGTAO and GT-VBAO ("temporal_pass_cs"), run between the main pass and the denoise when the noise changes per frame
// under DLSS/FSR. Intel's XeGTAO leaves the temporal part to the TAA, but DLSS/FSR keep much of the AO's noise in the lit scene as detail.
// The previous frame's AO is reprojected with the upscaler's motion vectors. Pixels that still hold the fill's "MOTION_VECTOR_MARKER"
// (the game's AO can run before its motion vector fill) use the camera's motion instead. Each bilinear tap is rejected if its depth isn't
// the one the previous frame should see there, and the result is clamped to this frame's 3x3 range, because motion vectors miss the AO
// that a moving occluder casts on a still surface.
//
// Include this after "XeGTAO.hlsl" (or "GTVBAO.hlsl"). The game defines "XeGTAO_ScreenSpaceToViewSpaceDepth" for the depth it binds at
// t3 (the prefilter's tex0), and "XE_GTAO_TEMPORAL_DEVICE_DEPTH" when that depth isn't the device depth (z/w) of "ReprojectionRT".
// The depth and motion vectors are loaded at "XE_GTAO_DEPTH_LOAD_COORD", like the prefilter's depth.
// A game whose motion vectors cover every pixel (no marker) and whose own camera constants give a pixel's previous view Z defines
// "XE_GTAO_TEMPORAL_PREVIOUS_VIEW_Z(pixel, size, view_z)"; "ReprojectionRT" and "JitterNDCRT" then go unused. Motion vectors in pixels
// rather than UV define "XE_GTAO_TEMPORAL_MOTION_TO_PIXELS(motion, size)" as "(motion)".
// A game that reprojects on its own defines "XE_GTAO_TEMPORAL_REPROJECT(pixel, size, view_z, motion, previous_pixel, expected_z)", which
// sets the last two (float2 and float): the position in the previous frame, in pixels with texel centers on integers, and the view Z
// there. "motion" is t2's texel as is, and the rest of the above goes unused.
// "XE_GTAO_TEMPORAL_PREVIOUS_SIZE(size)" is the previous frame's, where it can be another one.
// With "XE_GTAO_TEMPORAL_HISTORY_WEIGHT" too, this has no constant buffer.
// "XE_GTAO_TEMPORAL_CB_REGISTER" moves the constant buffer away from a game's own (C++: Effects::XeGTAO::TemporalConstants).
// "XE_GTAO_TEMPORAL_MIN_COVERAGE" (e.g. 0.25) is the simpler resolve: the history as soon as its taps cover that much of the pixel,
// otherwise this frame's AO as is, without the edge-aware average.
// "XE_GTAO_TEMPORAL_COUNT" is the resolve for a main pass of 2 or 3 slices: each pixel counts the frames that its history has, up to what the
// history weight stands for, so a new area converges as fast as its samples allow, and the history is held to the mean and deviation of the
// neighbors instead of their range. The history textures then are RG16_UINT. A history weight of 0 restarts it whatever they hold.

#ifndef LUMA_XE_GTAO_TEMPORAL_HLSL
#define LUMA_XE_GTAO_TEMPORAL_HLSL

#if !defined(XE_GTAO_TEMPORAL_REPROJECT) && !defined(XE_GTAO_TEMPORAL_PREVIOUS_VIEW_Z)
#include "Includes/Effects/MotionVectorFill.hlsl"
#endif

#ifndef XE_GTAO_TEMPORAL_DEVICE_DEPTH
#define XE_GTAO_TEMPORAL_DEVICE_DEPTH(depth) (depth)
#endif
#ifndef XE_GTAO_TEMPORAL_MOTION_TO_PIXELS
#define XE_GTAO_TEMPORAL_MOTION_TO_PIXELS(motion, size) ((motion) * (size))
#endif

#ifndef XE_GTAO_TEMPORAL_PREVIOUS_SIZE
#define XE_GTAO_TEMPORAL_PREVIOUS_SIZE(size) (size)
#endif

#ifndef XE_GTAO_TEMPORAL_CB_REGISTER
#define XE_GTAO_TEMPORAL_CB_REGISTER b10
#endif

#ifdef XE_GTAO_TEMPORAL_HISTORY_WEIGHT
#define HistoryWeightRT XE_GTAO_TEMPORAL_HISTORY_WEIGHT
#else
cbuffer LumaGTAOTemporal : register(XE_GTAO_TEMPORAL_CB_REGISTER)
{
   row_major float4x4 ReprojectionRT; // Current clip space to the previous frame's (column vectors)
   float2 JitterNDCRT; // This frame's projection jitter, in the depth and not in the motion vectors
   float HistoryWeightRT; // 0 restarts the history
   float TemporalPaddingRT;
}
#endif

static const float kXeGTAO_HistoryDepthTolerance = 0.03; // Relative view Z mismatch rejecting a history tap

#if XE_GTAO_TEMPORAL_COUNT
Texture2D<uint2> history : register(t1); // The previous frame's (11 bits of AO and 5 of its count, view Z as float16)
#else
Texture2D<float2> history : register(t1); // The previous frame's (AO, view Z)
#endif
Texture2D<float2> motion_vectors : register(t2); // Previous minus current, UV of the scene viewport, unjittered
Texture2D<float> scene_device_depth : register(t3); // tex0 of the prefilter
#if XE_GTAO_TEMPORAL_COUNT
RWTexture2D<uint2> history_output : register(u1);

#ifndef XE_GTAO_TEMPORAL_WINDOW
#define XE_GTAO_TEMPORAL_WINDOW 1 // Neighbors to each side for the mean and deviation
#endif
#ifndef XE_GTAO_TEMPORAL_DEVIATIONS
#define XE_GTAO_TEMPORAL_DEVIATIONS 1.0
#endif
#ifndef XE_GTAO_TEMPORAL_DISTRUST
#define XE_GTAO_TEMPORAL_DISTRUST 4.0 // How much of its count a history loses per deviation that it was out of bounds
#endif

// (AO, view Z, count)
float3 LoadHistory(int2 pixel)
{
   const uint2 packed = history.Load(int3(pixel, 0));
   return float3((packed.x >> 5) / 2047.0, f16tof32(packed.y), packed.x & 31u);
}

uint2 PackHistory(float ao, float view_z, float count)
{
   return uint2((uint(saturate(ao) * 2047.0 + 0.5) << 5) | uint(clamp(count, 0.0, 31.0) + 0.5), f32tof16(view_z));
}
#else
RWTexture2D<float2> history_output : register(u1);

float3 LoadHistory(int2 pixel)
{
   return float3(history.Load(int3(pixel, 0)), 0.0);
}
#endif

[numthreads(XE_GTAO_NUMTHREADS_X, XE_GTAO_NUMTHREADS_Y, 1)] void temporal_pass_cs(uint2 dtid : SV_DispatchThreadID) {
   // tex0 = the main pass's AO term (.x) and packed edges (.y); ao_term_and_edges = the same for the denoise
   {
      XE_GTAO_CS_PROLOGUE // Scoped: it declares its own "size"
   }
   const uint2 size = uint2(round(1.0 / VIEWPORT_PIXEL_SIZE));
   if (any(dtid >= size))
      return;
   const float2 current = tex0.Load(int3(dtid, 0)).xy;
   const float source_depth = scene_device_depth.Load(int3(XE_GTAO_DEPTH_LOAD_COORD(dtid), 0));
   const float view_z = XeGTAO_ScreenSpaceToViewSpaceDepth(source_depth);
   float2 motion = motion_vectors.Load(int3(XE_GTAO_DEPTH_LOAD_COORD(dtid), 0));
#ifdef XE_GTAO_TEMPORAL_REPROJECT
   float2 previous_pixel;
   float expected_z;
   XE_GTAO_TEMPORAL_REPROJECT(dtid, size, view_z, motion, previous_pixel, expected_z);
#else
#ifdef XE_GTAO_TEMPORAL_PREVIOUS_VIEW_Z
   const float expected_z = XE_GTAO_TEMPORAL_PREVIOUS_VIEW_Z(dtid, size, view_z);
#else
   const float device_depth = XE_GTAO_TEMPORAL_DEVICE_DEPTH(source_depth);
   // Fed (NDC, depth, 1), the clip space w of the reprojection is the previous view Z over the current one
   const float4 current_clip = float4((dtid + 0.5) * VIEWPORT_PIXEL_SIZE * float2(2.0, -2.0) + float2(-1.0, 1.0) - JitterNDCRT, device_depth, 1.0);
   const float4 previous_clip = mul(ReprojectionRT, current_clip);
   const float expected_z = view_z * previous_clip.w;
   if (!IsObjectMotion(motion))
   {
      motion = CameraMotion(dtid, size, ReprojectionRT, JitterNDCRT, device_depth);
   }
#endif

   const float2 previous_pixel = (dtid + 0.5) + XE_GTAO_TEMPORAL_MOTION_TO_PIXELS(motion, size) - 0.5;
#endif

   const int2 base = int2(floor(previous_pixel));
   const float2 f = previous_pixel - base;
   float history_ao = 0.0;
   float weight_sum = 0.0;
   float history_count = 0.0;
   [unroll] for (uint i = 0; i < 4; i++)
   {
      const int2 tap = base + int2(i & 1, i >> 1);
      const float2 bilinear = float2(((i & 1) ? f.x : (1.0 - f.x)), ((i >> 1) ? f.y : (1.0 - f.y)));
      const float3 previous = LoadHistory(tap);
      const bool inside = all(tap >= 0) && all(tap < int2(XE_GTAO_TEMPORAL_PREVIOUS_SIZE(size)));
      const float weight = ((inside && abs(previous.y - expected_z) <= kXeGTAO_HistoryDepthTolerance * expected_z) ? (bilinear.x * bilinear.y) : 0.0);
      history_ao += previous.x * weight;
      weight_sum += weight;
      history_count += previous.z * weight;
   }

#if XE_GTAO_TEMPORAL_COUNT
   float sum = 0.0, squares = 0.0, total = 0.0;
   [unroll] for (int y = -XE_GTAO_TEMPORAL_WINDOW; y <= XE_GTAO_TEMPORAL_WINDOW; y++)
   {
      [unroll] for (int x = -XE_GTAO_TEMPORAL_WINDOW; x <= XE_GTAO_TEMPORAL_WINDOW; x++)
      {
         const float neighbor = tex0.Load(int3(clamp(int2(dtid) + int2(x, y), 0, int2(size) - 1), 0)).x;
         sum += neighbor;
         squares += neighbor * neighbor;
         total += 1.0;
      }
   }
   const float mean = sum / total;
   const float bound = XE_GTAO_TEMPORAL_DEVIATIONS * sqrt(max(squares / total - mean * mean, 0.0)) + 1.0 / 255.0;
   const float found = history_ao / max(weight_sum, 1e-6);
   const float kept = clamp(found, mean - bound, mean + bound);
   const float limit = HistoryWeightRT / (1.0 - HistoryWeightRT);
   // Taps that hold another surface leave a sample of less
   float count = weight_sum > 0.01 ? min(history_count / weight_sum, limit) * saturate(weight_sum * 2.0) : 0.0;
   count /= 1.0 + XE_GTAO_TEMPORAL_DISTRUST * abs(found - kept) / bound;
   const float ao = lerp(current.x, kept, count / (count + 1.0));
   ao_term_and_edges[dtid] = float2(ao, current.y);
   history_output[dtid] = PackHistory(ao, view_z, count + 1.0);
#else
#ifdef XE_GTAO_TEMPORAL_MIN_COVERAGE
   // A restart (weight 0) skips the history entirely: a never written one may hold anything
   float ao = current.x;
   if (weight_sum > XE_GTAO_TEMPORAL_MIN_COVERAGE && HistoryWeightRT > 0.0)
   {
      float neighborhood_min = current.x, neighborhood_max = current.x;
      [unroll] for (int y = -1; y <= 1; y++)
      {
         [unroll] for (int x = -1; x <= 1; x++)
         {
            const float neighbor = tex0.Load(int3(clamp(int2(dtid) + int2(x, y), 0, int2(size) - 1), 0)).x;
            neighborhood_min = min(neighborhood_min, neighbor);
            neighborhood_max = max(neighborhood_max, neighbor);
         }
      }
      ao = lerp(current.x, clamp(history_ao / weight_sum, neighborhood_min, neighborhood_max), HistoryWeightRT);
   }
#else
   // The 3x3 range clamps the history. Where the history covers the pixel only in part (rejected taps: thin geometry under the jitter,
   // a disocclusion), the edge-aware cross average (the center and its 4 neighbors on the same surface, from XeGTAO's packed edges)
   // stands in for the missing share, so those pixels don't show one frame's raw noise.
   const float4 edges_lrtb = XeGTAO_UnpackEdges(current.y);
   float neighborhood_min = current.x, neighborhood_max = current.x;
   float cross_sum = current.x, cross_weight = 1.0;
   [unroll] for (int y = -1; y <= 1; y++)
   {
      [unroll] for (int x = -1; x <= 1; x++)
      {
         if (x == 0 && y == 0)
            continue;
         const float neighbor = tex0.Load(int3(clamp(int2(dtid) + int2(x, y), 0, int2(size) - 1), 0)).x;
         neighborhood_min = min(neighborhood_min, neighbor);
         neighborhood_max = max(neighborhood_max, neighbor);
         const float edge = (y == 0) ? ((x < 0) ? edges_lrtb.x : edges_lrtb.y) : ((x == 0) ? ((y < 0) ? edges_lrtb.z : edges_lrtb.w) : 0.0);
         cross_sum += neighbor * edge;
         cross_weight += edge;
      }
   }
   // The bilinear weights sum to 1 when every tap holds this surface
   const float coverage = saturate(weight_sum);
   const float fresh = lerp(cross_sum / cross_weight, current.x, coverage);
   const float ao = ((weight_sum > 0.0) ? lerp(fresh, clamp(history_ao / weight_sum, neighborhood_min, neighborhood_max), HistoryWeightRT * coverage) : fresh);
#endif
   ao_term_and_edges[dtid] = float2(ao, current.y);
   history_output[dtid] = float2(ao, view_z);
#endif
}

#endif // LUMA_XE_GTAO_TEMPORAL_HLSL
