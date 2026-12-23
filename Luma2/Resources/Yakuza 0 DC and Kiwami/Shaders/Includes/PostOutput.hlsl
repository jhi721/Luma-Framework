#ifndef SRC_YKR_POST_OUTPUT_HLSL
#define SRC_YKR_POST_OUTPUT_HLSL

// The last passes after the grade: render_fb (the brightness/fade and white balance, then the present blit) and the Sofdec videos.
// Both replacements are the decompiled originals verbatim, with their input and output wrapped here.
#include "Includes/Common.hlsl"

// render_fb decodes with log2/pow: on the fp16 chain a stray negative would become a NaN, the UNORM input never carried one
float4 YKR_RenderFBInput(float4 color)
{
   return max(color, 0.0);
}

// The brightest channel of a gamma-space color held at "peak" (in UI paper whites, 0: no limit), keeping the hue. A scale in linear light is its gamma root here
float3 YKR_LimitToPeak(float3 color, float peak)
{
   return peak > 0.0 ? color * min(1.0, pow(peak, 1.0 / DefaultGamma) / max(max3(color), 1e-6)) : color;
}

// "uv" at its pixel's center: the dither's noise turns the rounding of an interpolated one into other noise, and the frame generation
// takes the pixels where its HUD-less image differs for HUD
float2 YKR_DitherUV(float2 uv, float2 size)
{
   return (floor(uv * size) + 0.5) / size;
}

// Vanilla's input never passed 1, so a brightening fade or "Screen Brightness" never passed white. The HDR input reaches the peak
// already and nothing tonemaps after this pass: the brightest channel is held at the peak (the composition scales this image by
// UIPaperWhite), keeping the hue. Then the anti-banding dither, one step of the output quantizer (8-bit SDR, 10-bit PQ HDR).
float4 YKR_RenderFBOutput(float4 result, float2 uv)
{
   if (LumaSettings.DisplayMode != 0)
   {
      result.rgb = YKR_LimitToPeak(result.rgb, LumaSettings.PeakWhiteNits / max(LumaSettings.UIPaperWhiteNits, 1.0));
   }
   [branch] if (LumaSettings.GameSettings.Dithering > 0.5)
   {
      ApplyOutputDithering(result.rgb, YKR_DitherUV(uv, LumaSettings.SwapchainSize), true, LumaSettings.DisplayMode != 0, LumaSettings.UIPaperWhiteNits);
   }
   return result;
}

// The videos' gamma-space Y'CbCr->R'G'B' result -> the post-process space the HUD stage expects. Drawn in the HUD stage, so
// encoded like the scene to land at game paper white.
float4 YKR_VideoOutput(float4 color)
{
   // The Y'CbCr->R'G'B' conversion overshoots [0,1]; the vanilla UNORM target clipped it.
   float3 linear_color = gamma_to_linear(saturate(color.rgb));
   // No-op in SDR, where the peak is paper white.
   linear_color = VideoAutoHDR(linear_color, LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
   return float4(YKR_EncodeOutput(linear_color), color.a);
}

#endif // SRC_YKR_POST_OUTPUT_HLSL
