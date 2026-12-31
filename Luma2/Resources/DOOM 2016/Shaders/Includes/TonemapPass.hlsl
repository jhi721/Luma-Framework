// DOOM (2016), the tonemap: chromatic aberration, bloom, exposure and vignette, the full screen effects (power ups, overlays, visions), the
// grade by luminance range, and a per channel Hable curve that goes on to 1.49 and was clipped at 1. Its math is the game's, with HDR added
// after the grade. The game has it as a pixel and as a compute shader ("r_asyncPostProcess"): define COMPUTE as 0 or 1 before this.
// "Luma_DOOM_Tonemap.hlsl" is the same pass drawn by Luma: with LUMA_PASS 1 the bindings are its own, and the effects whose textures need
// samplers of the game's are left out (Main.cpp leaves those frames to the game's draw).
#ifndef DOOM_2016_TONEMAP_PASS_HLSL
#define DOOM_2016_TONEMAP_PASS_HLSL

#include "Includes/Common.hlsl"
#include "Includes/Tonemap/GammaCanvasDisplayMap.hlsl"

// Luma's pass has the game's two buffers as one, and then its own row
#if LUMA_PASS
#define TONEMAP_HIGH_CB b0
#define LOW_ROW(row, luma_row) packoffset(c##luma_row)
#elif COMPUTE
#define TONEMAP_HIGH_CB b0
#define TONEMAP_LOW_CB b1
#else
#define TONEMAP_HIGH_CB b2
#define TONEMAP_LOW_CB b3
#endif
#if !LUMA_PASS
#define LOW_ROW(row, luma_row) packoffset(c##row)
#endif

cbuffer freqHigh_ubo : register(TONEMAP_HIGH_CB)
{
   float4 RenderPositionToViewTexture : packoffset(c0); // Bias, scale (1 / size)
   float4 ChromaticAberrationVignette : packoffset(c1); // Aberration's scale and power, vignette's
   float4 HdrBloomColorFilter : packoffset(c2);
   float4 ColorCorrection : packoffset(c3); // x: above 2 shows the grade's ranges, z: lens flares, w: contrast around 0.5 on the encoded color
   float4 TonemapParms : packoffset(c4); // Scene, bloom, aspect ratio, lens dirt
   float4 VignetteColor : packoffset(c5);
   float4 PowerUpScreen : packoffset(c6); // Color, intensity
   float4 PowerUpPulseMotion : packoffset(c7);
   float4 PowerUpAttenuation : packoffset(c8);
   float4 ScreenOverlayParms2 : packoffset(c9); // Size (negative: mirrored), weight, bottom only
   float4 ScreenOverlayTint2 : packoffset(c10);
   float4 ScreenOverlayParms1 : packoffset(c11);
   float4 ScreenOverlayTint1 : packoffset(c12);
   float4 DemonVisionEnable : packoffset(c13);
   float4 GbfVision : packoffset(c14);
   float4 GbfOutlineFade : packoffset(c15);
   float4 GbfVisionCenter : packoffset(c16);
   float4 GbfVisionPingRange : packoffset(c17);
   float4 GbfFade : packoffset(c18);
   float4 GbfVisionPingTileRate : packoffset(c19);
   float4 AugmentVision : packoffset(c20);
   float4 EmInterference : packoffset(c21);
   float4 DoubleVision : packoffset(c22);
   float4 Desaturate : packoffset(c23);
   float4 FadeColor : packoffset(c24);
   float4 ColorCorrectionRange : packoffset(c25); // Shadows to midtones scale and bias, midtones to highlights
   // The shadows' value, what the midtones add to it, what the highlights add
   float4 ColorCorrectionSaturation : packoffset(c26);
   float4 ColorCorrectionGamma : packoffset(c27);
   float4 ColorCorrectionHighlightScale : packoffset(c28);
   float4 ColorCorrectionMidtoneScale : packoffset(c29);
   float4 ColorCorrectionShadowScale : packoffset(c30);
   float4 ColorCorrectionCurve0 : packoffset(c31);
   float4 ColorCorrectionCurve1 : packoffset(c32);
#if !LUMA_PASS
}

