// XeGTAO adapted for Sunset Overdrive: replaces the game's MiniEngine SSAO (CS_Ssao*, 0x172FF9A3..0x6854DB47).
// Forked from Luma_SRTTR_XeGTAO.hlsl (Saints Row: The Third Remastered runs the same MiniEngine SSAO).
// Source: https://github.com/GameTechDev/XeGTAO
//
// Sunset Overdrive specifics (from the deferred lighting PS 0xA5ADD0FE "PS_ApplyLightLinkedList" disassembly):
// - Runs right before the lighting draw, on its own inputs: t0 "g_ViewDepthBuffer" (R32F linear view depth, the camera velocity pass's
//   RT0: world = depth * ray + camera), t1 "g_NormalBuffer" (world space normals in xyz) and its b0 "MultiPerViewportCB" (rebound PS -> CS).
// - The final denoise writes the lighting's t32 "g_AOBuffer" (the game's SSAO texture) in place of the vanilla chain, which is skipped. The
//   lighting multiplies its ambient by the value, so it is VISIBILITY (1 = open).
// - Positions and normals go to XeGTAO's view space (x right, y up, z = view depth) from the camera matrices, whatever the signs of the
//   game's own view axes: the projection's P._11 / P._22 signs say which way x and y point on screen and P._34 which way z looks
//   (row-major "g_VP_ViewToClipMat", clip.w = view.z * P._34). P._31 / P._32 carry the SR / T2x jitter, so it is removed.
// - Normals: the G-buffer ones, normal maps included, so fine surface detail is occluded too, which the vanilla (depth-only) SSAO lacks.
// - NoiseIndexRT is the frame index while a temporal AA (DLAA, FSR, XeSS, Luma TAA) accumulates, 0 (frozen pattern) otherwise, SMAA T2x
//   included (its two frame blend can't average the noise).
// - GT-VBAO ("gtvbao_main_pass_cs", main.cpp "g_gtvbao_enable") replaces only the main pass; prefilter, denoise, normals and the
//   depth-scaled radius stay XeGTAO's.

#include "Includes/Common.hlsl"

// --- Game constant buffer: the lighting's MultiPerViewportCB (main.cpp binds it at CS b0) ---

cbuffer MultiPerViewportCB : register(b0)
{
   float4 g_VP_WorldToClipMat[4];
   float4 g_VP_ViewToWorldMat[4]; // Rows: the view x, y and z axes in world space, then the camera position
   float4 g_VP_ViewToClipMat[4];  // Rows: c0.x P._11, c1.y P._22, c2.xy P._31 P._32 (jitter), c2.w P._34 (+-1)
}

// --- Luma runtime knobs (LumaData custom data set by main.cpp, tunable live in development and test builds) ---
#define NoiseIndexRT      LumaData.CustomData1 // temporal noise index (0 = frozen)
#define DebugViewRT       LumaData.CustomData2 // DEVELOPMENT debug view (legend in Includes/XeGTAO.hlsl)
#define FinalValuePowerRT LumaData.CustomData3 // primary darkness dial
#define RadiusOverrideRT  LumaData.CustomData4 // > 0 overrides EFFECT_RADIUS (metres)

// Metres at RADIUS_REFERENCE_DEPTH. RadiusOverrideRT > 0 wins. 1.0 matches the vanilla SSAO's mean and 5th percentile in a street scene.
#define EFFECT_RADIUS 1.0

// The vanilla SSAO (MiniEngine) has a screen-space radius, so its world radius grows with distance: the radius scales with view depth
// within limits, as in Saints Row: The Third Remastered.
#define RADIUS_REFERENCE_DEPTH 8.0  // Metres
#define RADIUS_DEPTH_SCALE_MIN 0.25 // Below 2 m the radius stays at 1/4
#define RADIUS_DEPTH_SCALE_MAX 8.0  // Beyond 64 m the radius stays at 8x
// XeGTAO_EffectRadius() (the override or EFFECT_RADIUS, times RADIUS_MULTIPLIER) is declared by the include and expands at the use site
#define XE_GTAO_EFFECT_RADIUS(viewspaceZ) (XeGTAO_EffectRadius() * clamp((viewspaceZ) / RADIUS_REFERENCE_DEPTH, RADIUS_DEPTH_SCALE_MIN, RADIUS_DEPTH_SCALE_MAX))

#define XE_GTAO_PIXEL_SIZE_FROM_SOURCE    1 // 1 / AO resolution from tex0 (no constant holds it)

