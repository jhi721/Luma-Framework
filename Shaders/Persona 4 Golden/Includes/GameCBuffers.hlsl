#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
#include "../../../Source/Core/includes/shader_types.h"
#endif

namespace CB
{
// User settings, drawn in "DrawImGuiSettings" (main.cpp). Read by "Final_0xECC924BC.ps_5_0.hlsl" and, for the videos,
// "Movie_0xD19388B1.ps_5_0.hlsl".
struct LumaGameSettings
{
   float Exposure;              // 1 = vanilla. Multiplier on the scene in linear, before the display map (SDR too, before its rolloff).
   float Contrast;              // 1 = vanilla. Power around mid gray on BT.709 relative luminance, before the HDR display map.
   float Saturation;            // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance ("Saturation()": lerp(Y, rgb, s)), before the HDR display map.
   float ColorGradingIntensity; // 1 = vanilla, 0 = neutral. Weight of the game's contrast in Final.
   float Dithering;             // 0/1. Output dither against banding (8 bit SDR, 10 bit PQ HDR).
   float VideoAutoHDREnable;    // 0/1. PumboAutoHDR on the videos ("Movie_0xD19388B1.ps_5_0.hlsl").
   float VideoAutoHDRBoost;     // 0..1. Video peak = lerp(1, 250 / 80, boost) x the game paper white, at most the display peak.
};

// "LumaData.CustomData1" of the "sprite_f" draws (0 is vanilla). The "SPRITE_FEEDBACK" ones read the previous frame's Final target.
static const uint SPRITE_FEEDBACK_PRE_SCALE = 1;   // Takes out the UI paper white pre-scale
static const uint SPRITE_FEEDBACK_DELTA = 2;       // Also takes out the display map and grade, with the delta Final wrote
static const uint SPRITE_ZERO_FLOOR = 3;           // Black, for the second draw of a subtracting sprite with a MAX blend
static const uint SPRITE_FEEDBACK_MOTION_BLUR = 4; // The same as the delta one, and works the motion blur out by time

struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};

// The metrics of SMAA ("Luma_SMAA_impl.hlsl", VS and PS b1), written by "RunSMAA"
struct SmaaMetrics
{
   float4 rt_metrics;  // (1/W, 1/H, W, H) of the antialiased frame
   float4 predication; // x = predication threshold scale (2 with predication, 1 without); y = SMAA T2x subsample indices (0 for 1x); zw unused
};

// The constants of the SMAA predication mask ("Luma_P4G_DepthEdges.hlsl", b0)
struct DepthEdgesConstants
{
   float tolerance; // Plane deviation counted as a full edge, as a fraction of view depth
   float3 padding;
};

// The constants of the camera motion fill ("Luma_P4G_MotionVectorFill.hlsl", b0). It runs before the scene's first alpha blended motion
// vector draw, and when the scene closes.
struct MotionVectorFillConstants
{
   row_major float4x4 reprojection; // Current clip space to the previous frame's, column vectors
   float2 jitter_ndc;               // This frame's projection jitter. The depth has it, the motion vectors don't.
   float2 render_size;              // The scene's pixels
   float reactive_scale;            // Scales the reactivity of the blended draws (see "g_sr_reactive_scale" in main.cpp)
   float reactive_threshold;        // Reactivity under this is 0, over it 0.9. At 0 it's only scaled and capped (see "WriteFsrMasks").
   float reactive_enabled;          // Writes the masks if not 0 (Luma TAA or FSR, with the reactive mask on)
   float padding;
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::SmaaMetrics) == 32);
static_assert(sizeof(CB::DepthEdgesConstants) == 16);
static_assert(sizeof(CB::MotionVectorFillConstants) == 96);
#endif

#endif // LUMA_GAME_CB_STRUCTS