cbuffer freqLow_ubo : register(TONEMAP_LOW_CB)
{
#endif
   float4 ResolutionScale : LOW_ROW(0, 33);
   float4 RenderMode : LOW_ROW(1, 34); // x: 0 normal, 2 with lens reflections
   float4 Time : LOW_ROW(2, 35);
   float4 InverseMvpMatrixX : LOW_ROW(3, 36);
   float4 InverseMvpMatrixY : LOW_ROW(4, 37);
   float4 InverseMvpMatrixZ : LOW_ROW(5, 38);
   float4 InverseMvpMatrixW : LOW_ROW(6, 39);
#if LUMA_PASS
   float4 ExposureScale : packoffset(c40); // x: the vertex shader's factor of the exposure, 1 for the compute shader
#endif
}

PASS_TEXTURE(PostDistortionMap, 4, 3)
PASS_TEXTURE(SceneMap, 5, 4) // Linear
PASS_TEXTURE(BloomMap, 6, 5)
PASS_TEXTURE(FlaresMap, 7, 6)
PASS_TEXTURE(BloomDustMap, 8, 7)
PASS_TEXTURE(LensVignettingMap, 9, 8)
#if !LUMA_PASS
PASS_TEXTURE(FlowVariation, 10, 9)
PASS_TEXTURE(PowerUpPulse, 11, 10)
PASS_TEXTURE(ScreenOverlayTex2, 12, 11)
PASS_TEXTURE(ScreenOverlayTex1, 13, 12)
PASS_TEXTURE(EmDistortionMap, 14, 13)
PASS_TEXTURE(OutlinesMap, 15, 14)
PASS_TEXTURE(ViewDepthMap, 16, 15)
PASS_TEXTURE(CacodemonColorMap, 17, 16)
PASS_TEXTURE(CacodemonDistortionMap, 18, 17)
#endif

// ====================== The game's effects, before the grade ======================

// Not negative, as the game's R11G11B10_FLOAT: in 16 bit what is blended after the upscaler can leave that
float3 SampleScene(float2 uv)
{
   return max(0.0, SAMPLE(SceneMap, ClampToScaled(uv, ResolutionScale.xy, RenderPositionToViewTexture.zw)).rgb);
}

#if !LUMA_PASS
float4 SRGBToLinearApprox(float4 color)
{
   return color * (color * (color * 0.305306017 + 0.682171106) + 0.0125228781);
}

float3 ApplyPowerUp(float3 color, float2 uv, float2 distortedUV)
{
   const float pulse = sin(Time.x * 5.0) * 0.1 + 0.9;
   float mask = distortedUV.x * (1.0 - distortedUV.x) * distortedUV.y * (1.0 - distortedUV.y);
   mask = 1.0 - pow(saturate(1.0 - mask), 20.0);
   const float2 flow = SAMPLE(FlowVariation, uv * PowerUpPulseMotion.xy + Time.x * PowerUpPulseMotion.zw).xy * 2.0 - 1.0;
   const float2 flowUV = lerp(distortedUV, distortedUV + flow * float2(0.25, 0.55), mask);
   float4 screen = SRGBToLinearApprox(SAMPLE(PowerUpPulse, flowUV));
   screen = lerp(screen, pow(screen, 5.0), PowerUpAttenuation.x);
   screen.rgb *= SRGBToLinearApprox(SAMPLE(PowerUpPulse, distortedUV)).rgb;
   return lerp(color, lerp(color, color + screen.rgb * PowerUpScreen.rgb * pulse, screen.a), PowerUpScreen.w);
}

// One axis of an overlay drawn along two borders of the screen, each "size" wide
float GetOverlayCoordinate(float uv, float size, bool mirrored)
{
   if (size > 0.5)
      return uv;
   const float coordinate = uv <= 0.5 ? uv / size : (uv + size - 1.0) / size;
   return mirrored && uv > 0.5 ? 1.0 - coordinate : coordinate;
}

// Whether the overlay covers "uv", and where to read it
bool GetOverlayUV(float2 uv, float4 parms, out float2 overlayUV)
{
   const float2 size = abs(parms.xy);
   overlayUV = float2(GetOverlayCoordinate(uv.x, size.x, parms.x >= 0.0), GetOverlayCoordinate(uv.y, size.y, parms.y >= 0.0));
   const bool bottomOnly = parms.w > 0.0;
   return all(abs(0.5 - uv) >= 0.5 - min(size, 0.5)) && (!bottomOnly || uv.y <= 0.5);
}

