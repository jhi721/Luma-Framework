#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

// Shared with Main.cpp (32 bit scalars and vectors only)
namespace CB {
// User settings. Read by "Final_0xECC924BC.ps_5_0.hlsl" and, for the videos, "Movie_0xD19388B1.ps_5_0.hlsl".
struct LumaGameSettings
{
   float HDRTonemap; // 0/1. 0 = the vanilla clipped canvas, in SDR on HDR displays too.
   float Exposure; // 1 = vanilla. Multiplier on the scene in linear, before the display map (SDR too, before its rolloff).
   float Contrast; // 1 = vanilla. Power around mid gray on BT.709 relative luminance, before the HDR display map.
   float Saturation; // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance ("Saturation()": lerp(Y, rgb, s)), before the HDR display map.
   float ColorGradingIntensity; // 1 = vanilla, 0 = neutral. Weight of the game's contrast in Final.
   float Dithering; // 0/1. Output dither against banding (8 bit SDR, 10 bit PQ HDR).
   float VideoAutoHDREnable; // 0/1. PumboAutoHDR on the videos ("Movie_0xD19388B1.ps_5_0.hlsl").
   float VideoAutoHDRBoost; // 0..1. Video peak = lerp(1, 250 / 80, boost) x the game paper white, at most the display peak.
};

// "LumaGameData::SpriteMode" of the "sprite_f" draws (0 is vanilla). The "SPRITE_FEEDBACK" ones read the previous frame's Final target.
static const uint SPRITE_FEEDBACK_PRE_SCALE = 1; // Takes out the UI paper white pre-scale
static const uint SPRITE_FEEDBACK_DELTA = 2; // Also takes out the display map and grade, with the delta Final wrote
static const uint SPRITE_ZERO_FLOOR = 3; // Black, for the second draw of a subtracting sprite with a MAX blend
static const uint SPRITE_FEEDBACK_MOTION_BLUR = 4; // The same as the delta one, and works the motion blur out by time

// Per draw. All 0 but for the draws that set them.
struct LumaGameData
{
   uint SceneAntialiased; // Final: the scene is Luma's SMAA or upscaler output, so its FXAA doesn't run
   uint HasUIFeedback; // Final: t1 holds what the last frame's UI added to the scene
   uint SpriteMode; // Sprite: see above
   uint SpriteUIFeedbackOnly; // Sprite, with SPRITE_FEEDBACK_MOTION_BLUR: returns only what the last frame's UI adds to the feedback
   float FrameTimeRatio; // Sprite, with SPRITE_FEEDBACK_MOTION_BLUR: the frame time in reference frames
};

// The constants of the camera motion fill ("Luma_P4G_MotionVectorFill.cs_5_0.hlsl", b0). It runs before the scene's first alpha blended
// motion vector draw, and when the scene closes.
struct MotionVectorFillConstants
{
   float4 reprojection[4]; // Current clip space to the previous frame's, the rows of a matrix for column vectors
   float2 jitter_ndc; // This frame's projection jitter. The depth has it, the motion vectors don't.
   float2 render_size; // The scene's pixels
   float reactive_scale; // Scales the reactivity of the blended draws (see "ReactiveScale" in Main.cpp)
   float reactive_threshold; // Reactivity under this is 0, over it 0.9. At 0 it's only scaled and capped (see "WriteFsrMasks").
   float reactive_enabled; // Writes the masks if not 0 (Luma TAA, FSR or XeSS, with the reactive mask on)
   float padding;
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::MotionVectorFillConstants) == 96);
#endif

#endif // LUMA_GAME_CB_STRUCTS
