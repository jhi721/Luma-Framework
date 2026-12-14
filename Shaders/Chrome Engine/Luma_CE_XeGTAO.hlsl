// XeGTAO (https://github.com/GameTechDev/XeGTAO) and GT-VBAO for Chrome Engine (Dead Island DE, Riptide DE, Dying Light), replacing the game's half
// resolution HBAO (PS 0xCF80857B -> dilation mask PS 0xC0B8A551 -> blur X CS 0x94DB2A66 -> blur Y + temporal CS 0x2FAF27D1).
// - main.cpp "RunXeGTAO" runs at the blur Y dispatch, on its bindings: t1 the full-res scene depth (R32_FLOAT_X8X24 view of the D32S8
//   ZBUFFER, reversed Z, 0 = sky), u0 the full-res R16G16_FLOAT AO target (.x visibility, .y linear view depth for the native history),
//   b0 blur Y's cb0 and b2 the per-view cb2 (both left bound by the game, not rebound by main.cpp). The last denoise writes u0, which the
//   apply PS 0xDBED836A / 0xB3D6A1DB multiplies into the lighting.
// - Positions: the game's own reconstruction (blur Y disassembly), native view = ((px * c9.xy + c9.zw) * z, -z) for the integer full-res
//   pixel px, right-handed (x right, y up, -z forward). XeGTAO's view space is (x, y, z = depth): the same x, y, z negated.
// - Normals: the G-buffer's RT2 (1_RGB10A2_NRM, view space n * 0.5 + 0.5), captured by main.cpp from the G-buffer draws, z negated to
//   match. Null (not captured this frame) loads 0, and XeGTAO derives the normal from depth there.
// - Noise: frozen at 0 without an upscaler (the game has no TAA of its own once Luma's SR is off: a moving pattern would boil); with DLSS/FSR/
//   XeSS/Luma TAA it cycles frame % 64 and the AO history ("temporal_pass_cs") runs between the main pass and the denoise.
// - Half resolution ("CE_GTAO_HALF_RES", XeGTAO only: GT-VBAO stays at full resolution as in SR4, MELE and TW2): the main pass reads
//   the depth pyramid from mip 1 (the prefilter's weighted 2x2 average, so the upscaler's jitter doesn't flip a texel between thin
//   geometry and what's behind it, AO-SR-1) and "upsample_pass_cs" brings its AO back to full resolution for the history and the
//   denoise, which stay at full resolution.

#include "Includes/Common.hlsl"

// --- Game constant buffers (the blur Y dispatch's own) ---

cbuffer BlurYConstants : register(b0)
{
   float4 cb0[5]; // c1..c4: the previous frame's view-projection rows on a world position; c4 = the previous clip w (view depth)
}

cbuffer PerViewConstants : register(b2)
{
   float4 cb2[13]; // c8: depth linearization, c9: view ray per full-res pixel, c10..c12: view -> world rows
}

// --- Luma runtime knobs (LumaData custom data set by main.cpp, tunable live in development and test builds) ---
#define NoiseIndexRT      LumaData.CustomData1 // temporal noise index (0 = frozen)
#define DebugViewRT       LumaData.CustomData2 // DEVELOPMENT debug view (legend in Includes/XeGTAO.hlsl)
#define FinalValuePowerRT LumaData.CustomData3 // primary darkness dial
#define RadiusOverrideRT  LumaData.CustomData4 // > 0 overrides EFFECT_RADIUS (metres)

// Metres, calibrated live against the native AO (1 m left contact pools under small props too narrow). RadiusOverrideRT > 0 wins.
#define EFFECT_RADIUS 1.5
// The world radius covers at most this share of the screen height, so a narrow FOV (aiming, zoom) can't blow it up (The Witcher 2)
#define MAX_SCREEN_RADIUS_FRACTION     0.2

#define XE_GTAO_PIXEL_SIZE_FROM_SOURCE 1 // 1 / AO resolution from tex0 (the scene's size, half of it in the half resolution main pass)

// The full resolution depth pyramid (all mips): the half resolution main pass's scene size, and the upsample's depths
Texture2D<float> full_depth_mips : register(t2);