float3 ApplyDemonVision(float3 color, float2 uv, float2 distortedUV)
{
   const float2 scanlineUV = uv * float2(0.5, 100.0) + floor(Time.x * float2(15.0, 20.0)) * 0.3;
   const float scanline = SAMPLE(EmDistortionMap, scanlineUV).x;
   const float blend = color.r + 0.3333 * color.g + 0.6666 * color.b;
   color = lerp(color, lerp(blend, blend * float3(0.3, 0.6, 0.0), scanline), saturate(DemonVisionEnable.y * 0.5 * (1.0 - blend)));
   if (DemonVisionEnable.x >= 2.0)
   {
      const float3 outline = SAMPLE(OutlinesMap, distortedUV).rgb;
      color = lerp(color, outline, saturate(dot(outline, 1.0)));
   }
   return color;
}

float3 GetWorldPosition(float2 pixel)
{
   const float2 uv = (pixel * RenderPositionToViewTexture.zw + RenderPositionToViewTexture.xy) / ResolutionScale.xy;
   const float4 device = float4(uv * 2.0 - 1.0, SAMPLE(ViewDepthMap, uv).x, 1.0);
   const float4 position = float4(dot(device, InverseMvpMatrixX), dot(device, InverseMvpMatrixY), dot(device, InverseMvpMatrixZ), dot(device, InverseMvpMatrixW));
   return position.xyz / position.w;
}

// The first "gbfvision": gray with outlines, and a grid that a ping reveals
float3 ApplyInfraredVision(float3 color, float2 pixel, float2 distortedUV)
{
   const float gray = 0.21 * color.r + 0.72 * color.g + 0.07 * color.b;
   const float2 outline = SAMPLE(OutlinesMap, distortedUV).xy;
   const float3 outlineColor = lerp(float3(outline.x * 0.62, 0.01, 0.0), float3(outline.y * 0.62, 0.13, 0.0), outline.y);
   const float3 outlines = lerp(0.0, outlineColor * (color.r * 60.5), GbfOutlineFade.x);

   const float3 position = GetWorldPosition(pixel);
   const float range = length(position - GbfVisionCenter.xyz);
   const float maxRange = GbfVisionPingRange.x;
   const float minRange = max(0.0, GbfVisionPingRange.x - GbfVisionPingRange.y);
   const float3 lines = saturate(pow(sin(position * 0.333333343), 30.0));
   float grid = max3(lines);
   grid = range < 600.0 ? grid * range / 600.0 : grid;
   grid = lerp(0.1, grid, saturate(1000.0 * 1000.0 / (range * range)));
   const float along = (range - minRange) / (maxRange - minRange);
   float ping = pow(saturate(along > 1.0 ? 0.0 : along), GbfVisionPingRange.w) * GbfOutlineFade.x;
   ping = saturate(ping * (1.0 - saturate((range / GbfVisionPingRange.z - 1.0) * 10.0)));

   const float3 outlined = lerp(color, lerp(gray, outlines, saturate(outlines.r * 2.0)), GbfFade.x);
   return lerp(outlined, lerp(color, float3(1.0, 0.32, 0.0), grid), ping);
}

// The second one: outlines and an expanding colored wave
float3 ApplyWaveVision(float3 color, float2 pixel, float2 distortedUV)
{
   const float2 outline = SAMPLE(OutlinesMap, distortedUV).xy;
   const float3 outlineColor = lerp(float3(outline.x * 0.62, 0.01, 0.62), float3(0.62, 0.03, 0.0), outline.y);
   const float3 outlines = lerp(0.0, outlineColor * (color.r * 60.5), GbfOutlineFade.x);

   const float3 position = GetWorldPosition(pixel);
   const float range = length(position - GbfVisionCenter.xyz);
   const float maxRange = GbfVisionPingRange.x;
   const float minRange = GbfVisionPingRange.x - GbfVisionPingRange.y;
   float wave = range > min(maxRange, GbfVisionPingRange.z) || range <= minRange ? 0.0 : 1.0;
   wave = range < 650.0 ? wave * ((range - 50.0) / 600.0) : wave;
   wave *= step(50.0, range);
   const float depth = 1.0 - saturate((range - minRange) / (maxRange - minRange));
   const float4 waveColor = SAMPLE(CacodemonColorMap, float2(depth, 0.0));
   const float2 direction = position.xy - GbfVisionCenter.xy;
   const float radial = atan2(direction.x, direction.y) / 3.1415925;
   // As GLSL's mod(x, 1)
   const float depthNoise = SAMPLE(CacodemonDistortionMap, float2(radial, frac((range - maxRange / 4.0) / GbfVisionPingTileRate.x))).x;
   const float heightNoise = SAMPLE(CacodemonDistortionMap, float2(radial, frac(position.z / GbfVisionPingTileRate.y))).y;
   const float noise = saturate(2.0 * (depthNoise - 0.5) + 2.0 * (heightNoise - 0.5));
   return lerp(color, outlines, saturate(outlines.r * 2.0)) + waveColor.rgb * wave * (waveColor.a * noise) * GbfVisionPingRange.w;
}
#endif

