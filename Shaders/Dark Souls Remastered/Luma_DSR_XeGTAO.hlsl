// XeGTAO adapted for Dark Souls Remastered: replaces the game's MiniEngine SSAO.
// Source: https://github.com/GameTechDev/XeGTAO
// Normals come from depth, as in Luma_YRC_XeGTAO.hlsl and Luma_TW2_XeGTAO.hlsl. The radius, its depth scaling and the GT-VBAO
// settings are Luma_SRTTR_XeGTAO.hlsl's, whose native SSAO is the same MiniEngine one.
//
// DSR specifics (from a live 4K trace):
// - The native chain is five consecutive dispatches on one deferred context, after the depth prepass and before the forward pass:
//   linearize + downsample 0x04A339F6, AO at 240- and 480-wide deinterleaved slices 0x007919E2 (x2), blur/upsample 0xDF512F10, final
//   upsample 0xB4DB25CF. main.cpp ("RunXeGTAO") runs XeGTAO at the last one and skips all five.
// - Depth = the linearize's t0: the scene's R24G8 depth (R24_UNORM_X8 view) at full resolution, forward Z (near at 0).
// - The final denoise writes the final upsample's u0: an R8G8B8A8_UNORM texture at full resolution holding the same value in all four
//   channels, read by the forward material pixel shaders as VISIBILITY (1 = open).
// - The game's CS cb0 is one dynamic buffer rewritten before each dispatch, so main.cpp copies it at the dispatch that owns each layout:
//   the linearize's at b0, the AO pass's at b1.
// - The forward renderer has no normal buffer at this point: normals come from depth (XE_GTAO_GENERATE_NORMALS).
// - NoiseIndexRT is the frame index while a temporal accumulator runs (DLAA, FSR, XeSS, Luma TAA or the game's TAA), 0 (frozen
//   pattern) otherwise, SMAA T2x included (its two frame blend can't average the noise). No AO history: denoise always runs twice.
// - GT-VBAO ("gtvbao_main_pass_cs", main.cpp "g_gtvbao_enable") replaces only the main pass; prefilter, denoise, normals and the
//   depth-scaled radius stay XeGTAO's.

#include "Includes/Common.hlsl"

// --- Game constant buffers: copies of the native chain's CS cb0 (main.cpp) ---

// The linearize's (0x04A339F6)
cbuffer SSAOLinearize : register(b0)
{
   float ZNear; // 0.05 measured
   float ZFar;  // 3100 measured
}

// The AO pass's (0x007919E2, either of the two). MiniEngine builds gInvThicknessTable[0].x = 1 / (2 * TanHalfFovH * 10 / SliceWidth) /
// sqrt(0.96) with gInvSliceDimension.x = 1 / SliceWidth.
cbuffer SSAORender : register(b1)
{
   float4 gInvThicknessTable[3];
   float4 gSampleWeightTable[3];
   float2 gInvSliceDimension;
   float gRejectFadeoff;
   float gRcpAccentuation;
   float gMultiplier;
}

// --- Luma runtime knobs (LumaData custom data set by main.cpp, tunable live in development builds) ---
#define NoiseIndexRT             LumaData.CustomData1 // temporal noise index (0 = frozen)
#define DebugViewRT              LumaData.CustomData2 // DEVELOPMENT debug view (legend in "../Includes/XeGTAO.hlsl")
#define FinalValuePowerRT        LumaData.CustomData3 // primary darkness dial
#define RadiusOverrideRT         LumaData.CustomData4 // > 0 overrides EFFECT_RADIUS (world units)

#define XE_GTAO_GENERATE_NORMALS 1 // no normal buffer (forward renderer)

// World units (metres assumed) at RADIUS_REFERENCE_DEPTH. Uncalibrated for this game: Saints Row: The Third Remastered's values, whose
// native SSAO is the same MiniEngine one. RadiusOverrideRT > 0 wins.
#define EFFECT_RADIUS 0.4

// The native SSAO has a screen-space radius (MiniEngine), so its world radius grows with distance: the radius scales with view depth
// within limits, as in Saints Row: The Third Remastered (uncalibrated here).
#define RADIUS_REFERENCE_DEPTH 8.0
#define RADIUS_DEPTH_SCALE_MIN 0.25
#define RADIUS_DEPTH_SCALE_MAX 8.0
// XeGTAO_EffectRadius() (the override or EFFECT_RADIUS, times RADIUS_MULTIPLIER) is declared by the include and expands at the use site
#define XE_GTAO_EFFECT_RADIUS(viewspaceZ) (XeGTAO_EffectRadius() * clamp((viewspaceZ) / RADIUS_REFERENCE_DEPTH, RADIUS_DEPTH_SCALE_MIN, RADIUS_DEPTH_SCALE_MAX))

#define XE_GTAO_PIXEL_SIZE_FROM_SOURCE    1 // 1 / AO resolution from tex0 (no constant holds it)

// The horizontal tan(FOV / 2), inverted from MiniEngine's thickness table (0.7003 measured at 16:9); the vertical one from the AO
// target's aspect ratio
#define TAN_HALF_FOV_H (1.0 / max(gInvThicknessTable[0].x * gInvSliceDimension.x * 20.0 * sqrt(0.96), 1e-6))
#define TAN_HALF_FOV_V (TAN_HALF_FOV_H * VIEWPORT_PIXEL_SIZE.x / VIEWPORT_PIXEL_SIZE.y)
// Intel's NDC to view pair over raw uv: viewPos.xy = (uv * MUL + ADD) * viewZ
#define NDC_TO_VIEW_MUL           float2(2.0 * TAN_HALF_FOV_H, -2.0 * TAN_HALF_FOV_V)
#define NDC_TO_VIEW_ADD           float2(-TAN_HALF_FOV_H, TAN_HALF_FOV_V)

#define XE_GTAO_FINAL_OUTPUT_TYPE unorm float4 // the game's R8G8B8A8_UNORM AO texture: visibility in every channel
#define XE_GTAO_ENCODE_FINAL(v)   ((v).xxxx)

// Hardware depth -> view z, the standard forward Z D3D projection (near at d = 0, far at d = 1). The divisor is >= ZNear for d in
// [0, 1]; the guard covers a zero buffer.
float XeGTAO_ScreenSpaceToViewSpaceDepth(const float screenDepth)
{
   return ZNear * ZFar / max(ZFar - screenDepth * (ZFar - ZNear), 1e-6);
}

// GT-VBAO: Saints Row: The Third Remastered's settings (2 slices, 8 steps, a 0.2 radius back face)
#define GTVBAO_SLICE_COUNT             2.0
#define GTVBAO_STEP_COUNT              8.0
#define GTVBAO_THICKNESS(effectRadius) (0.2 * (effectRadius))
// tex0 = the linearize's t0, the hardware depth (prefilter)
#include "../Includes/GTVBAO.hlsl" // Includes "XeGTAO.hlsl"