// view.xy = (px * c9.xy + c9.zw) * z with px the integer pixel (the game's convention, possibly half a pixel off the pixel center),
// so over XeGTAO's pixel center uv = (px + 0.5) / size: (uv * size * c9.xy + c9.zw - 0.5 * c9.xy) * z, with size the scene's (c9.xy
// is per full resolution pixel; a half resolution texel's uv is its 2x2 block's center). c9 carries the SR jitter, as the depth does.
#if CE_GTAO_HALF_RES
float2 CE_SceneSize()
{
   float2 size;
   full_depth_mips.GetDimensions(size.x, size.y);
   return size;
}
#define NDC_TO_VIEW_MUL (cb2[9].xy * CE_SceneSize())
#else
#define NDC_TO_VIEW_MUL (cb2[9].xy / VIEWPORT_PIXEL_SIZE)
#endif
#define NDC_TO_VIEW_ADD                             (cb2[9].zw - 0.5 * cb2[9].xy)

#define XE_GTAO_MAIN_PASS_EFFECT_RADIUS(viewspaceZ) min(XeGTAO_EffectRadius(), MAX_SCREEN_RADIUS_FRACTION / VIEWPORT_PIXEL_SIZE.y * (viewspaceZ) * abs(NDC_TO_VIEW_MUL_X_PIXEL_SIZE.x))

// Device depth below this is sky (0): its view depth is the clamp's, far beyond any surface
#define CE_SKY_DEVICE_DEPTH 1e-7

// The game's linearization (blur Y): r = d * c8.xy + c8.zw, view depth = |r.x / r.y| (0.1 / d: reversed Z, infinite far, near 0.1)
float XeGTAO_ScreenSpaceToViewSpaceDepth(const float screenDepth)
{
   const float2 r = max(screenDepth, CE_SKY_DEVICE_DEPTH) * cb2[8].xy + cb2[8].zw;
   return abs(r.x / r.y);
}

// The sky stays unoccluded (the apply's stencil skips it anyway). A visible surface can't be fully occluded (GT-VBAO's bitmask
// reaches 0 on thin poles), as in Sunset Overdrive and Borderlands GOTY.
#define XE_GTAO_ADJUST_VISIBILITY(visibility, viewspaceZ) visibility = ((viewspaceZ) >= 0.5 * XeGTAO_ScreenSpaceToViewSpaceDepth(0.0)) ? 1.0 : max(0.03, visibility);

// u0, R16G16_FLOAT (main.cpp checks the format): .x visibility, .y the native history's view depth. The denoise has no view depth at
// hand, so .y is 0: the native blur Y rejects that history (its depth ratio test fails) for one frame after XeGTAO turns off.
#define XE_GTAO_FINAL_OUTPUT_TYPE float2
#define XE_GTAO_ENCODE_FINAL(v)   float2(v, 0.0)

Texture2D<float4> normals : register(t1); // the G-buffer's RT2 (main.cpp), or null

// Not captured this frame (null loads 0): XeGTAO derives the normal from depth
#define XE_GTAO_GENERATE_MISSING_NORMALS 1

// A written normal never encodes to 0 ((-1, -1, -1) isn't unit length): 0 stays 0, "missing"
float3 XeGTAO_LoadViewspaceNormal(uint2 pixCoord)
{
#if CE_GTAO_HALF_RES
   // The written normals of the texel's 2x2 block, averaged as its depth is
   float3 sum = 0.0;
   [unroll] for (uint i = 0; i < 4; i++)
   {
      const float3 encoded = normals.Load(int3(pixCoord * 2 + uint2(i & 1, i >> 1), 0)).xyz;
      sum += any(encoded != 0.0) ? normalize(encoded * 2.0 - 1.0) : 0.0;
   }
   return any(sum != 0.0) ? normalize(sum) * float3(1.0, 1.0, -1.0) : 0.0;
#else
   const float3 encoded = normals.Load(int3(pixCoord, 0)).xyz;
   return any(encoded != 0.0) ? normalize(encoded * 2.0 - 1.0) * float3(1.0, 1.0, -1.0) : 0.0;
#endif
}

// GT-VBAO: Sunset Overdrive's settings (BL GOTY's / MELE's). 2 slices (1 under the AO history, main.cpp defines it), 8 steps, a 0.2
// radius back face.
#ifndef GTVBAO_SLICE_COUNT
#define GTVBAO_SLICE_COUNT 2.0
#endif
#define GTVBAO_STEP_COUNT              8.0
#define GTVBAO_THICKNESS(effectRadius) (0.2 * (effectRadius))
// Core's "FAST Noise" (Shaders/Global/Textures/FAST: 64 layers of 128x128 RGBA, filter adapted spatio-temporal noise), a layer per frame
#if GTVBAO_FAST_NOISE
Texture2DArray<float4> fast_noise : register(t4);
#define GTVBAO_NOISE(pixCoord) fast_noise.Load(int4((pixCoord) & 127u, uint(NoiseIndexRT) & 63u, 0)).xyz
#endif
#include "../Includes/GTVBAO.hlsl" // Includes "XeGTAO.hlsl"