// ====================== The tone curve ======================

// Hable's, per channel: (A c^2 + P c + R) / (A c^2 + B c + D) - W. "ToneCurveScale" brings it to its white after the grade's gamma.
#define ToneCurveA ColorCorrectionCurve0.x
#define ToneCurveB ColorCorrectionCurve0.y
#define ToneCurveP ColorCorrectionCurve1.x
#define ToneCurveR ColorCorrectionCurve1.y
#define ToneCurveW ColorCorrectionCurve0.w
#define ToneCurveScale ColorCorrectionCurve1.z
static const float ToneCurveD = 0.2 * 0.3;

float3 ToneCurve(float3 c)
{
   return (c * (c * ToneCurveA + ToneCurveP) + ToneCurveR) / (c * (c * ToneCurveA + ToneCurveB) + ToneCurveD) - ToneCurveW;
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

// From the curve to the canvas' code values, before any clip
float3 EncodeGrade(float3 toneMapped, float gamma)
{
   const float3 code = linear_to_sRGB_gamma(pow(max(0.0, toneMapped), gamma) * ToneCurveScale, GCT_NONE);
   return lerp(0.5, code, ColorCorrection.w);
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
// the most, and for all three, to keep the hue and the whitening the shoulder gives (without them fire goes to yellow).
float GetHighlightGain(float3 c, float gamma)
{
   const float peak = max3(c);
   const float2 curves = float2(ToneCurveWithoutShoulder(peak.xxx).x, ToneCurve(peak.xxx).x);
   const float2 light = gamma_to_linear(max(0.0, EncodeGrade(curves.xyy, gamma)), GCT_NONE).xy;
   return max(1.0, light.x / max(light.y, FLT_MIN));
}

// ====================== Luma's canvas ======================

// "code": the grade before its clip. "c": the scene before the curve.
float3 DisplayMap(float3 code, float3 c, float gamma)
{
   float3 color = gamma_to_linear(max(0.0, code), GCT_NONE);
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      [branch] if (max3(c) > MidGray) // The pivot isn't below it
      {
         color *= GetHighlightGain(c, gamma);
         const float blowout = LumaSettings.GameSettings.Blowout;
         [branch] if (blowout < 1.0)
         {
            // Both have the same largest channel, for an even blend. Then the luminance of the whitened color: without it colorful lights dim.
            const float luminance = GetLuminance(color, CS_BT709);
            color = lerp(gamma_to_linear(max(0.0, EncodeGrade(ToneCurveWithoutShoulder(c), gamma)), GCT_NONE), color, blowout);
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

// A 4x4 Bayer matrix, 0 to 15
float GetBayer(uint2 pixel)
{
   static const uint2 BAYER = uint2(2068378560u, 1500172770u);
   const uint2 cell = pixel & 3u;
   return float((BAYER[cell.y >> 1u] >> ((cell.x + (cell.y & 1u) * 4u) * 4u)) & 15u);
}

// Luma's canvas for the game's image, if that is in R11G11B10_FLOAT. A 16 bit one doesn't need it.
float3 DitherGameCanvas(float3 canvas, uint2 pixel)
{
   return TONEMAP_TYPE >= 1 && LumaSettings.GameSettings.Dithering > 0.5 && LumaSettings.GameSettings.PackedCanvas > 0.5 ? DitherCanvas(canvas, (GetBayer(pixel) + 0.5) / 16.0) : canvas;
}

// "uv": the pixel's, in the scene's targets. "worldPixel": the position the visions rebuild the world's from.
// "vanilla": the game's output. "canvas": Luma's (see "Includes/Common.hlsl"), dithered for the game's image but in Luma's pass.
void TonemapPass(float exposure, float2 uv, uint2 pixel, float2 worldPixel, out float3 vanilla, out float3 canvas)
{
   const float2 unscaledUV = uv / ResolutionScale.xy;
   uv += (SAMPLE(PostDistortionMap, unscaledUV).xy - 0.498039216) * 0.1;

   float2 aberration = unscaledUV - 0.5;
   const float radius = max(length(aberration), 1e-6); // The game divides by 0 at the exact center
   aberration *= ResolutionScale.xy * (ChromaticAberrationVignette.x * pow(radius, ChromaticAberrationVignette.y) / radius);
   float3 color = float3(0.5, 0.0, 0.0) * SampleScene(uv - aberration);
   color += float3(0.3, 0.25, 0.0) * SampleScene(uv - aberration * 0.5);
   color += float3(0.2, 0.5, 0.2) * SampleScene(uv);
   color += float3(0.0, 0.25, 0.3) * SampleScene(uv + aberration * 0.5);
   color += float3(0.0, 0.0, 0.5) * SampleScene(uv + aberration);

   const float3 bloomFilter = HdrBloomColorFilter.rgb * LumaSettings.GameSettings.BloomIntensity;
   float3 bloom = SAMPLE(BloomMap, unscaledUV).rgb * bloomFilter;
   const float3 flares = SAMPLE(FlaresMap, uv).rgb * ColorCorrection.z;
   const float vignette = 1.0 - pow(radius, ChromaticAberrationVignette.w) / radius * ChromaticAberrationVignette.z * LumaSettings.GameSettings.VignetteIntensity;
   const float2 distortedUV = uv / ResolutionScale.xy;
   const float3 lensDirt = SAMPLE_REPEATED(BloomDustMap, distortedUV * 1.4 * float2(1.0, TonemapParms.z)).rgb;
   if (RenderMode.x == 2.0)
   {
      const float2 centered = unscaledUV - 0.5;
      const float3 lens = sqr(SAMPLE(LensVignettingMap, centered * 0.8 + 0.5).rgb);
      const float3 lensBlurred = sqr(SAMPLE_LEVEL(LensVignettingMap, centered * 0.8 + 0.5, 3.0).rgb) * (1.0 - lens);
      const float2 uv1 = centered * -0.1 + 0.5;
      const float2 uv2 = centered * -0.3 + 0.5;
      float3 reflections = lensBlurred * lerp(SAMPLE(SceneMap, uv1).rgb, SAMPLE(BloomMap, uv1).rgb, 0.9) * float3(0.0341422521, 0.0590788163, 0.0717508644) * 0.75;
      reflections += lensBlurred * lerp(SAMPLE(SceneMap, uv2).rgb, SAMPLE(BloomMap, uv2).rgb, 0.85) * float3(0.0498269908, 0.0945851579, 0.0976608992) * 0.75;
      bloom += reflections * bloomFilter * ColorCorrection.z;
   }
   color += flares + (flares + bloom * lensDirt) * TonemapParms.w;
   color = (color * TonemapParms.x + bloom * TonemapParms.y) * exposure * LumaSettings.GameSettings.Exposure;
   color = RenderMode.x == 0.0 ? lerp(color, VignetteColor.rgb, 1.0 - vignette) : color * vignette;

#if !LUMA_PASS // As in "Doom::CanDrawTonemap"
   if (PowerUpScreen.w != 0.0)
   {
      color = ApplyPowerUp(color, unscaledUV, distortedUV);
   }
   float2 overlayUV;
   if (ScreenOverlayParms2.z > 0.0 && GetOverlayUV(distortedUV, ScreenOverlayParms2, overlayUV))
   {
      const float4 overlay = SAMPLE(ScreenOverlayTex2, overlayUV) * ScreenOverlayTint2;
      color = lerp(color, overlay.rgb, overlay.a * ScreenOverlayParms2.z);
   }
   if (ScreenOverlayParms1.z > 0.0 && GetOverlayUV(distortedUV, ScreenOverlayParms1, overlayUV))
   {
      const float4 overlay = SAMPLE(ScreenOverlayTex1, overlayUV) * ScreenOverlayTint1;
      color = lerp(color, overlay.rgb, overlay.a * ScreenOverlayParms1.z);
   }
   if (DemonVisionEnable.x > 0.0)
   {
      color = ApplyDemonVision(color, uv, distortedUV);
   }
   if (GbfVision.x == 1.0 && DemonVisionEnable.x == 0.0)
   {
      color = ApplyInfraredVision(color, worldPixel, distortedUV);
   }
   if (GbfVision.x == 1.0 && DemonVisionEnable.x == 1.0)
   {
      color = ApplyWaveVision(color, worldPixel, distortedUV);
   }
   if (AugmentVision.x > 0.0 && GbfVision.x == 0.0 && DemonVisionEnable.x == 0.0)
   {
      color += SAMPLE(OutlinesMap, distortedUV).rgb;
   }
   if (EmInterference.x > 0.0)
   {
      const float2 interferenceUV = uv * 1.3 + floor(Time.x * float2(15.0, 20.0)) * 0.3;
      color = lerp(color, SAMPLE(EmDistortionMap, interferenceUV).rgb, saturate(EmInterference.x)) * float3(1.0, 0.2, 0.1);
   }
#endif
   if (DoubleVision.x > 0.0)
   {
      // Reads the scene again, so without what is above, the exposure included
      const float2 eyeUV = uv * float2(lerp(1.0, 0.9, DoubleVision.x), 1.0);
      const float eyeOffset = lerp(0.0, 0.1, DoubleVision.x);
      const float3 eyes = max(0.0, lerp(SAMPLE(SceneMap, eyeUV + float2(eyeOffset * 0.5, 0.0)).rgb, SAMPLE(SceneMap, eyeUV + float2(eyeOffset, 0.0)).rgb, 0.5));
      color = lerp(color, eyes, DoubleVision.x);
   }
   if (Desaturate.x > 0.0)
   {
      color = dot(color, BT709Weights);
   }
   if (FadeColor.w > 0.0)
   {
      color = lerp(color, FadeColor.rgb, FadeColor.w);
   }

   // --- The grade ---
   const float luminance = dot(color, BT709Weights);
   const float midtones = saturate(luminance * ColorCorrectionRange.x + ColorCorrectionRange.y);
   const float highlights = saturate(luminance * ColorCorrectionRange.z + ColorCorrectionRange.w);
   const float grading = LumaSettings.GameSettings.ColorGradingIntensity;
   const float saturation = lerp(1.0, ColorCorrectionSaturation.z * highlights + ColorCorrectionSaturation.y * midtones + ColorCorrectionSaturation.x, grading);
   const float gamma = lerp(1.0, ColorCorrectionGamma.z * highlights + ColorCorrectionGamma.y * midtones + ColorCorrectionGamma.x, grading);
   const float4 scale = lerp(float4(1.0, 1.0, 1.0, 0.0), ColorCorrectionHighlightScale * highlights + ColorCorrectionMidtoneScale * midtones + ColorCorrectionShadowScale, grading);
   color = max(0.0, lerp(luminance, color, saturation) * scale.rgb + scale.a);

   // --- The vanilla output: a 4x4 Bayer dither on the clipped code values ---
   const float3 curve = ToneCurve(color);
   const float3 vanillaCode = linear_to_sRGB_gamma(pow(max(0.0, curve), gamma) * ToneCurveScale, GCT_NONE) + (GetBayer(pixel) + 1.0) / 4335.0;
   vanilla = saturate(lerp(0.5, saturate(vanillaCode), ColorCorrection.w));
   const bool showRanges = ColorCorrection.x > 2.0;
   if (showRanges)
   {
      vanilla = float3(1.0 - midtones, saturate(midtones - highlights), highlights);
   }

   canvas = vanilla;
   [branch] if (TONEMAP_TYPE >= 1 && !showRanges)
   {
      // Both keep the game's color from before its clip. SDR turns the clip into a rolloff, HDR gives the highlights their light back.
      color = min(color, 1e6); // An infinite channel would make the curve NaN
      canvas = DisplayMap(EncodeGrade(ToneCurve(color), gamma), color, gamma);
#if !LUMA_PASS
      canvas = DitherGameCanvas(canvas, pixel);
#endif
   }
}

#endif // DOOM_2016_TONEMAP_PASS_HLSL
