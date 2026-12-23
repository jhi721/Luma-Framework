#ifndef SRC_GAMMA_CANVAS_HLSL
#define SRC_GAMMA_CANVAS_HLSL

// What games drawing onto a gamma encoded SDR canvas (POST_PROCESS_SPACE_TYPE 0) need at its ends: the scene's scale under UI_DRAW_TYPE
// 2, the canvas' peak, the output dither and AutoHDR for movies. Include this after the game's "Common.hlsl".
#include "Includes/Color/Color.hlsl"

// UI_DRAW_TYPE 2, for scene content written under a gamma SDR UI on the same canvas: the display composition scales the whole canvas
// by UI Paper White, so scene content pre-scaled by this lands back at Game Paper White. 1 in the other UI draw types.
// "guardUnset": also 1 when Game Paper White is unset (<= 0), which would black the scene and leave the UI.
float GetUIPaperWhitePreScale(float gamePaperWhiteNits, float uiPaperWhiteNits, bool guardUnset)
{
   if (UI_DRAW_TYPE < 2 || (guardUnset && gamePaperWhiteNits <= 0.0))
      return 1.0;
   return gamePaperWhiteNits / max(uiPaperWhiteNits, 1.0);
}

// The canvas' gamma code at the display peak, above 1 in HDR ("paperWhiteNits": the nits the display composition maps 1 to). As the
// "paperWhite" of "RCAS()", whose overshoot limiter assumes a peak of 1, it lets an HDR canvas be sharpened in place.
float GetGammaCanvasPeak(float paperWhiteNits)
{
   return LumaSettings.DisplayMode == 1 ? pow(LumaSettings.PeakWhiteNits / max(paperWhiteNits, 1.0), 1.0 / DefaultGamma) : 1.0;
}

// Anti-banding dither of one output quantizer step: the 8 bit code in SDR, the 10 bit BT.2020 PQ code in HDR.
// "gammaSpace": whether "color" is gamma encoded (else linear). "paperWhiteNits": the nits the display composition maps 1 to,
// which places the PQ code steps (HDR only, floored at 1).
void ApplyOutputDithering(inout float3 color, float2 uv, bool gammaSpace, bool hdr, float paperWhiteNits, uint frameIndex)
{
   [branch] if (hdr)
   {
      const float pqScale = max(paperWhiteNits, 1.0) / HDR10_MaxWhiteNits;
      const float3 linearColor = gammaSpace ? gamma_to_linear(color, GCT_MIRROR) : color;
      float3 pq = Linear_to_PQ(BT709_To_BT2020(linearColor * pqScale), GCT_MIRROR);
      ApplyDithering(pq, uv, true, 1.0, 10u, frameIndex, true);
      color = BT2020_To_BT709(PQ_to_Linear(pq, GCT_MIRROR)) / pqScale;
      if (gammaSpace)
      {
         color = linear_to_gamma(color, GCT_MIRROR);
      }
   }
   else
   {
      ApplyDithering(color, uv, gammaSpace, 1.0, 8u, frameIndex, true);
   }
}

void ApplyOutputDithering(inout float3 color, float2 uv, bool gammaSpace, bool hdr, float paperWhiteNits)
{
   ApplyOutputDithering(color, uv, gammaSpace, hdr, paperWhiteNits, LumaSettings.FrameIndex);
}

#ifndef VIDEO_AUTO_HDR_PEAK_NITS
// Kept low on purpose: movies (e.g. Bink) are low bitrate, a higher peak exposes compression blocks in the highlights
#define VIDEO_AUTO_HDR_PEAK_NITS 250.0
#endif

// Light "PumboAutoHDR" for SDR movies (linear in and out). "boost" 0 puts the peak at sRGB white, where PumboAutoHDR is a no-op;
// 1 is the full VIDEO_AUTO_HDR_PEAK_NITS. "paperWhiteNits" is the white the movie lands at.
float3 VideoAutoHDR(float3 linearColor, bool enable, float boost, float paperWhiteNits)
{
   [branch] if (enable)
   {
      linearColor = PumboAutoHDR(linearColor, lerp(sRGB_WhiteLevelNits, VIDEO_AUTO_HDR_PEAK_NITS, saturate(boost)), paperWhiteNits);
   }
   return linearColor;
}

#endif // SRC_GAMMA_CANVAS_HLSL