// The AO history. Every pixel has a motion vector (1_RG16F_MV: UV, current minus previous, y down, unjittered; the include wants previous
// minus current in pixels). The previous view depth of a pixel as the native blur Y computes it: its native view position to world
// (cb2 c10..c12), then the previous clip w (cb0 c4).
float CE_PreviousViewZ(uint2 pixel, float view_z)
{
   const float4 native_view = float4((float2(pixel) * cb2[9].xy + cb2[9].zw) * view_z, -view_z, 1.0);
   const float4 world = float4(dot(native_view, cb2[10]), dot(native_view, cb2[11]), dot(native_view, cb2[12]), 1.0);
   return dot(world, cb0[4]);
}

#define XE_GTAO_TEMPORAL_PREVIOUS_VIEW_Z(pixel, size, view_z) CE_PreviousViewZ(pixel, view_z)
#define XE_GTAO_TEMPORAL_MOTION_TO_PIXELS(motion, size)       (-(motion) * (size))
#include "../Includes/XeGTAOTemporal.hlsl"

// The half resolution main pass's (AO, edges) (tex0) to full resolution (u0, the working texture the history and the denoise read).
// Each pixel blends the 4 half resolution texels around it bilinearly, each also weighted by how close its depth (mip 1, the one the
// main pass ran on) is to the pixel's (mip 0), so the AO doesn't bleed across depth edges (bilateral upsampling, as AMD's CACAO).
// The edges are recomputed at full resolution from mip 0, for the denoise.
[numthreads(XE_GTAO_NUMTHREADS_X, XE_GTAO_NUMTHREADS_Y, 1)] void upsample_pass_cs(uint2 dtid : SV_DispatchThreadID) {
   uint2 size;
   full_depth_mips.GetDimensions(size.x, size.y);
   if (any(dtid >= size))
      return;
   uint2 half_size;
   tex0.GetDimensions(half_size.x, half_size.y);
   const int2 max_pixel = int2(size) - 1;
   const float view_z = full_depth_mips.Load(int3(dtid, 0));

   // A mip 1 texel covers pixels 2t and 2t + 1: its center is at pixel 2t + 0.5
   const float2 half_position = dtid * 0.5 - 0.25;
   const int2 base = int2(floor(half_position));
   const float2 f = half_position - base;
   float ao_sum = 0.0;
   float weight_sum = 0.0;
   [unroll] for (uint i = 0; i < 4; i++)
   {
      const int2 tap = clamp(base + int2(i & 1, i >> 1), 0, int2(half_size) - 1);
      const float2 bilinear = float2(((i & 1) ? f.x : (1.0 - f.x)), ((i >> 1) ? f.y : (1.0 - f.y)));
      const float tap_z = full_depth_mips.Load(int3(tap, 1));
      // Relative, so it holds at any distance; a texel of the same surface outweighs one across an edge by orders of magnitude, and
      // without one the closest depth wins
      const float weight = bilinear.x * bilinear.y * rcp(1e-3 + abs(tap_z - view_z) / view_z);
      ao_sum += tex0.Load(int3(tap, 0)).x * weight;
      weight_sum += weight;
   }

   const float left_z = full_depth_mips.Load(int3(clamp(int2(dtid) + int2(-1, 0), 0, max_pixel), 0));
   const float right_z = full_depth_mips.Load(int3(clamp(int2(dtid) + int2(1, 0), 0, max_pixel), 0));
   const float top_z = full_depth_mips.Load(int3(clamp(int2(dtid) + int2(0, -1), 0, max_pixel), 0));
   const float bottom_z = full_depth_mips.Load(int3(clamp(int2(dtid) + int2(0, 1), 0, max_pixel), 0));
   const float edges = XeGTAO_PackEdges(XeGTAO_CalculateEdges(view_z, left_z, right_z, top_z, bottom_z));
   ao_term_and_edges[dtid] = float2(ao_sum / max(weight_sum, 1e-12), edges);
}