// The sky holds the far plane's depth (reversed Z: ndc z = P._33 + P._43 / view z is 0 at -P._43 / P._33, 9000 m) and the lighting
// still multiplies its ambient by the AO there: it stays unoccluded, as the vanilla SSAO's 1. A visible surface can't be fully occluded
// (GT-VBAO's bitmask reaches 0 on thin poles), as in Bayonetta, Borderlands GOTY and Mass Effect Legendary Edition.
#define XE_GTAO_ADJUST_VISIBILITY(visibility, viewspaceZ) visibility = ((viewspaceZ) >= 0.999 * abs(g_VP_ViewToClipMat[3].z / g_VP_ViewToClipMat[2].z)) ? 1.0 : max(0.03, visibility);

// ndc = (uv.x*2-1, 1-2*uv.y) = view.xy * (P._11, P._22) / depth + (P._31, P._32) * P._34, with depth = view.z * P._34 > 0.
// In XeGTAO's view space (x right, y up on screen) that is view.xy = (ndc - (P._31, P._32) * P._34) * depth / |(P._11, P._22)|,
// expressed as the XeGTAO mul/add pair over raw uv: viewPos.xy = (uv * MUL + ADD) * depth.
#define NDC_TO_VIEW_MUL           (float2(2.0, -2.0) / abs(float2(g_VP_ViewToClipMat[0].x, g_VP_ViewToClipMat[1].y)))
#define NDC_TO_VIEW_ADD           ((float2(-1.0, 1.0) - g_VP_ViewToClipMat[2].xy * g_VP_ViewToClipMat[2].w) / abs(float2(g_VP_ViewToClipMat[0].x, g_VP_ViewToClipMat[1].y)))

#define XE_GTAO_FINAL_OUTPUT_TYPE unorm float // the game's R8_UNORM SSAO texture (main.cpp checks the format): visibility
#define XE_GTAO_ENCODE_FINAL(v)   (v)

// Already linear view depth (metres, near 0.1)
float XeGTAO_ScreenSpaceToViewSpaceDepth(const float screenDepth)
{
   return screenDepth;
}

Texture2D<float4> normals : register(t1); // the lighting's t1

// Characters, vehicles, foliage and glass write no normal (0, ~6% of a street scene): XeGTAO derives those from depth
#define XE_GTAO_GENERATE_MISSING_NORMALS 1

// The world space normal onto the game's view axes, then signed as the positions above. Left unnormalized (the main pass normalizes
// it), so a missing normal stays 0.
float3 XeGTAO_LoadViewspaceNormal(uint2 pixCoord)
{
   const float3 worldNormal = normals.Load(int3(pixCoord, 0)).xyz;
   const float3 axisSigns = float3(sign(g_VP_ViewToClipMat[0].x), sign(g_VP_ViewToClipMat[1].y), g_VP_ViewToClipMat[2].w);
   return float3(dot(worldNormal, g_VP_ViewToWorldMat[0].xyz), dot(worldNormal, g_VP_ViewToWorldMat[1].xyz), dot(worldNormal, g_VP_ViewToWorldMat[2].xyz)) * axisSigns;
}

// GT-VBAO: Saints Row: The Third Remastered's settings (BL GOTY's / MELE's). 2 slices, 8 steps, a 0.2 radius back face.
#define GTVBAO_SLICE_COUNT             2.0
#define GTVBAO_STEP_COUNT              8.0
#define GTVBAO_THICKNESS(effectRadius) (0.2 * (effectRadius))
#include "../Includes/GTVBAO.hlsl" // Includes "XeGTAO.hlsl"

// The AO history ("temporal_pass_cs") while SR accumulates (main.cpp "RunXeGTAO"). The motion vectors are SR's (render pixels, previous
// minus current, every pixel written by the camera velocity pass), and main.cpp binds a copy of that pass's PSMotionBlurVelocityCB at b2
// for the previous view Z, as "LinearDepthCameraVelocity_0x524BC7C4" computes it.
#include "Includes/Velocity.hlsl"

#define XE_GTAO_TEMPORAL_PREVIOUS_VIEW_Z(pixel, size, view_z) PreviousViewPosition(((pixel) + 0.5) / (size), view_z).z
#define XE_GTAO_TEMPORAL_MOTION_TO_PIXELS(motion, size)       (motion)
#include "../Includes/XeGTAOTemporal.hlsl"
