// Matches Effects::XeGTAO::Constants. The projection operates on pixel-center UVs.
cbuffer LumaXeGTAO : register(b0)
{
   float2 PixelSize;
   float2 ViewMul;
   float2 ViewAdd;
   float2 ClipPlanes;
   float Radius;
   float RadiusScale;
   float Falloff;
   float FinalValuePowerRT;
   float BlurBeta;
   float Distribution;
   float ThinCompensation;
   uint NoiseIndexRT;
   uint LinearDepth;
   uint ReversedDepth;
   float SliceCount;
   float Thickness;
   float NearRadiusDepth;
   float NearRadius;
   float HistoryDeviations;
   float Padding;
#if XE_GTAO_TEMPORAL // Effects::XeGTAO::TemporalPassConstants
   float4 ViewToPrevious[3]; // Rows
   float2 PreviousViewMul;
   float HistoryWeight;
   uint HasMotion;
   float2 PreviousScale; // The last frame's size / this one's
   float2 TemporalPadding;
#endif
}

// Not read by the history's pass, which has its own textures there
Texture2D<float4> ViewNormals : register(t1);
Texture2D<uint> Hilbert : register(t2);

float3 XeGTAO_LoadViewspaceNormal(uint2 pixel)
{
   return ViewNormals.Load(int3(pixel, 0)).xyz;
}

float XeGTAO_ScreenSpaceToViewSpaceDepth(float z)
{
   // Interpolate reciprocal depth from the far end to preserve precision with reversed Z.
   return LinearDepth ? max(z, 1e-6) : rcp(lerp(rcp(ClipPlanes.y), rcp(ClipPlanes.x), ReversedDepth ? z : 1.0 - z));
}

#define VIEWPORT_PIXEL_SIZE PixelSize
#define NDC_TO_VIEW_MUL ViewMul
#define NDC_TO_VIEW_ADD ViewAdd
#define EFFECT_RADIUS Radius
#define RADIUS_MULTIPLIER RadiusScale
#define EFFECT_FALLOFF_RANGE Falloff
#define DENOISE_BLUR_BETA BlurBeta
#define SAMPLE_DISTRIBUTION_POWER Distribution
#define THIN_OCCLUDER_COMPENSATION ThinCompensation
#define GTVBAO_THICKNESS(effectRadius) (Thickness * (effectRadius))
#define XE_GTAO_EFFECT_RADIUS(viewspaceZ) ((viewspaceZ) < NearRadiusDepth ? NearRadius * RadiusScale : XeGTAO_EffectRadius())
#define XE_GTAO_IGNORE_SAMPLE(sampleZ, viewspaceZ) ((sampleZ) < NearRadiusDepth && (viewspaceZ) >= NearRadiusDepth)
#define RadiusOverrideRT 0.0
#define DebugViewRT 0.0
#define SLICE_COUNT SliceCount
#define GTVBAO_SLICE_COUNT SliceCount
#ifndef GTVBAO_STEP_COUNT
#define GTVBAO_STEP_COUNT 8.0
#endif
#define XE_GTAO_GENERATE_NORMALS (!INPUT_NORMALS)
#define XE_GTAO_HILBERT_LUT Hilbert
#define XE_GTAO_FINAL_OUTPUT_TYPE float
#define XE_GTAO_ENCODE_FINAL(v) (v)
// Clamp the last partial tile before reducing the 2x2 blocks into the next mip.
#define XE_GTAO_DEPTH_LOAD_COORD(p) min((p), uint2(round(rcp(PixelSize))) - 1u)
#include "Includes/Effects/GTVBAO.hlsl"

#if XE_GTAO_TEMPORAL
void ReprojectOcclusion(uint2 pixel, float2 size, float viewZ, float2 motion, out float2 previousPixel, out float expectedZ);
#define XE_GTAO_TEMPORAL_REPROJECT ReprojectOcclusion
#define XE_GTAO_TEMPORAL_HISTORY_WEIGHT HistoryWeight
#define XE_GTAO_TEMPORAL_PREVIOUS_SIZE(size) uint2(round((size) * PreviousScale))
#ifndef XE_GTAO_TEMPORAL_COUNT
#define XE_GTAO_TEMPORAL_COUNT 1
#endif
#ifndef XE_GTAO_TEMPORAL_DEVIATIONS
#define XE_GTAO_TEMPORAL_DEVIATIONS HistoryDeviations
#endif
#include "Includes/Effects/MotionVectorFill.hlsl"
#include "Includes/Effects/XeGTAOTemporal.hlsl"

// What moves on its own is where its motion vector says, but nothing tells how near it was: what is found there, if it's close to what the camera
// alone makes of it. A first person model stays where it is on the screen without a vector.
void ReprojectOcclusion(uint2 pixel, float2 size, float viewZ, float2 motion, out float2 previousPixel, out float expectedZ)
{
   const float2 uv = (pixel + 0.5) * PixelSize;
   const float4 position = float4((ViewMul * uv + ViewAdd) * viewZ, viewZ, 1.0);
   const float3 previous = float3(dot(ViewToPrevious[0], position), dot(ViewToPrevious[1], position), dot(ViewToPrevious[2], position));
   const bool isNear = viewZ < NearRadiusDepth;
   const bool moves = HasMotion && IsObjectMotion(motion);
   if (!moves)
   {
      // From where both views have their center, which leaves the jitter out as motion vectors do. Following it would interpolate the history anew
      // in every frame, and blur it with a still camera. Behind the previous camera: outside, which has no history.
      motion = isNear ? 0.0 : (previous.z > 0.0 ? previous.xy / previous.z / PreviousViewMul - (uv + ViewAdd / ViewMul) : 2.0);
   }
   previousPixel = (pixel + 0.5 + motion * size) * PreviousScale - 0.5;
   expectedZ = isNear ? viewZ : previous.z;
   if (moves || isNear)
   {
      const float foundZ = LoadHistory(clamp(round(previousPixel), 0.0, XE_GTAO_TEMPORAL_PREVIOUS_SIZE(size) - 1.0)).y;
      expectedZ = clamp(foundZ, expectedZ * 0.9, expectedZ * 1.1);
   }
}
#endif

// Zero denoise passes still need to undo the working texture's visibility scale.
RWTexture2D<float> Resolved : register(u0);
[numthreads(8, 8, 1)] void resolve_cs(uint2 pixel : SV_DispatchThreadID) {
   Resolved[pixel] = saturate(tex0.Load(int3(pixel, 0)).x * XE_GTAO_OCCLUSION_TERM_SCALE);
}
