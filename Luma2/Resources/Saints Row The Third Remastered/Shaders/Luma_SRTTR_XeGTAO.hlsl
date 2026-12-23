// XeGTAO adapted for Saints Row: The Third Remastered: replaces the game's MiniEngine SSAO (ssao_miniengine).
// Forked from "Luma_SR3_XeGTAO.hlsl" (Saints Row: The Third, 2011).
// Source: https://github.com/GameTechDev/XeGTAO
//
// SRTTR specifics (from the ambient PS 0xFD45DCA7 disassembly and its input dumps):
// - Runs right before the ambient draw, on its own inputs: t0 full-res D24 hardware depth (standard Z), t1 full-res
//   r16g16_unorm Lambert azimuthal view-space normals, and its cb10 AMBIENT_PARAMS (rebound PS -> CS b10).
// - The final denoise writes the ambient's t2 (the game's full-res r8_unorm SSAO texture) in place of the vanilla
//   chain, which is skipped. The ambient multiplies its lighting by the value, so it is VISIBILITY (1 = open, as the
//   vanilla chain's unoccluded output measures).
// - Depth and NDC->view use the ambient's own formulas: viewZ = P._43 / (d - P._33),
//   view.xy = (ndc - (P._31, P._32)) * viewZ / (P._11, P._22) (P._31/P._32 carry the TAA jitter, so it is removed).
// - Normals: the G-buffer ones (t1), normal maps included, so fine surface detail (gravel, slats, rivets) is occluded too, which the
//   vanilla (depth-only) SSAO lacks. At EFFECT_RADIUS 0.4 and power 1.4 the live AO readbacks gave 1.13x the vanilla darkening in a
//   close-up and 1.64x in a detailed street; the default power 1.2 (Main.cpp) splits that to ~0.97x and ~1.45x.
// - NoiseIndexRT is the frame index while a temporal AA (TAA, DLAA, FSR, XeSS, Luma TAA) accumulates, 0 (frozen pattern) otherwise,
//   SMAA T2x included (its two frame blend can't average the noise). With the per frame noise an AO history ("temporal_pass_cs")
//   runs between the main pass and the denoise, and XeGTAO denoises once.
// - GT-VBAO ("gtvbao_main_pass_cs", the "GT-VBAO Enable" setting) replaces only the main pass; prefilter, denoise, normals and the
//   depth-scaled radius stay XeGTAO's.

#include "Includes/Common.hlsl"

// --- Game constant buffer: the ambient's AMBIENT_PARAMS (Main.cpp binds its range at CS b10) ---

cbuffer AmbientParams : register(b10)
{
   float4 Projection[4]; // Rows: c0.x P._11, c1.y P._22, c2.xyz P._31 P._32 P._33, c3.z P._43
   float4 ViewInverse[4]; // Rows 0-2 the view axes in world space, row 3 the camera position (before RenderOffset)
   float4 ShadowMatrix[4];
   float4 RenderOffset; // The ambient's world position: view.x * c4 + view.y * c5 + view.z * c6 + c7 + c12 (.xyz)
}

// --- Luma runtime knobs (LumaData custom data set by Main.cpp, tunable live in development and test builds) ---
#define NoiseIndexRT LumaData.CustomData1 // temporal noise index (0 = frozen)
#define DebugViewRT LumaData.CustomData2 // DEVELOPMENT debug view (legend in Includes/Effects/XeGTAO.hlsl)
#define FinalValuePowerRT LumaData.CustomData3 // primary darkness dial
#define RadiusOverrideRT LumaData.CustomData4 // > 0 overrides EFFECT_RADIUS (metres)

// Metres at XE_GTAO_RADIUS_REFERENCE_DEPTH (Intel default 0.5, constant); against the vanilla SSAO see "Normals" above.
// RadiusOverrideRT > 0 wins.
#define EFFECT_RADIUS 0.4

// The vanilla SSAO (MiniEngine) has a screen-space radius (10 px at 1920 wide per hierarchy level), so its world radius grows with
// distance. A constant world radius matched it only at mid range: on the SSAO texture dumps of two scenes it was 1.9-3.2x darker at
// 3-6 m and 0.8-1.3x at 12-25 m. So the radius scales with view depth, pivoting at the scenes' median depth, within limits (Prey's
// heuristic only grows it with distance; here it also shrinks near the camera, as the vanilla one does).
#define XE_GTAO_RADIUS_REFERENCE_DEPTH 8.0 // Metres: below 2 m the radius stays at 1/4, beyond 64 m at 8x

// "XeGTAO Quality", a setting rather than 1.0's XE_GTAO_QUALITY define: Low 4, Medium 7, High 10, Very High 13, Ultra 16 slices
#define SLICE_COUNT (4.0 + 3.0 * LumaSettings.GameSettings.XeGTAOQuality)

#define XE_GTAO_PIXEL_SIZE_FROM_SOURCE 1 // 1 / AO resolution from tex0 (no constant holds it)

// Transcribed from the ambient: ndc = (uv.x*2-1, 1-2*uv.y), view.xy = (ndc - (P._31, P._32)) * viewZ / (P._11, P._22).
// Expressed as the XeGTAO mul/add pair over raw uv: viewPos.xy = (uv * MUL + ADD) * viewZ.
#define NDC_TO_VIEW_MUL (float2(2.0, -2.0) / float2(Projection[0].x, Projection[1].y))
#define NDC_TO_VIEW_ADD ((float2(-1.0, 1.0) - Projection[2].xy) / float2(Projection[0].x, Projection[1].y))

