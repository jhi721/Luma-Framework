// DOOM Eternal's tone curve, Hable's with constants from the level, and Luma's highlights above it. Needs the "ColorCorrectionCurve0" and
// "ColorCorrectionCurve1" of the post process.
#ifndef DOOM_ETERNAL_TONE_CURVE_HLSL
#define DOOM_ETERNAL_TONE_CURVE_HLSL

#include "Includes/Tonemap/GammaCanvasDisplayMap.hlsl"

// Per channel: (A c^2 + P c + R) / (A c^2 + B c + D) - W. "ToneCurveScale" brings it to its white. The game clipped it at 1, after the encoding.
#define ToneCurveA ColorCorrectionCurve0.x
#define ToneCurveB ColorCorrectionCurve0.y
#define ToneCurveW ColorCorrectionCurve0.w
#define ToneCurveP ColorCorrectionCurve1.x
#define ToneCurveR ColorCorrectionCurve1.y
#define ToneCurveScale ColorCorrectionCurve1.z
static const float ToneCurveD = 0.2 * 0.3;

float3 ToneCurve(float3 c)
{
   return (c * (c * ToneCurveA + ToneCurveP) + ToneCurveR) / (c * (c * ToneCurveA + ToneCurveB) + ToneCurveD) - ToneCurveW;
}

// From the curve to the canvas, before any clip
float3 EncodeToneMapped(float3 toneMapped)
{
   return linear_to_sRGB_gamma(max(0.0, toneMapped * ToneCurveScale), GCT_NONE);
}

// Where the curve is steepest, from its constants alone: the end of its toe. Written as 1 - W - n (c + k) / (A c^2 + B c + D), its second
// derivative is 0 at the root of a cubic. Not below mid gray, for constants without a toe.
float GetToneCurvePivot()
{
   const float a = ToneCurveA;
   const float b = ToneCurveB;
   const float k = (ToneCurveD - ToneCurveR) / (b - ToneCurveP);
   const float linearTerm = 3.0 * a * (b * k - ToneCurveD);
   const float constantTerm = b * b * k - b * ToneCurveD - a * ToneCurveD * k;
   float root = MidGray;
   [unroll] for (uint i = 0; i < 4; i++) // Newton
   {
      const float value = ((a * a * root + 3.0 * a * a * k) * root + linearTerm) * root + constantTerm;
      const float slope = (3.0 * a * a * root + 6.0 * a * a * k) * root + linearTerm;
      root -= value / slope;
   }
   return min(max(root, MidGray), 1.0); // In this order NaN ends up at mid gray
}

// The curve with its tangent at the pivot in place of its shoulder: per channel, so the highlights keep the scene's color
float3 ToneCurveWithoutShoulder(float3 c)
{
   const float pivot = GetToneCurvePivot();
   const float numerator = pivot * (pivot * ToneCurveA + ToneCurveP) + ToneCurveR;
   const float denominator = pivot * (pivot * ToneCurveA + ToneCurveB) + ToneCurveD;
   const float slope = ((2.0 * ToneCurveA * pivot + ToneCurveP) * denominator - numerator * (2.0 * ToneCurveA * pivot + ToneCurveB)) / (denominator * denominator);
   return ToneCurve(min(c, pivot)) + max(0.0, c - pivot) * slope;
}

// How much brighter the curve is without its shoulder, as light: 1 up to the pivot. From the largest channel, which the shoulder compresses
// the most, and for all three, to keep the hue and the whitening the shoulder gives.
float GetHighlightGain(float3 c)
{
   const float peak = max3(c);
   const float2 curves = float2(ToneCurveWithoutShoulder(peak.xxx).x, ToneCurve(peak.xxx).x);
   const float2 light = gamma_to_linear(EncodeToneMapped(curves.xyy), GCT_NONE).xy;
   return max(1.0, light.x / max(light.y, FLT_MIN));
}

// "code": the game's color, before its clip. "c": the scene before the curve. Returns the canvas.
float3 DisplayMap(float3 code, float3 c)
{
   float3 color = gamma_to_linear(max(0.0, code), GCT_NONE);
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      [branch] if (max3(c) > MidGray) // The pivot isn't below it
      {
         color *= GetHighlightGain(c);
         const float blowout = LumaSettings.GameSettings.Blowout;
         [branch] if (blowout < 1.0)
         {
            // Both have the same largest channel, for an even blend. Then the luminance of the whitened color: without it colorful lights dim.
            const float luminance = GetLuminance(color, CS_BT709);
            color = lerp(gamma_to_linear(EncodeToneMapped(ToneCurveWithoutShoulder(c)), GCT_NONE), color, blowout);
            color *= luminance / max(GetLuminance(color, CS_BT709), FLT_MIN);
         }
      }
      // Without its hue emulation: the game's curve already turned and whitened the color
      color = GammaCanvasDisplayMap(color, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, 0.0, 0.0);
   }
   else
   {
      color = GammaCanvasDisplayMapSDR(color);
   }
   return linear_to_gamma(max(0.0, color), GCT_NONE); // The "max" also turns NaN into 0
}

#endif // DOOM_ETERNAL_TONE_CURVE_HLSL