#define XE_GTAO_FINAL_OUTPUT_TYPE unorm float // the game's r8_unorm SSAO texture: visibility
#define XE_GTAO_ENCODE_FINAL(v) (v)

// Hardware depth -> view z (near 0.15 at d = 0, far 8192 at d = 1; units are metres).
float XeGTAO_ScreenSpaceToViewSpaceDepth(const float screenDepth)
{
   return Projection[3].z / (screenDepth - Projection[2].z);
}

Texture2D<float2> normals : register(t1); // the ambient's t1

// The game's Lambert azimuthal decode (the ambient's): e = t*2-1, f = |e|^2, n = (e * 2*sqrt(1-f), 2f-1), in the same view space as
// the positions.
float3 XeGTAO_LoadViewspaceNormal(uint2 pixCoord)
{
   const float2 e = normals.Load(int3(pixCoord, 0)) * 2.0 - 1.0;
   const float f = min(dot(e, e), 1.0);
   return float3(e * (2.0 * sqrt(1.0 - f)), 2.0 * f - 1.0);
}

// GT-VBAO: Saints Row IV's and Saints Row: The Third's settings (BL GOTY's / MELE's). 2 slices, 1 under the history ("temporal_pass_cs",
// Main.cpp defines it) with Core's FAST noise, 8 steps, a 0.2 radius back face.
#ifndef GTVBAO_SLICE_COUNT
#define GTVBAO_SLICE_COUNT 2.0
#endif
#define GTVBAO_STEP_COUNT 8.0
#define GTVBAO_THICKNESS(effectRadius) (0.2 * (effectRadius))
// The 1 slice variant loops once (X3557)
#pragma warning(push)
#pragma warning(disable : 3557)
#include "Includes/Effects/GTVBAO.hlsl" // Includes "XeGTAO.hlsl"
#pragma warning(pop)

// The AO history ("temporal_pass_cs", Main.cpp "RunXeGTAO"): Core's, without its "ReprojectionRT": the AO runs before the TAA, whose
// cb10 matReprojection isn't written yet. The camera motion goes through the world, from this frame's AMBIENT_PARAMS and the previous
// frame's (Main.cpp copies them at b9); the G-buffer's object motion vectors take over where they were written.
#define XE_GTAO_TEMPORAL_CB_REGISTER b11 // b10 is AMBIENT_PARAMS
#define XE_GTAO_TEMPORAL_MIN_COVERAGE 0.25
#define XE_GTAO_TEMPORAL_REPROJECT ReprojectToPreviousFrame

// The previous frame's AMBIENT_PARAMS, Projection to RenderOffset (see "AmbientParams"): Main.cpp's "ambient_params_history_bytes"
cbuffer PreviousAmbientParams : register(b9)
{
   float4 PreviousProjection[4];
   float4 PreviousViewInverse[4];
   float4 PreviousShadowMatrix[4];
   float4 PreviousRenderOffset;
}

// "encoded_motion": G-buffer RT3, saturate((current - previous pixels + 127) / 255), y down, (0, 0) = none
void ReprojectToPreviousFrame(uint2 pixel, uint2 size, float view_z, float2 encoded_motion, out float2 previous_pixel, out float expected_z)
{
   // The pixel's unjittered view position, as the main pass builds it, in the previous view: world = view * M + offset (M = ViewInverse
   // rows 0-2, offset = row 3 + RenderOffset). Only the offsets' difference is taken, so a camera far from the world origin keeps precision.
   const float3 view_position = float3(((pixel + 0.5) * VIEWPORT_PIXEL_SIZE * NDC_TO_VIEW_MUL + NDC_TO_VIEW_ADD) * view_z, view_z);
   const float3 offset_from_previous_camera = view_position.x * ViewInverse[0].xyz + view_position.y * ViewInverse[1].xyz + view_position.z * ViewInverse[2].xyz +
      ((ViewInverse[3].xyz + RenderOffset.xyz) - (PreviousViewInverse[3].xyz + PreviousRenderOffset.xyz));
   // offset_from_previous_camera = previous_view * M', solved through M'^-1 = (b x c, c x a, a x b) / det as columns
   const float3 a = PreviousViewInverse[0].xyz, b = PreviousViewInverse[1].xyz, c = PreviousViewInverse[2].xyz;
   const float3 b_cross_c = cross(b, c);
   const float3 previous_view = float3(dot(offset_from_previous_camera, b_cross_c), dot(offset_from_previous_camera, cross(c, a)), dot(offset_from_previous_camera, cross(a, b))) / dot(a, b_cross_c);
   // A point behind the previous camera (view Z <= 0) fails every history tap's depth test
   expected_z = previous_view.z;
   // The previous projection drops its jitter (_31, _32), so the history stays at unjittered pixel centres.
   const float2 previous_ndc = previous_view.xy * float2(PreviousProjection[0].x, PreviousProjection[1].y) / previous_view.z;
   previous_pixel = (previous_ndc * float2(0.5, -0.5) + 0.5) * size - 0.5;
   if (any(encoded_motion != 0.0))
   {
      previous_pixel = pixel - (encoded_motion * 255.0 - 127.0);
   }
}

#include "Includes/Effects/XeGTAOTemporal.hlsl"
